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
#include "gx.h"
#include <string.h>
#include <stdlib.h>

#define BIOS_IRQ_RETURN 0xFFFF0290u

NdsCtx *nds_ctx;   /* the CPU context, for interrupts raised from inside I/O accesses */
volatile uint32_t nds_irq_line;

/* Level-triggered sources are sampled when interrupts are checked: the GX FIFO is
 * always empty here, so its interrupt holds whenever GXSTAT enables it. */
static void sample_levels(void) {
    if (NDS_IO32(0x600) >> 30) NDS_IO32(REG_IF) |= 1u << 21;
}

void hle_irq_update_line(void) {
    sample_levels();
    nds_irq_line = (NDS_IO32(REG_IME) & 1) && (NDS_IO32(REG_IE) & NDS_IO32(REG_IF));
}

void hle_irq_raise(uint32_t bits) {
    NDS_IO32(REG_IF) |= bits;
    hle_irq_update_line();
    hle_irq_poll();
}

/* Deliver a pending interrupt now if the CPU would take it. Called whenever IF, IE, IME
 * or the CPSR I bit change, which is where real hardware would take it at the latest. */
void hle_irq_poll(void) {
    /* No reentrancy guard: the handler runs with the CPSR I bit set, which stops nested
     * delivery, and a guard would stay set when a thread switch suspends this call. */
    hle_irq_update_line();
    for (int guard = 0; guard < 8; guard++) {
        if (!nds_ctx || !(NDS_IO32(REG_IME) & 1) || (nds_ctx->ctrl & NDS_CPSR_I)) break;
        if (!(NDS_IO32(REG_IE) & NDS_IO32(REG_IF))) break;
        hle_irq_dispatch(nds_ctx);
    }
    hle_irq_update_line();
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
void hle_timer_tick(void);
void hle_pxi_vblank(void);
void hle_halt(NdsCtx *ctx) {
    /* X/Y reach the ARM9 through the ARM7, in shared RAM (active low, bit 15 = lid closed) */
    uint32_t keys = plat_keys();
    rt_w16(0x027FFFA8u, (uint16_t)((~keys & 0x0C00u) | 0x2000u));
    /* the ARM7 counts VBlanks in shared RAM (OS_GetVBlankCount); games time animations
     * and play time by it (found in Egg of Time's runtime, a Chrono Trigger DS recomp) */
    rt_w32(0x027FFC3Cu, rt_r32(0x027FFC3Cu) + 1);
    gx_vblank();
    plat_frame_ready();
    plat_wait_vblank();
    ctx->cycles += 560190;                    /* ARM9 cycles per frame at 33.51 MHz (bus clock) */
    NDS_IO16(REG_VCOUNT) = 192;
    NDS_IO16(REG_DISPSTAT) |= 1;              /* in VBlank */
    hle_timer_tick();
    hle_pxi_vblank();
    if (NDS_IO16(REG_DISPSTAT) & 8) hle_irq_raise(IRQ_VBLANK);
    /* VCOUNT match: lines are not emulated, so it fires once per frame, with VBlank
     * (some games pace themselves on it instead of VBlank, usually at line 192) */
    if (NDS_IO16(REG_DISPSTAT) & 0x10) {   /* HBlank: also once per frame (no scanlines) */
        NDS_IO16(REG_DISPSTAT) |= 2;
        hle_irq_raise(1u << 1);
    }
    if (NDS_IO16(REG_DISPSTAT) & 0x20) {
        NDS_IO16(REG_DISPSTAT) |= 4;
        hle_irq_raise(1u << 2);
    }
    hle_irq_dispatch(ctx);
    NDS_IO16(REG_DISPSTAT) &= ~7u;
    NDS_IO16(REG_VCOUNT) = 0;
}
