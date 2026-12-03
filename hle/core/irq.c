/*
 * Interrupt delivery at safe points.
 *
 * Interrupts are never asynchronous: they are delivered when the game waits (SWI
 * Halt / IntrWait / VBlankIntrWait, CP15 wait-for-interrupt). The game's handler is
 * called the way the ARM9 BIOS calls it: IRQ mode, IRQs disabled, r0 = 0x04000000,
 * scratch registers restored afterwards.
 *
 * Not modelled yet: NitroSDK thread switches performed from the IRQ return path
 * (OS_RescheduleThread). That needs guest threads as coroutines, like PS2RC does.
 */
#include "hle.h"
#include "../../runtime/nds_io.h"
#include "../plat.h"
#include <string.h>

#define BIOS_IRQ_RETURN 0xFFFF0290u

void hle_irq_raise(uint32_t bits) {
    NDS_IO32(REG_IF) |= bits;
}

void hle_irq_dispatch(NdsCtx *ctx) {
    if (!(NDS_IO32(REG_IME) & 1)) return;
    if (!(NDS_IO32(REG_IE) & NDS_IO32(REG_IF))) return;
    if (ctx->ctrl & NDS_CPSR_I) return;
    uint32_t handler = rt_r32(nds_dtcm_base + 0x3FFC);
    if (!handler) return;

    uint32_t saved[13];
    memcpy(saved, ctx->r, sizeof saved);
    uint32_t cpsr = rt_mrs(ctx, 0), old_spsr = ctx->spsr;

    hle_set_ctrl(ctx, NDS_MODE_IRQ | NDS_CPSR_I);   /* ARM state, IRQ mode */
    ctx->spsr = cpsr;
    ctx->r[13] -= 24;                                /* BIOS pushes r0-r3, r12, lr */
    ctx->r[0] = 0x04000000u;
    ctx->r[14] = BIOS_IRQ_RETURN;
    rt_call(ctx, handler);
    ctx->r[13] += 24;

    hle_set_ctrl(ctx, cpsr & 0xFFu);
    ctx->n = cpsr >> 31; ctx->z = (cpsr >> 30) & 1; ctx->c = (cpsr >> 29) & 1; ctx->v = (cpsr >> 28) & 1;
    ctx->spsr = old_spsr;
    memcpy(ctx->r, saved, sizeof saved);
}

/* One frame passes: VBlank starts, the IRQ is delivered if enabled. */
void hle_halt(NdsCtx *ctx) {
    plat_wait_vblank();
    ctx->cycles += 560190;                    /* ARM9 cycles per frame at 33.51 MHz (bus clock) */
    NDS_IO16(REG_VCOUNT) = 192;
    NDS_IO16(REG_DISPSTAT) |= 1;              /* in VBlank */
    if (NDS_IO16(REG_DISPSTAT) & 8) hle_irq_raise(IRQ_VBLANK);
    hle_irq_dispatch(ctx);
    NDS_IO16(REG_DISPSTAT) &= ~1u;
    NDS_IO16(REG_VCOUNT) = 0;
}
