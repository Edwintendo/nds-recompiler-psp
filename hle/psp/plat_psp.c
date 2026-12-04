/* PSP platform layer: debug-screen + file logging, real VBlank waits. */
#include "../plat.h"
#include <pspkernel.h>
#include <pspdisplay.h>
#include <pspdebug.h>
#include <stdarg.h>
#include <stdio.h>

static uint64_t frames;
static FILE *logf;

void plat_log(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    pspDebugScreenPrintf("%s", buf);
    if (!logf) logf = fopen("ndsrc_log.txt", "w");
    if (logf) { fputs(buf, logf); fflush(logf); }
}

void plat_exit(int code) {
    if (code) sceKernelDelayThread(10 * 1000 * 1000);   /* leave the error on screen */
    if (logf) fclose(logf);
    sceKernelExitGame();
    for (;;) sceKernelSleepThread();
}

void plat_frame_ready(void) {}

void plat_wait_vblank(void) {
    sceDisplayWaitVblankStart();
    frames++;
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
    if (co->thread < 0 || co->sema < 0) return NULL;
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
uint32_t plat_keys(void) {
    static int init;
    if (!init) { sceCtrlSetSamplingCycle(0); sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG); init = 1; }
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
    return k;
}
int plat_prof_range(unsigned long *from, unsigned long *to) { (void)from; (void)to; return 0; }
