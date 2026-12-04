/* PSP platform layer: debug-screen + file logging, real VBlank waits. */
#include "../plat.h"
#include <pspkernel.h>
#include <pspdisplay.h>
#include <pspdebug.h>
#include <stdarg.h>
#include <stdio.h>

static uint64_t frames;
static int behind(void);
static int video_on;
static FILE *logf;

void plat_log(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (!video_on) pspDebugScreenPrintf("%s", buf);
    if (!logf) logf = fopen("ndsrc_log.txt", "w");
    if (logf) { fputs(buf, logf); fflush(logf); }
}

void plat_exit(int code) {
    if (code) sceKernelDelayThread(10 * 1000 * 1000);   /* leave the error on screen */
    if (logf) fclose(logf);
    sceKernelExitGame();
    for (;;) sceKernelSleepThread();
}

/* ---- video: both DS screens drawn with the GU straight from gpu_screens ----
 * Layouts (L+R+Select cycles): both screens side by side, 240x180 each; top screen
 * large with the bottom one small; bottom screen large with the top one small. */
#include <pspgu.h>
#include <sys/stat.h>
#include <malloc.h>
#include <string.h>
#include "../core/gpu.h"
#include "../core/gx.h"
#include "ge3d_psp.h"

#define BUF_W 512
/* display list: the 3D frame's vertices are allocated in it too (see ge3d_psp.c) */
#define GU_LIST_WORDS (256 * 1024 / 4)
static unsigned int __attribute__((aligned(16))) gu_list[GU_LIST_WORDS];
unsigned int *ge_list_base = gu_list;
const unsigned ge_list_bytes = sizeof gu_list;
static int layout, combo_held;
static uint32_t drawn_since;
static uint64_t us_3d, us_2d, us_blit;
static int frameskip = 3;        /* most frames skipped in a row when running slow */

typedef struct { float u, v; float x, y, z; } Vtx;

static void video_init(void) {
    sceGuInit();
    sceGuStart(GU_DIRECT, gu_list);
    sceGuDrawBuffer(GU_PSM_8888, (void *)0, BUF_W);
    sceGuDispBuffer(480, 272, (void *)(BUF_W * 272 * 4), BUF_W);
    sceGuOffset(2048 - 240, 2048 - 136);
    sceGuViewport(2048, 2048, 480, 272);
    sceGuScissor(0, 0, 480, 272);
    sceGuDepthBuffer((void *)(BUF_W * 272 * 4 * 2), BUF_W);   /* after both colour buffers */
    sceGuDepthRange(65535, 0);
    sceGuClearDepth(0);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuEnable(GU_TEXTURE_2D);
    sceGuFinish();
    sceGuSync(0, 0);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
    gpu2d_over = memalign(16, 256 * 256 * 2);   /* 2D layers in front of the 3D */
    if (gpu2d_over) memset(gpu2d_over, 0, 256 * 256 * 2);
    video_on = 1;
}

static void quad(float sx, float sy, float sw, float sh, float x, float y, float w, float h) {
    Vtx *v = sceGuGetMemory(2 * sizeof(Vtx));
    v[0] = (Vtx){ sx, sy, x, y, 0 };
    v[1] = (Vtx){ sx + sw, sy + sh, x + w, y + h, 0 };
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, v);
}

/* Testing aid: shot_every.txt holding N makes every Nth frame be rendered and saved as
 * shots/frame_NNNNNN.ppm (both screens, 256x384), like NDSRC_SHOT_EVERY on the PC. */
static void test_shot(void) {
    static int every = -1;
    if (every < 0) {
        every = 0;
        FILE *f = fopen("shot_every.txt", "rb");
        if (f) { if (fscanf(f, "%d", &every) != 1) every = 0; fclose(f); mkdir("shots", 0777); }
    }
    if (every <= 0 || frames % every) return;
    uint16_t *ov = gpu2d_over;
    gpu2d_over = NULL;   /* the reference (CPU) path, 3D included */
    gpu3d_render();
    gpu2d_render();
    gpu2d_over = ov;
    char path[64];
    snprintf(path, sizeof path, "shots/frame_%06u.ppm", (unsigned)frames);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n256 384\n255\n");
    static uint8_t line[256 * 3];
    for (int y = 0; y < 384; y++) {
        for (int x = 0; x < 256; x++) {
            uint32_t c = gpu_rgb888(gpu_screens[0][y * 256 + x]);
            line[x * 3] = c >> 16; line[x * 3 + 1] = c >> 8; line[x * 3 + 2] = c;
        }
        fwrite(line, 1, sizeof line, f);
    }
    fclose(f);
}

