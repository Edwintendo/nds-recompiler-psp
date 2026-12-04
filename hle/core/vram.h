#ifndef NDS_VRAM_H
#define NDS_VRAM_H
#include <stdint.h>

#define VRAM_PAGE_SIZE 0x4000u
#define VRAM_PAGES     1024u          /* 16 MB of address space at 0x06000000 */

extern uint8_t *vram_page[VRAM_PAGES];
extern uint8_t *vram_abg_extpal[4], *vram_aobj_extpal, *vram_bbg_extpal[4], *vram_bobj_extpal;
extern uint8_t *vram_tex[4], *vram_texpal[8];

void vram_init(void);
void vram_remap(void);                /* after a VRAMCNT write */
uint8_t *vram_lcdc_bank(int bank);    /* 0 = A ... 8 = I */

/* Renderer-side reads (NULL page reads as 0). */
static inline uint8_t *vram_ptr(uint32_t a) {
    uint8_t *p = vram_page[((a - 0x06000000u) >> 14) & (VRAM_PAGES - 1)];
    return p ? p + (a & (VRAM_PAGE_SIZE - 1)) : (uint8_t *)0;
}
static inline uint32_t vram_r8(uint32_t a) { uint8_t *p = vram_ptr(a); return p ? *p : 0; }
static inline uint32_t vram_r16(uint32_t a) { uint8_t *p = vram_ptr(a & ~1u); return p ? *(uint16_t *)p : 0; }

#endif
