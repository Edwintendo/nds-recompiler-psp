/*
 * DMA controller (4 channels at 0x040000B0 + 12*n). Transfers run instantly:
 * immediate-timing channels when enabled, card-timing channels when a card transfer
 * starts. Other timings (VBlank, HBlank, display, GX FIFO) are recorded but not run
 * yet; the render HLE will drive them.
 */
#include "hle.h"
#include "gx.h"
#include "../../runtime/nds_io.h"
#include "../plat.h"
#include <stdlib.h>

uint32_t hle_cart_read_data(void);
int hle_cart_busy(void);
void hle_gx_fifo_irq(void);

#define DMA_BASE 0x0B0u

static void run(int ch) {
    uint32_t o = DMA_BASE + 12u * ch;
    uint32_t src = NDS_IO32(o), dst = NDS_IO32(o + 4), cnt = NDS_IO32(o + 8);
    uint32_t n = cnt & 0x1FFFFF, word = (cnt >> 26) & 1, timing = (cnt >> 27) & 7;
    uint32_t step = word ? 4 : 2;
    int dctl = (cnt >> 21) & 3, sctl = (cnt >> 23) & 3;
    if (n == 0) n = 0x200000;
    /* card timing with repeat (the SDK's usual setup: count 1, repeat) moves one unit per
     * word the card delivers, so it runs until the whole card block has been read */
    if (timing == 5 && ((cnt >> 25) & 1)) n = 0x200000;
    /* fast path: words from RAM into the GX command FIFO (the bulk of 3D drawing) */
    if (word && timing != 5 && dst - 0x04000400u < 0x40u && (dctl == 2 || dctl == 3) && sctl == 0) {
        const uint8_t *sp = nds_mem_ptr(src, n * 4);
        if (sp) {
            for (uint32_t i = 0; i < n; i++) gx_fifo_write(((const uint32_t *)sp)[i]);
            src += n * 4;
            n = 0;
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        if (timing == 5 && !hle_cart_busy()) break;
        uint32_t v;
        if (timing == 5) v = hle_cart_read_data();
        else v = word ? rt_r32(src) : rt_r16(src);
        if (word) rt_w32(dst, v); else rt_w16(dst, v);
        if (sctl == 0) src += step; else if (sctl == 1) src -= step;
        if (dctl == 0 || dctl == 3) dst += step; else if (dctl == 1) dst -= step;
    }
    NDS_IO32(o) = src;   /* internal registers, approximated */
    if (dctl != 3) NDS_IO32(o + 4) = dst;
    if (!((cnt >> 25) & 1) || timing == 0 || timing == 7) NDS_IO32(o + 8) &= ~(1u << 31);   /* done */
    if ((cnt >> 30) & 1) hle_irq_raise(1u << (8 + ch));
    if (timing == 7 || (NDS_IO32(o + 4) - 0x04000400u) < 0x200u) hle_gx_fifo_irq();
}

/* timing 0 = immediately; timing 7 = GX command FIFO, which never stalls here (the
 * geometry engine is reported idle), so it also runs immediately */
void hle_dma_write_cnt(int ch) {
    uint32_t cnt = NDS_IO32(DMA_BASE + 12u * ch + 8);
    static int trace = -1;
    if (trace < 0) trace = getenv("NDSRC_TRACE_DMA") != NULL;
    if (trace)
        plat_log("dma%d src %08x dst %08x cnt %08x (timing %u)\n", ch, NDS_IO32(DMA_BASE + 12u * ch),
                 NDS_IO32(DMA_BASE + 12u * ch + 4), cnt, (cnt >> 27) & 7);
    uint32_t timing = (cnt >> 27) & 7;
    if ((cnt >> 31) && (timing == 0 || timing == 7)) run(ch);
}

void hle_dma_card_start(void) {
    for (int ch = 0; ch < 4; ch++) {
        uint32_t cnt = NDS_IO32(DMA_BASE + 12u * ch + 8);
        if ((cnt >> 31) && ((cnt >> 27) & 7) == 5) { run(ch); return; }
    }
}
