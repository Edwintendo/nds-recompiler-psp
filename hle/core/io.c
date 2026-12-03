/*
 * ARM9 I/O register HLE.
 *
 * Implemented: the hardware divider and square-root units (results are computed at
 * write time, so the busy bits always read as 0), IF write-1-to-clear, and VCOUNT
 * driven by the platform's frame counter. Everything else is plain storage for now;
 * the render / sound / IPC HLE modules hook in here as they are written.
 */
#include "nds_io.h"
#include <string.h>

uint8_t nds_io[NDS_IO_SIZE] __attribute__((aligned(8)));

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

uint32_t nds_io_read(uint32_t a, int size) {
    uint32_t off = a & 0xFFFFFF;
    if (off + size > NDS_IO_SIZE) return 0;
    if (size == 4) return *(uint32_t *)(nds_io + off);
    if (size == 2) return *(uint16_t *)(nds_io + off);
    return nds_io[off];
}

void nds_io_write(uint32_t a, uint32_t v, int size) {
    uint32_t off = a & 0xFFFFFF;
    if (off + size > NDS_IO_SIZE) return;
    if (off >= REG_IF && off < REG_IF + 4) {       /* write 1 to clear */
        uint32_t m = (size == 4) ? v : (size == 2 ? v << ((off & 2) * 8) : v << ((off & 3) * 8));
        NDS_IO32(REG_IF) &= ~m;
        return;
    }
    if (size == 4) *(uint32_t *)(nds_io + off) = v;
    else if (size == 2) *(uint16_t *)(nds_io + off) = (uint16_t)v;
    else nds_io[off] = (uint8_t)v;
    if (off >= REG_DIVCNT && off < 0x2A0) div_update();
    else if (off >= REG_SQRTCNT && off < 0x2C0 && !(off >= 0x2B4 && off < 0x2B8)) sqrt_update();
}
