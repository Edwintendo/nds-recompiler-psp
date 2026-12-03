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

void plat_wait_vblank(void) {
    sceDisplayWaitVblankStart();
    frames++;
}

uint64_t plat_frame_count(void) { return frames; }