void plat_frame_ready(void) {
    test_shot();
    if (!video_on) { video_init(); plat_log("ndsrc: video on\n"); }
    if (!(frames % 300)) {   /* speed report: DS frames per real second over the last 300 */
        static uint64_t last_t;
        uint64_t now = sceKernelGetSystemTimeWide();
        extern uint64_t snd_mix_us;
        if (last_t) plat_log("ndsrc: frame %u: %.1f DS fps, %u drawn; ms: total %u 3d %u 2d %u audio %u\n",
                             (unsigned)frames, 300.0f * 1e6f / (float)(now - last_t), (unsigned)drawn_since,
                             (unsigned)((now - last_t) / 1000), (unsigned)(us_3d / 1000), (unsigned)(us_2d / 1000),
                             (unsigned)(snd_mix_us / 1000));
        last_t = now; drawn_since = 0; us_3d = us_2d = us_blit = 0; snd_mix_us = 0;
    }
    uint32_t keys = plat_keys();
    int combo = (keys & 0x304) == 0x304;   /* L + R + Select */
    if (combo && !combo_held) layout = (layout + 1) % 3;
    combo_held = combo;
    static int skipped;
    if (behind() && skipped < frameskip) { skipped++; return; }
    skipped = 0;
    drawn_since++;

    uint64_t r1 = sceKernelGetSystemTimeWide();
    gpu2d_render();   /* the 3D layer is left to the GE (gpu2d_over holds what is in front of it) */
    uint64_t r2 = sceKernelGetSystemTimeWide();
    us_2d += r2 - r1;
    /* the DS screens are BGR555, which is the GU's 5551 texture format as is */
    sceKernelDcacheWritebackRange(gpu_screens, sizeof gpu_screens);
    if (gpu2d_over) sceKernelDcacheWritebackRange(gpu2d_over, 256 * 192 * 2);

    /* destination rectangles of the top and bottom screens */
    static const short rects[3][2][4] = {
        { { 0, 46, 240, 180 }, { 240, 46, 240, 180 } },
        { { 0, 0, 362, 272 }, { 362, 183, 118, 89 } },
        { { 362, 0, 118, 89 }, { 0, 0, 362, 272 } },
    };
    sceGuStart(GU_DIRECT, gu_list);
    sceGuClearColor(0xFF000000);
    sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT);
    for (int scr = 0; scr < 2; scr++) {
        const short *r = rects[layout][scr];
        sceGuEnable(GU_TEXTURE_2D);
        sceGuTexMode(GU_PSM_5551, 0, 0, 0);
        sceGuTexImage(0, 256, 512, 256, gpu_screens);
        sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGB);
        sceGuTexFilter(GU_LINEAR, GU_LINEAR);
        sceGuTexWrap(GU_CLAMP, GU_CLAMP);
        sceGuTexScale(1, 1); sceGuTexOffset(0, 0);
        quad(0, scr * 192, 256, 192, r[0], r[1], r[2], r[3]);
        if (scr != gpu2d_over_screen) continue;
        uint64_t g0 = sceKernelGetSystemTimeWide();
        ge3d_draw(r[0], r[1], r[2], r[3]);
        us_3d += sceKernelGetSystemTimeWide() - g0;
        /* layers in front of the 3D: only their opaque texels */
        sceGuTexMode(GU_PSM_5551, 0, 0, 0);
        sceGuTexImage(0, 256, 256, 256, gpu2d_over);
        sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
        sceGuTexFilter(GU_NEAREST, GU_NEAREST);
        sceGuEnable(GU_ALPHA_TEST);
        sceGuAlphaFunc(GU_GREATER, 0, 0xFF);
        quad(0, 0, 256, 192, r[0], r[1], r[2], r[3]);
        sceGuDisable(GU_ALPHA_TEST);
        /* master brightness of that engine, over 2D and 3D alike */
        int mbm = gpu2d_over_mb >> 14, mbf = gpu2d_over_mb & 31;
        if (mbf > 16) mbf = 16;
        if ((mbm == 1 || mbm == 2) && mbf) {
            sceGuDisable(GU_TEXTURE_2D);
            sceGuEnable(GU_BLEND);
            sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
            Vtx *v = sceGuGetMemory(2 * sizeof(Vtx));
            v[0] = (Vtx){ 0, 0, r[0], r[1], 0 };
            v[1] = (Vtx){ 0, 0, r[0] + r[2], r[1] + r[3], 0 };
            sceGuColor((mbm == 1 ? 0x00FFFFFFu : 0) | (uint32_t)(mbf * 255 / 16) << 24);
            sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, v);
            sceGuDisable(GU_BLEND);
            sceGuEnable(GU_TEXTURE_2D);
        }
    }
    sceGuFinish();
    sceGuSync(0, 0);
    sceGuSwapBuffers();
    us_blit += sceKernelGetSystemTimeWide() - r2;
}

