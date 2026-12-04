/*
 * DS 2D engines A and B, rendered in software one scanline at a time.
 *
 * Covered: display modes (off / graphics / VRAM display), BG modes 0-5 (text, affine,
 * extended: affine-tiled with 16-bit entries, 256-colour and direct-colour bitmaps),
 * extended BG/OBJ palettes, sprites (normal, affine, double size, 4/8 bpp, 1D/2D
 * mapping, bitmap sprites in 1D), priorities, BLDCNT alpha / brightness, semi-transparent
 * sprites and master brightness.
 * Not yet: windows, mosaic, large bitmap (mode 6), main-memory display, 3D on BG0
 * (comes from the 3D renderer, transparent until then), mid-frame register changes.
 *
 * The result goes to gpu_top / gpu_bottom as 0x00RRGGBB, picked by POWCNT1 bit 15.
 */
#include "hle.h"
#include "vram.h"
#include "gpu.h"
#include "gx.h"
#include "../../runtime/nds_io.h"
#include <string.h>

uint32_t gpu_top[256 * 192], gpu_bottom[256 * 192];

#define LAYER_BG(n)  (n)
#define LAYER_OBJ    4
#define LAYER_BD     5

typedef struct {
    uint32_t io;              /* register block offset in nds_io: 0x0000 or 0x1000 */
    uint32_t bg_base, obj_base, pal, oam;
    int is_a;
} Engine;

static const Engine eng[2] = {
    { 0x0000, 0x06000000u, 0x06400000u, 0x000, 0x000, 1 },
    { 0x1000, 0x06200000u, 0x06600000u, 0x400, 0x400, 0 },
};

static inline uint16_t pal16(uint32_t off) {
    uint8_t *p = nds_mem_ptr(0x05000000u + off, 2);
    return p ? *(uint16_t *)p : 0;
}
static inline uint16_t oam16(uint32_t off) {
    uint8_t *p = nds_mem_ptr(0x07000000u + off, 2);
    return p ? *(uint16_t *)p : 0;
}
static inline uint16_t ext16(uint8_t *slot, uint32_t idx) {
    return slot ? *(uint16_t *)(slot + idx * 2) : 0;
}

/* One scanline of one layer: colour (bit 15 = opaque) per pixel. */
typedef struct {
    uint16_t c[256];
    uint8_t prio[256];
    uint8_t semi[256];        /* OBJ only: semi-transparent sprite */
} Line;

static void text_bg(const Engine *e, int bg, int line, Line *out) {
    uint32_t dispcnt = NDS_IO32(e->io);
    uint16_t cnt = NDS_IO16(e->io + 0x08 + bg * 2);
    uint32_t hofs = NDS_IO16(e->io + 0x10 + bg * 4) & 0x1FF, vofs = NDS_IO16(e->io + 0x12 + bg * 4) & 0x1FF;
    uint32_t chr = e->bg_base + ((cnt >> 2) & 15) * 0x4000u + (e->is_a ? ((dispcnt >> 24) & 7) * 0x10000u : 0);
    uint32_t scr = e->bg_base + ((cnt >> 8) & 31) * 0x800u + (e->is_a ? ((dispcnt >> 27) & 7) * 0x10000u : 0);
    int w = (cnt & 0x4000) ? 512 : 256, h = (cnt & 0x8000) ? 512 : 256;
    int bpp8 = (cnt >> 7) & 1;
    int extpal = bpp8 && (dispcnt & (1u << 30));
    int slot = bg < 2 && (cnt & 0x2000) ? bg + 2 : bg;
    uint8_t *xp = extpal ? (e->is_a ? vram_abg_extpal[slot] : vram_bbg_extpal[slot]) : NULL;
    uint32_t y = (line + vofs) & (h - 1);
    for (int px = 0; px < 256; px++) {
        uint32_t x = (px + hofs) & (w - 1);
        uint32_t block = (x >> 8) + (y >> 8) * (w >> 8);
        uint32_t ent = vram_r16(scr + block * 0x800u + (((y & 255) >> 3) * 32 + ((x & 255) >> 3)) * 2);
        uint32_t tx = x & 7, ty = y & 7;
        if (ent & 0x400) tx = 7 - tx;
        if (ent & 0x800) ty = 7 - ty;
        uint32_t tile = ent & 0x3FF, pal = ent >> 12, idx;
        if (bpp8) idx = vram_r8(chr + tile * 64 + ty * 8 + tx);
        else idx = (vram_r8(chr + tile * 32 + ty * 4 + tx / 2) >> ((tx & 1) * 4)) & 15;
        if (!idx) continue;
        uint16_t col = bpp8 ? (extpal ? ext16(xp, pal * 256 + idx) : pal16(e->pal + idx * 2))
                            : pal16(e->pal + (pal * 16 + idx) * 2);
        out->c[px] = col | 0x8000;
    }
}

