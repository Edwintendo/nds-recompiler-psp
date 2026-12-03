/*
 * DS ARM9 memory map (slow paths). Main RAM and DTCM have inline fast paths in nds_rt.h.
 *
 * VRAM is modelled as flat per-region buffers for now; bank mapping (VRAMCNT) is the
 * job of the future render HLE, which will own these buffers.
 */
#include "nds_rt.h"
#include "nds_io.h"
#include <string.h>

static uint8_t main_ram[NDS_MAIN_SIZE] __attribute__((aligned(64)));
static uint8_t itcm_ram[NDS_ITCM_SIZE] __attribute__((aligned(64)));
static uint8_t dtcm_ram[NDS_DTCM_SIZE] __attribute__((aligned(64)));
static uint8_t wram[NDS_WRAM_SIZE] __attribute__((aligned(64)));
static uint8_t palette[0x800] __attribute__((aligned(64)));
static uint8_t oam[0x800] __attribute__((aligned(64)));
static uint8_t vram_bg_a[0x80000], vram_bg_b[0x20000], vram_obj_a[0x40000], vram_obj_b[0x20000];
static uint8_t vram_lcdc[0xA4000];

uint8_t *nds_main = main_ram;
uint8_t *nds_itcm = itcm_ram;
uint8_t *nds_dtcm = dtcm_ram;
uint32_t nds_dtcm_base = 0x027E0000u;   /* moved by CP15 c9,c1,0 writes */
uint32_t nds_itcm_limit = 0x02000000u;  /* ITCM mirrored over 0 .. limit */

uint8_t *nds_page[NDS_PAGES];
uint32_t rt_bounce[16];

static uint8_t *region(uint32_t a, uint32_t *size);

/* Pages are mapped only when a whole 16 KB page is backed by one buffer. */
void nds_mem_remap(void) {
    for (uint32_t i = 0; i < NDS_PAGES; i++) {
        uint32_t a = i << NDS_PAGE_SHIFT, size;
        uint8_t *p = region(a, &size);
        nds_page[i] = (p && size >= NDS_PAGE_MASK + 1u && (a % size) + NDS_PAGE_MASK + 1u <= size) ? p : NULL;
    }
}

void nds_mem_init(void) {
    memset(main_ram, 0, sizeof main_ram);
    memset(itcm_ram, 0, sizeof itcm_ram);
    memset(dtcm_ram, 0, sizeof dtcm_ram);
    memset(wram, 0, sizeof wram);
    memset(palette, 0, sizeof palette);
    memset(oam, 0, sizeof oam);
    nds_mem_remap();
}

uint32_t *rt_blkr_slow(uint32_t a, uint32_t bytes) {
    for (uint32_t i = 0; i < bytes / 4; i++) rt_bounce[i] = rt_r32(a + i * 4);
    return rt_bounce;
}

void rt_blkw_flush(uint32_t a, uint32_t bytes) {
    for (uint32_t i = 0; i < bytes / 4; i++) rt_w32(a + i * 4, rt_bounce[i]);
}

/* Host pointer to a plain RAM range (no MMIO), or NULL. */
static uint8_t *region(uint32_t a, uint32_t *size) {
    if ((a - nds_dtcm_base) < NDS_DTCM_SIZE) { *size = NDS_DTCM_SIZE; return dtcm_ram + (a & (NDS_DTCM_SIZE - 1)); }
    if (a < nds_itcm_limit) { *size = NDS_ITCM_SIZE; return itcm_ram + (a & (NDS_ITCM_SIZE - 1)); }
    switch (a >> 24) {
    case 0x02: *size = NDS_MAIN_SIZE; return main_ram + (a & (NDS_MAIN_SIZE - 1));
    case 0x03: *size = NDS_WRAM_SIZE; return wram + (a & (NDS_WRAM_SIZE - 1));
    case 0x05: *size = 0x800; return palette + (a & 0x7FF);
    case 0x07: *size = 0x800; return oam + (a & 0x7FF);
    case 0x06:
        switch ((a >> 20) & 0xF) {
        case 0x0: case 0x1: *size = sizeof vram_bg_a; return vram_bg_a + (a % sizeof vram_bg_a);
        case 0x2: case 0x3: *size = sizeof vram_bg_b; return vram_bg_b + (a % sizeof vram_bg_b);
        case 0x4: case 0x5: *size = sizeof vram_obj_a; return vram_obj_a + (a % sizeof vram_obj_a);
        case 0x6: case 0x7: *size = sizeof vram_obj_b; return vram_obj_b + (a % sizeof vram_obj_b);
        default:            *size = sizeof vram_lcdc; return vram_lcdc + ((a & 0xFFFFF) % sizeof vram_lcdc);
        }
    }
    return NULL;
}

uint8_t *nds_mem_ptr(uint32_t a, uint32_t len) {
    uint32_t size;
    uint8_t *p = region(a, &size);
    if (!p) return NULL;
    /* the range must not cross the end of its (mirrored) region */
    uint32_t off = (uint32_t)(a % size);
    return off + len <= size ? p : NULL;
}

uint32_t rt_r32_slow(uint32_t a) {
    uint32_t s; uint8_t *p = region(a, &s);
    if (p) return *(uint32_t *)p;
    if ((a >> 24) == 0x04) return nds_io_read(a, 4);
    return 0;
}
uint32_t rt_r16_slow(uint32_t a) {
    uint32_t s; uint8_t *p = region(a, &s);
    if (p) return *(uint16_t *)p;
    if ((a >> 24) == 0x04) return nds_io_read(a, 2);
    return 0;
}
uint32_t rt_r8_slow(uint32_t a) {
    uint32_t s; uint8_t *p = region(a, &s);
    if (p) return *p;
    if ((a >> 24) == 0x04) return nds_io_read(a, 1);
    return 0;
}
void rt_w32_slow(uint32_t a, uint32_t v) {
    uint32_t s; uint8_t *p = region(a, &s);
    if (p) { *(uint32_t *)p = v; return; }
    if ((a >> 24) == 0x04) nds_io_write(a, v, 4);
}
void rt_w16_slow(uint32_t a, uint32_t v) {
    uint32_t s; uint8_t *p = region(a, &s);
    if (p) { *(uint16_t *)p = (uint16_t)v; return; }
    if ((a >> 24) == 0x04) nds_io_write(a, v, 2);
}
void rt_w8_slow(uint32_t a, uint32_t v) {
    uint32_t s; uint8_t *p = region(a, &s);
    /* palette/VRAM/OAM ignore byte writes on real hardware */
    if (p) { if ((a >> 24) < 0x05 || (a >> 24) > 0x07) *p = (uint8_t)v; return; }
    if ((a >> 24) == 0x04) nds_io_write(a, v, 1);
}
