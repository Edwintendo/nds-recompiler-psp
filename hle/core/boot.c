/*
 * Boot: load the image container written by the translator (nds_image.bin, made on
 * the user's machine from the user's ROM) and set up the CPU state the ARM9 BIOS
 * leaves behind before jumping to the game's entry point.
 *
 * Container: "NDSI" u32 version=1, u32 entry (bit 0 = Thumb), u32 count,
 *            then count x { u32 addr, u32 size, size bytes }.
 */
#include "hle.h"
#include "../plat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t rd32(FILE *f) {
    uint8_t b[4];
    if (fread(b, 1, 4, f) != 4) return 0xFFFFFFFFu;
    return b[0] | (b[1] << 8) | (b[2] << 16) | ((uint32_t)b[3] << 24);
}

int hle_load_image(const char *path, uint32_t *entry) {
    FILE *f = fopen(path, "rb");
    if (!f) { plat_log("ndsrc: cannot open %s\n", path); return -1; }
    char magic[4];
    if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "NDSI", 4) || rd32(f) != 1) {
        plat_log("ndsrc: %s is not an NDSI v1 image\n", path);
        fclose(f);
        return -1;
    }
    *entry = rd32(f);
    uint32_t count = rd32(f);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t addr = rd32(f), size = rd32(f);
        uint8_t *p = nds_mem_ptr(addr, size);
        if (!p) { plat_log("ndsrc: segment %08x+%x is not plain RAM\n", addr, size); fclose(f); return -1; }
        if (fread(p, 1, size, f) != size) { plat_log("ndsrc: short read\n"); fclose(f); return -1; }
    }
    fclose(f);
    return 0;
}

/* CPU state after the ARM9 BIOS: DTCM at 0x00800000, stacks per mode, SYS mode, IRQs off. */
void hle_boot(NdsCtx *ctx, uint32_t entry) {
    memset(ctx, 0, sizeof *ctx);
    nds_ctx = ctx;
    nds_dtcm_base = 0x00800000u;
    nds_mem_remap();
    hle_shared_init();
    ctx->ctrl = NDS_MODE_SVC | NDS_CPSR_I;
    ctx->r[13] = 0x00803FC0u;
    hle_set_ctrl(ctx, NDS_MODE_IRQ | NDS_CPSR_I);
    ctx->r[13] = 0x00803FA0u;
    hle_set_ctrl(ctx, NDS_MODE_SYS | NDS_CPSR_I);
    ctx->r[13] = 0x00803EC0u;
    ctx->r[14] = 0xFFFF0000u;   /* returning from the entry point ends the run */
    plat_log("ndsrc: boot at %08x (%s)\n", entry & ~1u, (entry & 1) ? "thumb" : "arm");
    rt_call(ctx, entry);
    plat_log("ndsrc: entry point returned, r0=%08x r1=%08x r2=%08x r3=%08x\n",
             ctx->r[0], ctx->r[1], ctx->r[2], ctx->r[3]);
}