/* Affine reference point for this line (registers are 20.8 fixed point, 28 bits). */
static void affine_start(const Engine *e, int bg, int line, int32_t *x, int32_t *y, int32_t *pa, int32_t *pc) {
    uint32_t o = e->io + 0x20 + (bg - 2) * 0x10;
    *pa = (int16_t)NDS_IO16(o);
    int32_t pb = (int16_t)NDS_IO16(o + 2);
    *pc = (int16_t)NDS_IO16(o + 4);
    int32_t pd = (int16_t)NDS_IO16(o + 6);
    int32_t rx = (int32_t)(NDS_IO32(o + 8) << 4) >> 4, ry = (int32_t)(NDS_IO32(o + 12) << 4) >> 4;
    *x = rx + pb * line;
    *y = ry + pd * line;
}

static void affine_bg(const Engine *e, int bg, int line, Line *out, int extended) {
    uint32_t dispcnt = NDS_IO32(e->io);
    uint16_t cnt = NDS_IO16(e->io + 0x08 + bg * 2);
    int32_t x, y, pa, pc;
    affine_start(e, bg, line, &x, &y, &pa, &pc);
    int wrap = (cnt >> 13) & 1;
    uint32_t chr = e->bg_base + ((cnt >> 2) & 15) * 0x4000u + (e->is_a ? ((dispcnt >> 24) & 7) * 0x10000u : 0);
    uint32_t scr = e->bg_base + ((cnt >> 8) & 31) * 0x800u + (e->is_a ? ((dispcnt >> 27) & 7) * 0x10000u : 0);

    if (extended && (cnt & 0x80)) {   /* bitmaps */
        static const int bw[4] = { 128, 256, 512, 512 }, bh[4] = { 128, 256, 256, 512 };
        int w = bw[cnt >> 14], h = bh[cnt >> 14];
        uint32_t base = e->bg_base + ((cnt >> 8) & 31) * 0x4000u;
        int direct = (cnt >> 2) & 1;
        for (int px = 0; px < 256; px++, x += pa, y += pc) {
            int tx = x >> 8, ty = y >> 8;
            if (wrap) { tx &= w - 1; ty &= h - 1; }
            else if (tx < 0 || ty < 0 || tx >= w || ty >= h) continue;
            if (direct) {
                uint16_t c = (uint16_t)vram_r16(base + (ty * w + tx) * 2);
                if (c & 0x8000) out->c[px] = c;
            } else {
                uint32_t idx = vram_r8(base + ty * w + tx);
                if (idx) out->c[px] = pal16(e->pal + idx * 2) | 0x8000;
            }
        }
        return;
    }
    int size = 128 << (cnt >> 14);
    int extpal = (dispcnt & (1u << 30)) != 0;
    uint8_t *xp = extended && extpal ? (e->is_a ? vram_abg_extpal[bg] : vram_bbg_extpal[bg]) : NULL;
    for (int px = 0; px < 256; px++, x += pa, y += pc) {
        int tx = x >> 8, ty = y >> 8;
        if (wrap) { tx &= size - 1; ty &= size - 1; }
        else if (tx < 0 || ty < 0 || tx >= size || ty >= size) continue;
        uint32_t idx;
        if (extended) {   /* 16-bit entries: tile, flips, palette */
            uint32_t ent = vram_r16(scr + ((ty >> 3) * (size >> 3) + (tx >> 3)) * 2);
            uint32_t fx = tx & 7, fy = ty & 7;
            if (ent & 0x400) fx = 7 - fx;
            if (ent & 0x800) fy = 7 - fy;
            idx = vram_r8(chr + (ent & 0x3FF) * 64 + fy * 8 + fx);
            if (!idx) continue;
            out->c[px] = (xp ? ext16(xp, (ent >> 12) * 256 + idx) : pal16(e->pal + idx * 2)) | 0x8000;
        } else {
            uint32_t tile = vram_r8(scr + (ty >> 3) * (size >> 3) + (tx >> 3));
            idx = vram_r8(chr + tile * 64 + (ty & 7) * 8 + (tx & 7));
            if (!idx) continue;
            out->c[px] = pal16(e->pal + idx * 2) | 0x8000;
        }
    }
}

