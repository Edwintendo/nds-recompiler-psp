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

void plat_exit(int code) {
    fflush(stdout);
    exit(code);
}

void plat_wait_vblank(void) {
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
