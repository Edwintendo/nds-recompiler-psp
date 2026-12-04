#include "nds_rt.h"
#include <string.h>
/* PC platform layer: logging to stderr, instant frames, optional frame limit (NDSRC_MAX_FRAMES). */
#include "../plat.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

static uint64_t frames;

void plat_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fflush(stderr);
}

static void wav_close(void);
void plat_exit(int code) {
    wav_close();
    fflush(stdout);
    exit(code);
}

/* Screenshots: NDSRC_SHOT_EVERY=n writes both screens every n frames as
 * NDSRC_SHOT_DIR/frame_NNNNNN.ppm (top above bottom, 256x384). */
#include "../core/gpu.h"
#include "../core/gx.h"
void plat_frame_ready(void) {
    static long every = -2;
    static const char *dir;
    if (every == -2) {
        const char *e = getenv("NDSRC_SHOT_EVERY");
        every = e ? atol(e) : 0;
        dir = getenv("NDSRC_SHOT_DIR");
        if (!dir) dir = ".";
    }
    {   /* NDSRC_PEEK=frame:addr:len[,frame:addr:len...]: hex dump of guest memory (indirect
         * addresses: prefix addr with '*' to dump what the word at addr points to) */
        const char *pk = getenv("NDSRC_PEEK");
        for (const char *e = pk; e && *e; ) {
            unsigned long long fr; char addr[32]; unsigned len;
            if (sscanf(e, "%llu:%31[^:]:%x", &fr, addr, &len) == 3 && fr == frames + 1) {
                uint32_t a = (uint32_t)strtoul(addr + (addr[0] == '*'), NULL, 16);
                if (addr[0] == '*') a = rt_r32(a);
                fprintf(stderr, "peek %llu %08x:", fr, a);
                for (unsigned i = 0; i < len; i++)
                    fprintf(stderr, "%s%02x", i % 16 ? " " : "\n  ", rt_r8(a + i));
                fprintf(stderr, "\n");
            }
            e = strchr(e, ',');
            if (e) e++;
        }
    }
    {   /* NDSRC_DUMPIO=frame: print the 2D engine registers at that frame */
        const char *d = getenv("NDSRC_DUMPIO");
        if (d && (unsigned long long)atoll(d) == frames + 1) {
            extern uint8_t nds_io[];
            fprintf(stderr, "VRAMCNT:");
            for (int i = 0x240; i < 0x24A; i++) fprintf(stderr, " %02x", nds_io[i]);
            fprintf(stderr, "\n");
            for (int e = 0; e < 2; e++) {
                const uint8_t *r = nds_io + e * 0x1000;
                fprintf(stderr, "engine %c:", 'A' + e);
                for (int i = 0; i < 0x70; i += 2) fprintf(stderr, "%s%04x", i % 32 ? " " : "\n  ", r[i] | r[i + 1] << 8);
                fprintf(stderr, "\n");
            }
        }
    }
    if (every <= 0 || (frames + 1) % every) return;
    gpu3d_render();
    gpu2d_render();
    char path[512];
    snprintf(path, sizeof path, "%s/frame_%06llu.ppm", dir, (unsigned long long)frames + 1);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n256 384\n255\n");
    for (int s = 0; s < 2; s++) {
        const uint16_t *src = s ? gpu_bottom : gpu_top;
        for (int i = 0; i < 256 * 192; i++) {
            uint32_t c = gpu_rgb888(src[i]);
            uint8_t px[3] = { (uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c };
            fwrite(px, 1, 3, f);
        }
    }
    fclose(f);
}

/* ---- audio: NDSRC_WAV=file.wav records the sound driver output, one frame's worth
 * of samples per DS frame (44100 / 59.826 Hz). ---- */
#include "../core/snd.h"
void snd_lock(void) {}
void snd_unlock(void) {}

static FILE *wav;
static uint32_t wav_frames;
static double wav_acc;
static void wav_header(void) {
    uint32_t data = wav_frames * 4;
    uint8_t h[44] = "RIFF....WAVEfmt \x10\0\0\0\1\0\2\0........\4\0\x10\0data....";
    uint32_t v[] = { 36 + data, SND_OUT_RATE, SND_OUT_RATE * 4, data };
    memcpy(h + 4, &v[0], 4); memcpy(h + 24, &v[1], 4); memcpy(h + 28, &v[2], 4); memcpy(h + 40, &v[3], 4);
    fseek(wav, 0, SEEK_SET);
    fwrite(h, 1, 44, wav);
    fseek(wav, 0, SEEK_END);
}
static void wav_close(void) { if (wav) { wav_header(); fclose(wav); wav = NULL; } }
static void audio_frame(void) {
    static int init;
    if (!init) {
        init = 1;
        const char *p = getenv("NDSRC_WAV");
        if (p && (wav = fopen(p, "wb"))) wav_header();
    }
    wav_acc += SND_OUT_RATE / 59.8261;
    int n = (int)wav_acc;
    wav_acc -= n;
    int16_t buf[2 * 1024];
    if (n > 1024) n = 1024;
    snd_mix(buf, n);
    if (wav) { fwrite(buf, 4, n, wav); wav_frames += n; if (!(frames % 60)) { wav_header(); fflush(wav); } }
}

void plat_wait_vblank(void) {
    audio_frame();
    static long max = -2;
    if (max == -2) {
        const char *e = getenv("NDSRC_MAX_FRAMES");
        max = e ? atol(e) : -1;
    }
    frames++;
    if (max >= 0 && (long)frames >= max) {
        plat_log("ndsrc: frame limit %ld reached\n", max);
        plat_exit(0);
    }
}

uint64_t plat_frame_count(void) { return frames; }

/* ---- coroutines: ucontext ---- */
#include <ucontext.h>

struct PlatCo {
    ucontext_t uc;
    void (*fn)(void *);
    void *arg;
};

static PlatCo main_co;

PlatCo *plat_co_self(void) { return &main_co; }

static void co_trampoline(unsigned lo, unsigned hi) {
    PlatCo *co = (PlatCo *)(((uintptr_t)hi << 32) | lo);
    co->fn(co->arg);
    plat_log("ndsrc: coroutine function returned\n");
    plat_exit(1);
}

PlatCo *plat_co_create(void (*fn)(void *), void *arg, uint32_t stack_bytes) {
    PlatCo *co = calloc(1, sizeof *co);
    void *stack = malloc(stack_bytes);
    if (!co || !stack) return NULL;
    co->fn = fn;
    co->arg = arg;
    getcontext(&co->uc);
    co->uc.uc_stack.ss_sp = stack;
    co->uc.uc_stack.ss_size = stack_bytes;
    co->uc.uc_link = NULL;
    uintptr_t p = (uintptr_t)co;
    makecontext(&co->uc, (void (*)(void))co_trampoline, 2, (unsigned)(p & 0xFFFFFFFFu), (unsigned)(p >> 32));
    return co;
}

void plat_co_switch(PlatCo *from, PlatCo *to) {
    swapcontext(&from->uc, &to->uc);
}

/* ---- debugging ---- */
#include <execinfo.h>
#include <string.h>

int plat_trace_threads(void) { return getenv("NDSRC_TRACE_THREADS") != NULL; }

int plat_prof_range(unsigned long *from, unsigned long *to) {
    const char *e = getenv("NDSRC_PROF");
    return e && sscanf(e, "%lu:%lu", from, to) == 2;
}

void plat_debug_where(const char *tag) {
    void *bt[24];
    int n = backtrace(bt, 24);
    char **sym = backtrace_symbols(bt, n);
    char line[512] = "";
    int k = 0;
    for (int i = 0; i < n && k < 5; i++) {
        const char *f = sym ? strstr(sym[i], "(fn_") : NULL;
        if (!f) continue;
        strncat(line, " ", sizeof line - strlen(line) - 1);
        strncat(line, f + 1, 13);
        k++;
    }
    plat_log("%s:%s\n", tag, line);
    free(sym);
}

/* Scripted input: NDSRC_PRESS (format in hle/core/presses.c). */
#include "../core/presses.h"
uint32_t plat_keys(void) {
    static int init;
    if (!init) { init = 1; presses_parse(getenv("NDSRC_PRESS")); }
    return presses_at(frames);
}
int plat_touch(int *x, int *y) { plat_keys(); return presses_touch(frames, x, y); }
