/*
 * NitroSDK threads as host coroutines.
 *
 * NitroSDK switches threads by saving the CPU registers into an OSContext
 * (OS_SaveContext, which returns 0 now and 1 when the context is loaded again, like
 * setjmp) and loading another one (OS_LoadContext, like longjmp), or by rewriting the
 * IRQ return frame at the end of OS_IrqHandler. Translated code cannot jump into the
 * middle of a C function, so every guest thread runs on its own host coroutine:
 *
 *  - save: the running coroutine is bound to the OSContext; its PC slot gets a token;
 *  - load: if the OSContext still carries its coroutine's token, that coroutine is
 *    resumed (it continues as if its save had returned 1); otherwise the context was
 *    set up from scratch (OS_CreateThread) and a new coroutine starts at its PC.
 *
 * OSContext layout: +0x00 CPSR, +0x04 r0-r12, +0x38 SP, +0x3C LR, +0x40 PC+4,
 * +0x44 SVC-mode SP.
 */
#include "hle.h"
#include "../plat.h"
#include <string.h>
#include <stdio.h>

#define MAX_CO   32
#ifdef __psp__
#define CO_STACK (256u * 1024u)   /* PSP-1000: 24 MB for everything */
#else
#define CO_STACK (512u * 1024u)
#endif
#define TOKEN(i) (0xC0DE0000u | ((uint32_t)(i) << 4))

typedef struct {
    int used;
    uint32_t octx;      /* guest OSContext bound to this coroutine, 0 if none */
    uint32_t start_pc;  /* entry point of a freshly created thread */
    NdsCtx regs;        /* CPU state while suspended */
    PlatCo *co;
} Co;

static Co cos[MAX_CO];
static int cur;
static NdsCtx *gctx;

static void bind(int i, uint32_t octx, NdsCtx *ctx) {
    for (int j = 0; j < MAX_CO; j++)
        if (cos[j].used && cos[j].octx == octx) cos[j].octx = 0;
    cos[i].octx = octx;
    /* keep the guest-visible context plausible for code that inspects it */
    rt_w32(octx + 0x00, rt_mrs(ctx, 0));
    for (int r = 0; r < 13; r++) rt_w32(octx + 4 + r * 4, ctx->r[r]);
    rt_w32(octx + 0x38, ctx->r[13]);
    rt_w32(octx + 0x3C, ctx->r[14]);
    rt_w32(octx + 0x40, TOKEN(i));
}

static void co_main(void *arg) {
    int i = (int)(intptr_t)arg;
    NdsCtx *ctx = gctx;
    uint32_t exit_lr = ctx->r[14];
    rt_call(ctx, cos[i].start_pc);
    rt_call(ctx, exit_lr);   /* a thread function returns into OS_ExitThread */
    rt_fatal(ctx, cos[i].start_pc, 0, "guest thread ran off its end");
}

void plat_debug_where(const char *tag);   /* host only: prints the C backtrace */

static void resume(NdsCtx *ctx, int i) {
    if (i == cur) return;
    int prev = cur;
    static int trace = -1;
    if (trace < 0) trace = plat_trace_threads();
    if (trace) {
        char tag[64];
        snprintf(tag, sizeof tag, "frame %llu: thread %d -> %d", (unsigned long long)plat_frame_count(), prev, i);
        plat_debug_where(tag);
    }
    cos[prev].regs = *ctx;
    cur = i;
    *ctx = cos[i].regs;
    plat_co_switch(cos[prev].co, cos[i].co);
    /* back in `prev`: whoever resumed us already restored *ctx */
}

static void switch_to(NdsCtx *ctx, uint32_t octx) {
    uint32_t pc = rt_r32(octx + 0x40);
    for (int i = 0; i < MAX_CO; i++) {
        if (cos[i].used && cos[i].octx == octx && pc == TOKEN(i)) {
            resume(ctx, i);
            return;
        }
    }
    /* a fresh context: start a new coroutine for it */
    int i;
    for (i = 0; i < MAX_CO && cos[i].used; i++) {}
    if (i == MAX_CO) rt_fatal(ctx, octx, 0, "too many guest threads");
    for (int j = 0; j < MAX_CO; j++)
        if (cos[j].used && cos[j].octx == octx) cos[j].octx = 0;   /* that thread was re-created */
    Co *c = &cos[i];
    memset(c, 0, sizeof *c);
    c->used = 1;
    c->octx = octx;
    NdsCtx *n = &c->regs;
    memcpy(n->bank_sp, ctx->bank_sp, sizeof n->bank_sp);
    memcpy(n->bank_lr, ctx->bank_lr, sizeof n->bank_lr);
    uint32_t cpsr = rt_r32(octx);
    for (int r = 0; r < 13; r++) n->r[r] = rt_r32(octx + 4 + r * 4);
    n->r[13] = rt_r32(octx + 0x38);
    n->r[14] = rt_r32(octx + 0x3C);
    n->ctrl = cpsr & 0xFFu;
    n->n = cpsr >> 31; n->z = (cpsr >> 30) & 1; n->c = (cpsr >> 29) & 1; n->v = (cpsr >> 28) & 1;
    n->bank_sp[NDS_MODE_SVC] = rt_r32(octx + 0x44);
    n->cycles = ctx->cycles;
    c->start_pc = (pc - 4u) | ((cpsr & 0x20u) ? 1u : 0u);
    c->co = plat_co_create(co_main, (void *)(intptr_t)i, CO_STACK);
    if (!c->co) rt_fatal(ctx, octx, 0, "cannot create a coroutine");
    plat_log("ndsrc: new guest thread %d, context %08x, entry %08x\n", i, octx, c->start_pc);
    resume(ctx, i);
}

static void init_once(NdsCtx *ctx) {
    if (gctx) return;
    gctx = ctx;
    cos[0].used = 1;
    cos[0].co = plat_co_self();
    cur = 0;
}

/* OS_SaveContext(OSContext *ctx): returns 0; "returns 1" when resumed by a load. */
void hle_os_save_context(NdsCtx *ctx) {
    init_once(ctx);
    bind(cur, ctx->r[0], ctx);
    ctx->r[0] = 0;
}

/* OS_LoadContext(OSContext *ctx): continue the thread saved in ctx. */
void hle_os_load_context(NdsCtx *ctx) {
    init_once(ctx);
    switch_to(ctx, ctx->r[0]);
    ctx->r[0] = 1;   /* we are the resumed thread: its save "returned" 1 */
}

/* End of OS_IrqHandler when a reschedule is pending: r0 = current thread, r1 = next
 * thread (each starts with its OSContext), r12 = OSi_ThreadInfo. */
static void irq_thread_switch(NdsCtx *ctx, uint32_t current_offset) {
    init_once(ctx);
    uint32_t curth = ctx->r[0], next = ctx->r[1];
    rt_w32(ctx->r[12] + current_offset, next);   /* OSi_ThreadInfo.current = next */
    bind(cur, curth, ctx);
    switch_to(ctx, next);
}
void hle_os_irq_thread_switch(NdsCtx *ctx) { irq_thread_switch(ctx, 4); }
/* Older SDKs (2004-2005) have one more field before OSThreadInfo.current. */
void hle_os_irq_thread_switch_old(NdsCtx *ctx) { irq_thread_switch(ctx, 8); }
