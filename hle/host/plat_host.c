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
