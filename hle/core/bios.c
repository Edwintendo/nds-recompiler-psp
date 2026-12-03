/*
 * ARM9 BIOS (SWI) high-level emulation.
 * The SWI number is bits 16-23 of the ARM comment field or the Thumb comment byte;
 * the decoder already extracts it.
 */
#include "hle.h"
#include "../plat.h"
#include "../../runtime/nds_io.h"
#include <stdlib.h>

static void intr_wait(NdsCtx *ctx, uint32_t discard, uint32_t mask) {
    uint32_t chk = nds_dtcm_base + 0x3FF8;
    if (discard) rt_w32(chk, rt_r32(chk) & ~mask);
    for (unsigned guard = 0;; guard++) {
        uint32_t f = rt_r32(chk);
        if (f & mask) { rt_w32(chk, f & ~mask); return; }
        NDS_IO32(REG_IME) = 1;   /* IntrWait enables IME itself */
        hle_halt(ctx);
        if (guard == 600) plat_log("ndsrc: IntrWait(mask=%x) still waiting after 600 frames\n", mask);
    }
}

static uint32_t isqrt32(uint32_t x) {
    uint32_t r = 0, bit = 1u << 30;
    while (bit > x) bit >>= 2;
    while (bit) {
        if (x >= r + bit) { x -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return r;
}

static void cpu_set(uint32_t src, uint32_t dst, uint32_t cnt, int fast) {
    int fill = (cnt >> 24) & 1;
    uint32_t n = cnt & 0x1FFFFF;
    if (fast || (cnt & (1u << 26))) {
        if (fast) n = (n + 7) & ~7u;
        uint32_t fv = rt_r32(src);
        for (uint32_t i = 0; i < n; i++)
            rt_w32(dst + i * 4, fill ? fv : rt_r32(src + i * 4));
    } else {
        uint32_t fv = rt_r16(src);
        for (uint32_t i = 0; i < n; i++)
            rt_w16(dst + i * 2, fill ? fv : rt_r16(src + i * 2));
    }
}

static void out_bytes(uint32_t dst, const uint8_t *buf, uint32_t len, int vram) {
    if (vram) {
        for (uint32_t i = 0; i + 1 < len; i += 2) rt_w16(dst + i, buf[i] | (buf[i + 1] << 8));
    } else {
        for (uint32_t i = 0; i < len; i++) rt_w8(dst + i, buf[i]);
    }
}

static void lz77(uint32_t src, uint32_t dst, int vram) {
    uint32_t hdr = rt_r32(src), size = hdr >> 8, o = 0;
    uint8_t *buf = malloc(size + 1);
    if (!buf) return;
    src += 4;
    while (o < size) {
        uint8_t flags = (uint8_t)rt_r8(src++);
        for (int b = 7; b >= 0 && o < size; b--) {
            if (flags & (1 << b)) {
                uint32_t b0 = rt_r8(src++), b1 = rt_r8(src++);
                uint32_t len = (b0 >> 4) + 3, disp = (((b0 & 15) << 8) | b1) + 1;
                for (uint32_t i = 0; i < len && o < size; i++, o++) buf[o] = o >= disp ? buf[o - disp] : 0;
            } else {
                buf[o++] = (uint8_t)rt_r8(src++);
            }
        }
    }
    out_bytes(dst, buf, size, vram);
    free(buf);
}

static void rle(uint32_t src, uint32_t dst, int vram) {
    uint32_t hdr = rt_r32(src), size = hdr >> 8, o = 0;
    uint8_t *buf = malloc(size + 1);
    if (!buf) return;
    src += 4;
    while (o < size) {
        uint32_t f = rt_r8(src++);
        if (f & 0x80) {
            uint32_t len = (f & 0x7F) + 3, b = rt_r8(src++);
            for (uint32_t i = 0; i < len && o < size; i++) buf[o++] = (uint8_t)b;
        } else {
            for (uint32_t i = 0; i < (f & 0x7F) + 1 && o < size; i++) buf[o++] = (uint8_t)rt_r8(src++);
        }
    }
    out_bytes(dst, buf, size, vram);
    free(buf);
}

static uint32_t crc16(uint32_t crc, uint32_t p, uint32_t len) {
    static const uint16_t val[8] = {0xC0C1, 0xC181, 0xC301, 0xC601, 0xCC01, 0xD801, 0xF001, 0xA001};
    crc &= 0xFFFF;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= rt_r8(p + i);
        for (int j = 0; j < 8; j++) {
            int carry = crc & 1;
            crc >>= 1;
            if (carry) crc ^= (uint32_t)val[j] << (7 - j);
        }
    }
    return crc & 0xFFFF;
}

void rt_swi(NdsCtx *ctx, uint32_t num, uint32_t addr) {
    uint32_t *r = ctx->r;
    switch (num) {
    case 0x03: return;                                       /* WaitByLoop */
    case 0x04: intr_wait(ctx, r[0], r[1]); return;           /* IntrWait */
    case 0x05: intr_wait(ctx, 1, 1); return;                 /* VBlankIntrWait */
    case 0x06: hle_halt(ctx); return;                        /* Halt */
    case 0x09: {                                             /* Div */
        int32_t a = (int32_t)r[0], b = (int32_t)r[1];
        if (b == 0) rt_fatal(ctx, addr, num, "SWI Div by zero");
        int32_t q = (a == INT32_MIN && b == -1) ? a : a / b;
        r[1] = (uint32_t)(a - q * b); r[0] = (uint32_t)q; r[3] = (uint32_t)(q < 0 ? -q : q);
        return;
    }
    case 0x0B: cpu_set(r[0], r[1], r[2], 0); return;         /* CpuSet */
    case 0x0C: cpu_set(r[0], r[1], r[2], 1); return;         /* CpuFastSet */
    case 0x0D: r[0] = isqrt32(r[0]); return;                 /* Sqrt */
    case 0x0E: r[0] = crc16(r[0], r[1], r[2]); return;       /* GetCRC16 */
    case 0x0F: r[0] = 0; return;                             /* IsDebugger */
    case 0x11: lz77(r[0], r[1], 0); return;                  /* LZ77UnCompReadNormalWrite8bit */
    case 0x12: lz77(r[0], r[1], 1); return;                  /* LZ77UnCompReadNormalWrite16bit */
    case 0x14: rle(r[0], r[1], 0); return;                   /* RLUnCompReadNormalWrite8bit */
    case 0x15: rle(r[0], r[1], 1); return;                   /* RLUnCompReadNormalWrite16bit */
    default:
        rt_fatal(ctx, addr, num, "unimplemented SWI");
    }
}
