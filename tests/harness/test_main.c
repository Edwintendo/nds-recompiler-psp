/*
 * Test runner: loads a raw code blob, sets registers, calls the translated entry
 * function and prints the final state, so tests can compare it with Unicorn.
 *
 * usage: test_main blob base entry cpsr r0..r15 dump_addr dump_len dump_file
 */
#include "../../hle/core/hle.h"
#include <stdio.h>
#include <stdlib.h>

#define MAGIC_LR 0x02FFFFF0u

int main(int argc, char **argv) {
    if (argc != 24) { fprintf(stderr, "bad args (%d)\n", argc); return 2; }
    static NdsCtx ctx;
    nds_mem_init();
    uint32_t base = strtoul(argv[2], 0, 16), entry = strtoul(argv[3], 0, 16);
    uint32_t cpsr = strtoul(argv[4], 0, 16);
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    uint8_t *p = nds_mem_ptr(base, 1);
    size_t got = fread(p, 1, NDS_MAIN_SIZE, f);
    (void)got;
    fclose(f);
    for (int i = 0; i < 16; i++) ctx.r[i] = strtoul(argv[5 + i], 0, 16);
    ctx.n = cpsr >> 31; ctx.z = (cpsr >> 30) & 1; ctx.c = (cpsr >> 29) & 1; ctx.v = (cpsr >> 28) & 1;
    ctx.ctrl = cpsr & 0xFF;
    ctx.r[14] = MAGIC_LR;
    rt_call(&ctx, entry);
    for (int i = 0; i < 16; i++) printf("r%d=%08x\n", i, ctx.r[i]);
    printf("nzcv=%u%u%u%u\n", ctx.n, ctx.z, ctx.c, ctx.v);
    printf("q=%u\n", ctx.q);
    uint32_t da = strtoul(argv[21], 0, 16), dl = strtoul(argv[22], 0, 16);
    FILE *o = fopen(argv[23], "wb");
    for (uint32_t i = 0; i < dl; i++) fputc(rt_r8(da + i), o);
    fclose(o);
    return 0;
}
