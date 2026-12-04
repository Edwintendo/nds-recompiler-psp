/*
 * ARM9 I/O register HLE.
 *
 * Implemented: the hardware divider and square-root units (results are computed at
 * write time, so the busy bits always read as 0), IF write-1-to-clear, and VCOUNT
 * driven by the platform's frame counter. Everything else is plain storage for now;
 * the render / sound / IPC HLE modules hook in here as they are written.
 */
#include "nds_io.h"
#include "../core/hle.h"
#include "../core/vram.h"
#include "../core/gx.h"
#include "../plat.h"
#include <string.h>

uint8_t nds_io[NDS_IO_SIZE] __attribute__((aligned(8)));

/* ARM7 side of the IPCSYNC handshake (NitroSDK PXI init): each time the ARM9 echoes
 * the ARM7's nibble back, the ARM7 moves on to the next value. The ARM9 finishes once
 * it has seen several changes and the value is back at 0. */
static uint32_t arm7_sync;

static uint64_t isqrt64(uint64_t x) {
    uint64_t r = 0, bit = 1ull << 62;
    while (bit > x) bit >>= 2;
    while (bit) {
        if (x >= r + bit) { x -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return r;
}

static void div_update(void) {
    uint32_t mode = NDS_IO16(REG_DIVCNT) & 3;
    int64_t num, den, q, r;
    if (mode == 0) { num = (int32_t)NDS_IO32(0x290); den = (int32_t)NDS_IO32(0x298); }
    else if (mode == 1) { num = *(int64_t *)(nds_io + 0x290); den = (int32_t)NDS_IO32(0x298); }
    else { num = *(int64_t *)(nds_io + 0x290); den = *(int64_t *)(nds_io + 0x298); }
    uint16_t cnt = NDS_IO16(REG_DIVCNT) & ~0xC000u;
    if (*(int64_t *)(nds_io + 0x298) == 0) cnt |= 0x4000;   /* division by zero flag */
    if (den == 0) {
        /* hardware result for x/0 (upper-word quirks of the 32-bit mode not modelled yet) */
        q = (num < 0) ? 1 : -1;
        r = num;
    } else if (num == INT64_MIN && den == -1) {
        q = num; r = 0;
    } else {
        q = num / den; r = num % den;
    }
    *(int64_t *)(nds_io + 0x2A0) = q;
    *(int64_t *)(nds_io + 0x2A8) = r;
    NDS_IO16(REG_DIVCNT) = cnt;
}

static void sqrt_update(void) {
    uint64_t x = (NDS_IO16(REG_SQRTCNT) & 1) ? *(uint64_t *)(nds_io + 0x2B8) : NDS_IO32(0x2B8);
    NDS_IO32(0x2B4) = (uint32_t)isqrt64(x);
}

uint32_t hle_pxi_read_cnt(void);
void hle_pxi_write_cnt(uint32_t v);
void hle_pxi_send(uint32_t word);
uint32_t hle_pxi_recv(void);
void hle_cart_start(uint32_t ctrl);
uint32_t hle_cart_read_data(void);
void hle_dma_write_cnt(int ch);
uint32_t hle_timer_read(uint32_t off, int size);
void hle_timer_write(uint32_t off, uint32_t val, int size);

/* The GX FIFO is always empty here, so its "less than half full" / "empty" interrupt
 * condition holds whenever it is enabled in GXSTAT (bits 30-31). */
void hle_gx_fifo_irq(void) {
    /* raised once: level-triggered, it stays pending until the game acknowledges it */
    if ((NDS_IO32(0x600) >> 30) && !(NDS_IO32(REG_IF) & (1u << 21))) hle_irq_raise(1u << 21);
}



uint32_t nds_io_read(uint32_t a, int size) {
    uint32_t off = a & 0xFFFFFF;
    if (off == 0x100010) return hle_cart_read_data();
    if (off == 0x100000) return hle_pxi_recv();
    if (off == 0x184) return hle_pxi_read_cnt();
    if (off >= 0x100 && off < 0x110) return hle_timer_read(off, size);
    if (off == 0x130 || off == 0x131) {   /* KEYINPUT, active low */
        uint32_t v = ~plat_keys() & 0x3FFu;
        return off == 0x130 ? v : v >> 8;
    }
    if (off >= 0x604 && off < 0x6A4) return gx_read(off) >> ((off & 3) * 8);
    if (off >= 0x600 && off < 0x604) {
        /* GXSTAT: geometry engine idle, command FIFO empty (no 3D renderer yet) */
        uint32_t v = (NDS_IO32(0x600) & 0xC0000000u) | (1u << 25) | (1u << 26);
        return v >> ((off & 3) * 8);
    }
    if (off + size > NDS_IO_SIZE) return 0;
    if (off == REG_IPCSYNC)
        return (NDS_IO16(REG_IPCSYNC) & 0xFFF0u) | arm7_sync;
    if (size == 4) return *(uint32_t *)(nds_io + off);
    if (size == 2) return *(uint16_t *)(nds_io + off);
    return nds_io[off];
}

void nds_io_write(uint32_t a, uint32_t v, int size) {
    uint32_t off = a & 0xFFFFFF;
    if (off + size > NDS_IO_SIZE) return;
    if (off >= 0x400 && off < 0x600 && size == 4) {
        if (off < 0x440) { gx_fifo_write(v); hle_gx_fifo_irq(); }
        else gx_port_write((off - 0x400) >> 2, v);
        return;
    }
    if (off == 0x184) { hle_pxi_write_cnt(v); return; }
    if (off >= 0x100 && off < 0x110) { hle_timer_write(off, v, size); hle_irq_poll(); return; }
    if (off == 0x188) { hle_pxi_send(v); return; }
    if (off >= REG_IF && off < REG_IF + 4) {       /* write 1 to clear */
        uint32_t m = (size == 4) ? v : (size == 2 ? v << ((off & 2) * 8) : v << ((off & 3) * 8));
        NDS_IO32(REG_IF) &= ~m;
        hle_irq_update_line();
        return;
    }
    if (off == REG_IPCSYNC && size >= 2 && ((v >> 8) & 0xFu) == arm7_sync)
        arm7_sync = (arm7_sync - 1u) & 0xFu;
    if (size == 4) *(uint32_t *)(nds_io + off) = v;
    else if (size == 2) *(uint16_t *)(nds_io + off) = (uint16_t)v;
    else nds_io[off] = (uint8_t)v;
    if (off <= 0x1A7 && off + size > 0x1A7 && (NDS_IO32(0x1A4) & (1u << 31))) hle_cart_start(NDS_IO32(0x1A4));
    else if (off >= 0xB0 && off < 0xE0 && (off - 0xB0) % 12 <= 11 && (off - 0xB0) % 12 + size > 11)
        hle_dma_write_cnt((off - 0xB0) / 12);   /* write reached the enable bit */
    if ((off >= REG_IME && off < REG_IME + 4) || (off >= REG_IE && off < REG_IE + 4)) hle_irq_poll();
    if (off >= 0x400 && off < 0x604) hle_gx_fifo_irq();   /* GX FIFO written or GXSTAT IRQ mode set */
    if (off < 0x24A && off + size > 0x240) vram_remap();   /* VRAMCNT_A..I */
    if (off >= REG_DIVCNT && off < 0x2A0) div_update();
    else if (off >= REG_SQRTCNT && off < 0x2C0 && !(off >= 0x2B4 && off < 0x2B8)) sqrt_update();
}