static const uint8_t obj_w[3][4] = { { 8, 16, 32, 64 }, { 16, 32, 32, 64 }, { 8, 8, 16, 32 } };
static const uint8_t obj_h[3][4] = { { 8, 16, 32, 64 }, { 8, 8, 16, 32 }, { 16, 32, 32, 64 } };

static void sprites(const Engine *e, int line, Line *out) {
    uint32_t dispcnt = NDS_IO32(e->io);
    int map1d = (dispcnt >> 4) & 1;
    uint32_t bound = 32u << ((dispcnt >> 20) & 3);
    int extpal = (dispcnt >> 31) & 1;
    uint8_t *xp = e->is_a ? vram_aobj_extpal : vram_bobj_extpal;
    for (int i = 127; i >= 0; i--) {   /* lower index drawn last = wins */
        uint32_t a0 = oam16(e->oam + i * 8), a1 = oam16(e->oam + i * 8 + 2), a2 = oam16(e->oam + i * 8 + 4);
        int affine = (a0 >> 8) & 1;
        if (!affine && (a0 & 0x200)) continue;              /* disabled */
        int mode = (a0 >> 10) & 3;
        if (mode == 2) continue;                            /* OBJ window: not yet */
        int shape = a0 >> 14, sz = a1 >> 14;
        if (shape == 3) continue;
        int w = obj_w[shape][sz], h = obj_h[shape][sz];
        int bw = w, bh = h;
        if (affine && (a0 & 0x200)) { bw *= 2; bh *= 2; }   /* double size */
        int sy = a0 & 0xFF, sx = a1 & 0x1FF;
        if (sx >= 256) sx -= 512;
        int ly = (line - sy) & 0xFF;
        if (ly >= bh) continue;
        int prio = (a2 >> 10) & 3, pal = a2 >> 12;
        uint32_t tile = a2 & 0x3FF;
        int bpp8 = (a0 >> 13) & 1;
        int16_t pa = 256, pb = 0, pc = 0, pd = 256;
        if (affine) {
            uint32_t g = ((a1 >> 9) & 31) * 32 + e->oam;
            pa = (int16_t)oam16(g + 6); pb = (int16_t)oam16(g + 14);
            pc = (int16_t)oam16(g + 22); pd = (int16_t)oam16(g + 30);
        }
        for (int lx = 0; lx < bw; lx++) {
            int px = sx + lx;
            if (px < 0 || px >= 256) continue;
            int tx, ty;
            if (affine) {
                int cx = lx - bw / 2, cy = ly - bh / 2;
                tx = ((pa * cx + pb * cy) >> 8) + w / 2;
                ty = ((pc * cx + pd * cy) >> 8) + h / 2;
                if (tx < 0 || ty < 0 || tx >= w || ty >= h) continue;
            } else {
                tx = (a1 & 0x1000) ? w - 1 - lx : lx;
                ty = (a1 & 0x2000) ? h - 1 - ly : ly;
            }
            uint16_t col;
            if (mode == 3) {   /* bitmap sprite (1D layout) */
                uint32_t addr = e->obj_base + tile * ((dispcnt & 0x40) ? (128u << ((dispcnt >> 22) & 1)) : 16u)
                              + (ty * w + tx) * 2;
                col = (uint16_t)vram_r16(addr);
                if (!(col & 0x8000)) continue;
            } else {
                uint32_t addr, idx;
                int tile_x = tx >> 3, tile_y = ty >> 3;
                if (bpp8) {
                    addr = map1d ? e->obj_base + tile * bound + (tile_y * (w >> 3) + tile_x) * 64
                                 : e->obj_base + (tile + tile_y * 32 + tile_x * 2) * 32;
                    idx = vram_r8(addr + (ty & 7) * 8 + (tx & 7));
                    if (!idx) continue;
                    col = extpal ? ext16(xp, pal * 256 + idx) : pal16(e->pal + 0x200 + idx * 2);
                } else {
                    addr = map1d ? e->obj_base + tile * bound + (tile_y * (w >> 3) + tile_x) * 32
                                 : e->obj_base + (tile + tile_y * 32 + tile_x) * 32;
                    idx = (vram_r8(addr + (ty & 7) * 4 + (tx & 7) / 2) >> ((tx & 1) * 4)) & 15;
                    if (!idx) continue;
                    col = pal16(e->pal + 0x200 + (pal * 16 + idx) * 2);
                }
            }
            if ((out->c[px] & 0x8000) && out->prio[px] < prio) continue;
            out->c[px] = col | 0x8000;
            out->prio[px] = (uint8_t)prio;
            out->semi[px] = mode == 1;
        }
    }
}

