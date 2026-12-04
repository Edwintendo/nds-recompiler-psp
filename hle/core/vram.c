/*
 * VRAM banks A-I and their mapping (VRAMCNT_A..I at 0x04000240-0x04000249).
 *
 * Each bank is a physical buffer. The CPU sees VRAM through 16 KB pages built from
 * the bank settings, with the mirrors of every engine window; the renderers use the
 * same page table plus the extended-palette and texture slot pointers.
 */
#include "hle.h"
#include "vram.h"
#include "../../runtime/nds_io.h"
#include <string.h>

static uint8_t bank_a[0x20000], bank_b[0x20000], bank_c[0x20000], bank_d[0x20000];
static uint8_t bank_e[0x10000], bank_f[0x4000], bank_g[0x4000], bank_h[0x8000], bank_i[0x4000];

static uint8_t *const banks[9] = { bank_a, bank_b, bank_c, bank_d, bank_e, bank_f, bank_g, bank_h, bank_i };
static const uint32_t bank_size[9] = { 0x20000, 0x20000, 0x20000, 0x20000, 0x10000, 0x4000, 0x4000, 0x8000, 0x4000 };
static const uint32_t lcdc_base[9] = { 0x06800000, 0x06820000, 0x06840000, 0x06860000, 0x06880000,
                                       0x06890000, 0x06894000, 0x06898000, 0x068A0000 };

uint8_t *vram_page[VRAM_PAGES];           /* 0x06000000-0x06FFFFFF in 16 KB pages */
uint8_t *vram_abg_extpal[4], *vram_aobj_extpal, *vram_bbg_extpal[4], *vram_bobj_extpal;
uint8_t *vram_tex[4], *vram_texpal[8];    /* 3D texture slots (128 KB) and texture palette slots (16 KB) */

static void map(uint32_t addr, uint8_t *p, uint32_t size) {
    for (uint32_t o = 0; o < size; o += VRAM_PAGE_SIZE)
        vram_page[((addr + o) - 0x06000000u) >> 14] = p + o;
}

/* Copies the pages of [base, base+win) over [base, base+span) (hardware mirrors). */
static void mirror(uint32_t base, uint32_t win, uint32_t span) {
    uint32_t first = (base - 0x06000000u) >> 14, nw = win >> 14;
    for (uint32_t i = nw; i < (span >> 14); i++) vram_page[first + i] = vram_page[first + i % nw];
}

void vram_remap(void) {
    memset(vram_page, 0, sizeof vram_page);
    memset(vram_abg_extpal, 0, sizeof vram_abg_extpal);
    memset(vram_bbg_extpal, 0, sizeof vram_bbg_extpal);
    memset(vram_tex, 0, sizeof vram_tex);
    memset(vram_texpal, 0, sizeof vram_texpal);
    vram_aobj_extpal = vram_bobj_extpal = NULL;

    for (int b = 0; b < 9; b++) {
        uint8_t cnt = nds_io[0x240 + b + (b >= 7 ? 1 : 0)];   /* 0x247 is WRAMCNT */
        if (!(cnt & 0x80)) continue;
        uint32_t mst = cnt & 7, ofs = (cnt >> 3) & 3;
        uint8_t *p = banks[b];
        uint32_t sz = bank_size[b];
        if (mst == 0) { map(lcdc_base[b], p, sz); continue; }
        switch (b) {
        case 0: case 1:   /* A, B */
            if (mst == 1) map(0x06000000u + 0x20000u * ofs, p, sz);
            else if (mst == 2) map(0x06400000u + 0x20000u * (ofs & 1), p, sz);
            else if (mst == 3) vram_tex[ofs] = p;
            break;
        case 2: case 3:   /* C, D */
            if (mst == 1) map(0x06000000u + 0x20000u * ofs, p, sz);
            else if (mst == 3) vram_tex[ofs] = p;
            else if (mst == 4) map(b == 2 ? 0x06200000u : 0x06600000u, p, sz);
            /* mst 2: ARM7 work RAM, invisible to the ARM9 */
            break;
        case 4:           /* E */
            if (mst == 1) map(0x06000000u, p, sz);
            else if (mst == 2) map(0x06400000u, p, sz);
            else if (mst == 3) for (int i = 0; i < 4; i++) vram_texpal[i] = p + i * 0x4000;
            else if (mst == 4) for (int i = 0; i < 4; i++) vram_abg_extpal[i] = p + i * 0x2000;
            break;
        case 5: case 6: { /* F, G: 16 KB, also seen 32 KB higher */
            uint32_t off = 0x4000u * (ofs & 1) + 0x10000u * (ofs >> 1);
            if (mst == 1) { map(0x06000000u + off, p, sz); map(0x06008000u + off, p, sz); }
            else if (mst == 2) { map(0x06400000u + off, p, sz); map(0x06408000u + off, p, sz); }
            else if (mst == 3) vram_texpal[(ofs & 1) + 4 * (ofs >> 1)] = p;
            else if (mst == 4) { int s = (ofs & 1) * 2; vram_abg_extpal[s] = p; vram_abg_extpal[s + 1] = p + 0x2000; }
            else if (mst == 5) vram_aobj_extpal = p;
            break;
        }
        case 7:           /* H: 32 KB at pages 0-1 and 4-5 of engine B's BG space */
            if (mst == 1) { map(0x06200000u, p, sz); map(0x06210000u, p, sz); }
            else if (mst == 2) for (int i = 0; i < 4; i++) vram_bbg_extpal[i] = p + i * 0x2000;
            break;
        case 8:           /* I: 16 KB at pages 2, 3, 6, 7 of engine B's BG space; all of its OBJ space */
            if (mst == 1) for (uint32_t o = 0x8000u; o < 0x20000u; o += 0x10000u) { map(0x06200000u + o, p, sz); map(0x06204000u + o, p, sz); }
            else if (mst == 2) for (uint32_t o = 0; o < 0x20000u; o += 0x4000u) map(0x06600000u + o, p, sz);
            else if (mst == 3) vram_bobj_extpal = p;
            break;
        }
    }
    mirror(0x06000000u, 0x80000u, 0x200000u);   /* engine A BG   (512 KB window) */
    mirror(0x06200000u, 0x20000u, 0x200000u);   /* engine B BG   (128 KB) */
    mirror(0x06400000u, 0x40000u, 0x200000u);   /* engine A OBJ  (256 KB) */
    mirror(0x06600000u, 0x20000u, 0x200000u);   /* engine B OBJ  (128 KB) */
    mirror(0x06800000u, 0xA4000u, 0x800000u);   /* LCDC */
    nds_mem_remap();
}

void vram_init(void) {
    for (int b = 0; b < 9; b++) memset(banks[b], 0, bank_size[b]);
    vram_remap();
}

uint8_t *vram_lcdc_bank(int b) { return banks[b]; }