/* DS frames are 1/59.83 s. Wait only when ahead of real time; when behind, the frame
 * is not drawn (at most 3 in a row are skipped) so the game keeps its speed if it can. */
#define DS_FRAME_US 16715u
static uint64_t t_start;
static int behind() {
    uint64_t now = sceKernelGetSystemTimeWide();
    if (!t_start) t_start = now;
    return now > t_start + (frames + 1) * DS_FRAME_US;
}

void plat_wait_vblank(void) {
    uint64_t now = sceKernelGetSystemTimeWide();
    if (!t_start) t_start = now;
    frames++;
    uint64_t due = t_start + frames * DS_FRAME_US;
    if (now < due) sceKernelDelayThread((SceUInt)(due - now));
    else if (now > due + 500000) t_start = now - frames * DS_FRAME_US;   /* far behind: resync */
}

uint64_t plat_frame_count(void) { return frames; }

/* ---- coroutines: one PSP thread each, handed the CPU with semaphores ---- */
#include <stdlib.h>

struct PlatCo {
    SceUID thread, sema;
    void (*fn)(void *);
    void *arg;
};

static PlatCo main_co;

PlatCo *plat_co_self(void) {
    if (!main_co.sema) main_co.sema = sceKernelCreateSema("ndsco", 0, 0, 1, NULL);
    return &main_co;
}

static int co_entry(SceSize args, void *argp) {
    PlatCo *co = *(PlatCo **)argp;
    (void)args;
    sceKernelWaitSema(co->sema, 1, NULL);   /* wait for the first switch */
    co->fn(co->arg);
    plat_log("ndsrc: coroutine function returned\n");
    plat_exit(1);
    return 0;
}

PlatCo *plat_co_create(void (*fn)(void *), void *arg, uint32_t stack_bytes) {
    PlatCo *co = calloc(1, sizeof *co);
    if (!co) return NULL;
    co->fn = fn;
    co->arg = arg;
    co->sema = sceKernelCreateSema("ndsco", 0, 0, 1, NULL);
    co->thread = sceKernelCreateThread("ndsco", co_entry, 0x20, stack_bytes, PSP_THREAD_ATTR_USER | PSP_THREAD_ATTR_VFPU, NULL);
    if (co->thread < 0 || co->sema < 0) {
        plat_log("ndsrc: thread %08x sema %08x (stack %u, free %u)\n", (unsigned)co->thread, (unsigned)co->sema, (unsigned)stack_bytes, (unsigned)sceKernelMaxFreeMemSize());
        return NULL;
    }
    sceKernelStartThread(co->thread, sizeof co, &co);
    return co;
}

void plat_co_switch(PlatCo *from, PlatCo *to) {
    plat_co_self();
    sceKernelSignalSema(to->sema, 1);
    sceKernelWaitSema(from->sema, 1, NULL);
}

int plat_trace_threads(void) { return 0; }
void plat_debug_where(const char *tag) { plat_log("%s\n", tag); }

/* PSP pad -> DS buttons, Nintendo layout: Circle=A, Cross=B, Triangle=X, Square=Y. */
#include <pspctrl.h>
#include "../core/presses.h"
uint32_t plat_keys(void) {
    static int init;
    if (!init) {
        sceCtrlSetSamplingCycle(0); sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG); init = 1;
        FILE *f = fopen("press.txt", "rb");   /* optional scripted input, for testing */
        if (f) {
            static char spec[4096];
            spec[fread(spec, 1, sizeof spec - 1, f)] = 0;
            fclose(f);
            presses_parse(spec);
        }
    }
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(&pad, 1);
    uint32_t b = pad.Buttons, k = 0;
    if (b & PSP_CTRL_CIRCLE) k |= 0x001;
    if (b & PSP_CTRL_CROSS) k |= 0x002;
    if (b & PSP_CTRL_SELECT) k |= 0x004;
    if (b & PSP_CTRL_START) k |= 0x008;
    if (b & PSP_CTRL_RIGHT || pad.Lx > 200) k |= 0x010;
    if (b & PSP_CTRL_LEFT || pad.Lx < 56) k |= 0x020;
    if (b & PSP_CTRL_UP || pad.Ly < 56) k |= 0x040;
    if (b & PSP_CTRL_DOWN || pad.Ly > 200) k |= 0x080;
    if (b & PSP_CTRL_RTRIGGER) k |= 0x100;
    if (b & PSP_CTRL_LTRIGGER) k |= 0x200;
    if (b & PSP_CTRL_TRIANGLE) k |= 0x400;
    if (b & PSP_CTRL_SQUARE) k |= 0x800;
    return k | presses_at(frames);
}
int plat_prof_range(unsigned long *from, unsigned long *to) { (void)from; (void)to; return 0; }