static inline uint32_t rgb(uint16_t c) {
    uint32_t r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return ((r << 3 | r >> 2) << 16) | ((g << 3 | g >> 2) << 8) | (b << 3 | b >> 2);
}

static uint16_t blend(uint16_t a, uint16_t b, int ea, int eb) {
    int r = ((a & 31) * ea + (b & 31) * eb) >> 4;
    int g = (((a >> 5) & 31) * ea + ((b >> 5) & 31) * eb) >> 4;
    int bl = (((a >> 10) & 31) * ea + ((b >> 10) & 31) * eb) >> 4;
    if (r > 31) r = 31;
    if (g > 31) g = 31;
    if (bl > 31) bl = 31;
    return (uint16_t)(r | g << 5 | bl << 10);
}

static uint16_t bright(uint16_t c, int up, int f) {
    int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    if (up) { r += (31 - r) * f / 16; g += (31 - g) * f / 16; b += (31 - b) * f / 16; }
    else { r -= r * f / 16; g -= g * f / 16; b -= b * f / 16; }
    return (uint16_t)(r | g << 5 | b << 10);
}

static void render_engine(const Engine *e, uint32_t *dst) {
    uint32_t dispcnt = NDS_IO32(e->io);
    int dmode = (dispcnt >> 16) & 3;
    if (!e->is_a && dmode > 1) dmode = 1;
    uint16_t mb = NDS_IO16(e->io + 0x6C);
    int mb_mode = mb >> 14, mb_f = mb & 31;
    if (mb_f > 16) mb_f = 16;

    if (dmode == 0 || (dispcnt & 0x80)) {   /* display off / forced blank: white */
        for (int i = 0; i < 256 * 192; i++) dst[i] = 0xFFFFFF;
        return;
    }
    if (dmode == 2) {                        /* VRAM display: an LCDC bank as a bitmap */
        uint8_t *b = vram_lcdc_bank((dispcnt >> 18) & 3);
        for (int i = 0; i < 256 * 192; i++) dst[i] = rgb(((uint16_t *)b)[i]);
        return;
    }
    if (dmode == 3) { memset(dst, 0, 256 * 192 * 4); return; }   /* main memory display: not yet */

    int bgmode = dispcnt & 7;
    uint16_t bldcnt = NDS_IO16(e->io + 0x50), bldalpha = NDS_IO16(e->io + 0x52);
    int bld_mode = (bldcnt >> 6) & 3;
    int eva = bldalpha & 31, evb = (bldalpha >> 8) & 31, evy = NDS_IO16(e->io + 0x54) & 31;
    if (eva > 16) eva = 16;
    if (evb > 16) evb = 16;
    if (evy > 16) evy = 16;
    uint16_t backdrop = pal16(e->pal) & 0x7FFF;

    for (int line = 0; line < 192; line++) {
        static Line bgl[4], obj;
        static uint8_t a3d[256];
        int on[4] = { 0 };
        memset(a3d, 31, sizeof a3d);
        for (int bg = 0; bg < 4; bg++) {
            if (!(dispcnt & (0x100u << bg))) continue;
            memset(&bgl[bg], 0, sizeof bgl[bg].c);
            if (bg == 0 && e->is_a && (dispcnt & 8)) {   /* BG0 = 3D output, scrolled by BG0HOFS */
                int hofs = ((int32_t)(NDS_IO16(0x10) << 23)) >> 23;
                for (int px = 0; px < 256; px++) {
                    int sx = px + hofs;
                    if (sx < 0 || sx > 255) continue;
                    uint32_t c = gpu3d_out[line * 256 + sx];
                    if (c >> 16) { bgl[0].c[px] = (uint16_t)(c & 0x7FFF) | 0x8000; a3d[px] = (uint8_t)(c >> 16); }
                }
                on[0] = 1;
                continue;
            }
            int type = 0;   /* 0 text, 1 affine, 2 extended */
            if (bg == 2) type = (bgmode == 2 || bgmode == 4) ? 1 : bgmode == 5 ? 2 : (bgmode >= 1 && bgmode <= 3) ? 0 : 0;
            if (bg == 3) type = (bgmode == 1 || bgmode == 2) ? 1 : (bgmode >= 3 && bgmode <= 5) ? 2 : 0;
            if (bgmode == 6) { if (bg != 2) continue; type = 2; }
            if (type == 0) text_bg(e, bg, line, &bgl[bg]);
            else affine_bg(e, bg, line, &bgl[bg], type == 2);
            on[bg] = 1;
        }
        memset(&obj, 0, sizeof obj);
        if (dispcnt & 0x1000) sprites(e, line, &obj);

        uint32_t *row = dst + line * 256;
        for (int px = 0; px < 256; px++) {
            /* the two topmost layers at this pixel */
            uint16_t c1 = backdrop, c2 = backdrop;
            int l1 = LAYER_BD, l2 = LAYER_BD, semi = 0;
            for (int p = 0; p < 4 && l2 == LAYER_BD; p++) {
                if ((obj.c[px] & 0x8000) && obj.prio[px] == p) {
                    if (l1 == LAYER_BD) { c1 = obj.c[px] & 0x7FFF; l1 = LAYER_OBJ; semi = obj.semi[px]; }
                    else { c2 = obj.c[px] & 0x7FFF; l2 = LAYER_OBJ; }
                }
                for (int bg = 0; bg < 4 && l2 == LAYER_BD; bg++) {
                    if (!on[bg] || (NDS_IO16(e->io + 0x08 + bg * 2) & 3) != p || !(bgl[bg].c[px] & 0x8000)) continue;
                    if (l1 == LAYER_BD) { c1 = bgl[bg].c[px] & 0x7FFF; l1 = bg; }
                    else { c2 = bgl[bg].c[px] & 0x7FFF; l2 = bg; }
                }
            }
            uint16_t out = c1;
            int first = (bldcnt >> l1) & 1, second = (bldcnt >> (8 + l2)) & 1;
            int is3d = l1 == 0 && e->is_a && (dispcnt & 8);
            if (is3d) {
                /* a 3D pixel over a second target blends by its own alpha, whatever BLDCNT says */
                if (second && a3d[px] < 31) { int a = (a3d[px] + 1) / 2; out = blend(c1, c2, a, 16 - a); }
                else if (first && bld_mode == 2) out = bright(c1, 1, evy);
                else if (first && bld_mode == 3) out = bright(c1, 0, evy);
            }
            else if (semi && second) out = blend(c1, c2, eva, evb);
            else if (first && bld_mode == 1 && second) out = blend(c1, c2, eva, evb);
            else if (first && bld_mode == 2) out = bright(c1, 1, evy);
            else if (first && bld_mode == 3) out = bright(c1, 0, evy);
            if (mb_mode == 1) out = bright(out, 1, mb_f);
            else if (mb_mode == 2) out = bright(out, 0, mb_f);
            row[px] = rgb(out);
        }
    }
}

void gpu2d_render(void) {
    static uint32_t a[256 * 192], b[256 * 192];
    render_engine(&eng[0], a);
    render_engine(&eng[1], b);
    int a_top = (NDS_IO16(0x304) >> 15) & 1;   /* POWCNT1 bit 15: engine A on the top screen */
    memcpy(gpu_top, a_top ? a : b, sizeof a);
    memcpy(gpu_bottom, a_top ? b : a, sizeof a);
}
