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
 * The result goes to gpu_top / gpu_bottom as BGR555 with bit 15 set (the PSP's 5551
 * texture format), picked by POWCNT1 bit 15.
 */
#include "hle.h"
#include "vram.h"
#include "gpu.h"
#include "gx.h"
#include "../../runtime/nds_io.h"
#include <string.h>
#include <stdlib.h>

uint16_t gpu_screens[2][256 * 192] __attribute__((aligned(64)));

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

/* palette RAM and OAM, looked up once per frame */
static const uint8_t *pal_ram, *oam_ram;
extern uint16_t *gpu2d_over;
extern uint16_t gpu2d_over_mb;
extern int gpu2d_over_screen, gpu2d_a_screen;
static inline uint16_t pal16(uint32_t off) { return *(const uint16_t *)(pal_ram + (off & 0x7FE)); }
static inline uint16_t oam16(uint32_t off) { return *(const uint16_t *)(oam_ram + (off & 0x7FE)); }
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
    const uint16_t *pal = (const uint16_t *)(pal_ram + e->pal);
    /* one map entry and one tile row per 8 pixels */
    for (int px = -(int)(hofs & 7); px < 256; px += 8) {
        uint32_t x = (px + hofs) & (w - 1);
        uint32_t block = (x >> 8) + (y >> 8) * (w >> 8);
        uint32_t ent = vram_r16(scr + block * 0x800u + (((y & 255) >> 3) * 32 + ((x & 255) >> 3)) * 2);
        uint32_t ty = (ent & 0x800) ? 7 - (y & 7) : (y & 7);
        uint32_t tile = ent & 0x3FF, palno = ent >> 12;
        int flip = (ent & 0x400) != 0;
        const uint8_t *row = vram_ptr(bpp8 ? chr + tile * 64 + ty * 8 : chr + tile * 32 + ty * 4);
        if (!row) continue;
        for (int k = 0; k < 8; k++) {
            int dx = px + k;
            if ((unsigned)dx >= 256) continue;
            uint32_t tx = flip ? 7 - k : k, idx;
            if (bpp8) idx = row[tx];
            else idx = (row[tx >> 1] >> ((tx & 1) * 4)) & 15;
            if (!idx) continue;
            uint16_t col = bpp8 ? (extpal ? ext16(xp, palno * 256 + idx) : pal[idx]) : pal[palno * 16 + idx];
            out->c[dx] = col | 0x8000;
        }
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

/* Sprites decoded once per frame; each line only walks the ones it crosses. */
typedef struct {
    int16_t sx, sy;
    uint8_t w, h, bw, bh, prio, pal, mode, bpp8, affine, hflip, vflip;
    uint16_t tile;
    int16_t pa, pb, pc, pd;
} ObjInfo;
static ObjInfo objs[128];
static int nobjs, objs_semi;

static void sprites_prepare(const Engine *e) {
    nobjs = 0; objs_semi = 0;
    for (int i = 127; i >= 0; i--) {   /* lower index drawn last = wins */
        uint32_t a0 = oam16(e->oam + i * 8), a1 = oam16(e->oam + i * 8 + 2), a2 = oam16(e->oam + i * 8 + 4);
        int affine = (a0 >> 8) & 1;
        if (!affine && (a0 & 0x200)) continue;              /* disabled */
        int mode = (a0 >> 10) & 3;
        if (mode == 2) continue;                            /* OBJ window: not yet */
        int shape = a0 >> 14, sz = a1 >> 14;
        if (shape == 3) continue;
        ObjInfo *o = &objs[nobjs++];
        o->w = obj_w[shape][sz]; o->h = obj_h[shape][sz];
        o->bw = o->w; o->bh = o->h;
        if (affine && (a0 & 0x200)) { o->bw *= 2; o->bh *= 2; }   /* double size */
        o->sy = a0 & 0xFF; o->sx = a1 & 0x1FF;
        if (o->sx >= 256) o->sx -= 512;
        o->prio = (a2 >> 10) & 3; o->pal = a2 >> 12; o->tile = a2 & 0x3FF;
        o->mode = mode; o->bpp8 = (a0 >> 13) & 1; o->affine = affine;
        o->hflip = (a1 >> 12) & 1; o->vflip = (a1 >> 13) & 1;
        o->pa = 256; o->pb = 0; o->pc = 0; o->pd = 256;
        if (affine) {
            uint32_t g = ((a1 >> 9) & 31) * 32 + e->oam;
            o->pa = (int16_t)oam16(g + 6); o->pb = (int16_t)oam16(g + 14);
            o->pc = (int16_t)oam16(g + 22); o->pd = (int16_t)oam16(g + 30);
        }
        if (mode == 1) objs_semi = 1;
    }
}

static void sprites(const Engine *e, int line, Line *out) {
    uint32_t dispcnt = NDS_IO32(e->io);
    int map1d = (dispcnt >> 4) & 1;
    uint32_t bound = 32u << ((dispcnt >> 20) & 3);
    int extpal = (dispcnt >> 31) & 1;
    uint8_t *xp = e->is_a ? vram_aobj_extpal : vram_bobj_extpal;
    for (int k = 0; k < nobjs; k++) {
        const ObjInfo *o = &objs[k];
        int ly = (line - o->sy) & 0xFF;
        if (ly >= o->bh) continue;
        int w = o->w, h = o->h, bw = o->bw, bh = o->bh, sx = o->sx, prio = o->prio, pal = o->pal;
        int mode = o->mode, bpp8 = o->bpp8, affine = o->affine;
        uint32_t tile = o->tile;
        int pa = o->pa, pb = o->pb, pc = o->pc, pd = o->pd;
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
                tx = o->hflip ? w - 1 - lx : lx;
                ty = o->vflip ? h - 1 - ly : ly;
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

static void render_engine(const Engine *e, uint16_t *dst) {
    uint32_t dispcnt = NDS_IO32(e->io);
#ifndef __psp__
    {   /* debug: NDSRC_LAYERS=hex masks DISPCNT bits 8-12 of engine B (high byte) / A (low byte) */
        const char *m = getenv("NDSRC_LAYERS");
        if (m) dispcnt &= ~0x1F00u | ((strtoul(m, NULL, 16) >> (e->is_a ? 0 : 8)) & 0x1F) << 8;
    }
#endif
    int dmode = (dispcnt >> 16) & 3;
    if (!e->is_a && dmode > 1) dmode = 1;
    uint16_t mb = NDS_IO16(e->io + 0x6C);
    int mb_mode = mb >> 14, mb_f = mb & 31;
    if (mb_f > 16) mb_f = 16;

    if (dmode == 0 || (dispcnt & 0x80)) {   /* display off / forced blank: white */
        for (int i = 0; i < 256 * 192; i++) dst[i] = 0xFFFF;
        return;
    }
    if (dmode == 2) {                        /* VRAM display: an LCDC bank as a bitmap */
        uint8_t *b = vram_lcdc_bank((dispcnt >> 18) & 3);
        for (int i = 0; i < 256 * 192; i++) dst[i] = ((uint16_t *)b)[i] | 0x8000;
        return;
    }
    if (dmode == 3) { for (int i = 0; i < 256 * 192; i++) dst[i] = 0x8000; return; }   /* main memory display: not yet */

    int bgmode = dispcnt & 7;
    uint16_t bldcnt = NDS_IO16(e->io + 0x50), bldalpha = NDS_IO16(e->io + 0x52);
    int bld_mode = (bldcnt >> 6) & 3;
    int eva = bldalpha & 31, evb = (bldalpha >> 8) & 31, evy = NDS_IO16(e->io + 0x54) & 31;
    if (eva > 16) eva = 16;
    if (evb > 16) evb = 16;
    if (evy > 16) evy = 16;
    uint16_t backdrop = pal16(e->pal) & 0x7FFF;
    if (dispcnt & 0x1000) sprites_prepare(e); else nobjs = objs_semi = 0;
    int has3d = e->is_a && (dispcnt & 8);
    /* only the top layer matters unless something blends */
    int need_two = bld_mode == 1 || objs_semi || has3d;
    /* split: the layers in front of the 3D layer go to gpu2d_over, the 3D layer itself is
     * left out, and master brightness is left to whoever draws the 3D (the PSP's GE) */
    int split = has3d && gpu2d_over != NULL;
    uint16_t *over = split ? gpu2d_over : NULL;
    if (split) { gpu2d_over_mb = mb; mb_mode = 0; gpu2d_over_screen = e->is_a ? gpu2d_a_screen : !gpu2d_a_screen; }

    for (int line = 0; line < 192; line++) {
        static Line bgl[4], obj;
        static uint8_t a3d[256];
        int on[4] = { 0 };
        memset(a3d, 31, sizeof a3d);
        for (int bg = 0; bg < 4; bg++) {
            if (!(dispcnt & (0x100u << bg))) continue;
            memset(&bgl[bg], 0, sizeof bgl[bg].c);
            if (bg == 0 && has3d && split) { on[0] = 1; continue; }   /* drawn by the GE between the halves */
            if (bg == 0 && e->is_a && (dispcnt & 8)) {   /* BG0 = 3D output, scrolled by BG0HOFS */
                if (!gpu3d_out) { on[0] = 1; continue; }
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

        /* layers front to back: OBJ of priority p, then the BGs of priority p */
        uint8_t order[8];
        int no = 0;
        for (int p = 0; p < 4; p++) {
            if (nobjs) order[no++] = (uint8_t)(LAYER_OBJ + p * 8);
            for (int bg = 0; bg < 4; bg++)
                if (on[bg] && (NDS_IO16(e->io + 0x08 + bg * 2) & 3) == p) order[no++] = (uint8_t)bg;
        }
        int k0 = 0;   /* split: entries before BG0 are in front of the 3D */
        if (split) { while (k0 < no && order[k0] != 0) k0++; if (k0 < no) k0++; else k0 = 0; }
        uint16_t *row = dst + line * 256;
        for (int px = 0; px < 256; px++) {
            uint16_t c1 = backdrop, c2 = backdrop;
            int l1 = LAYER_BD, l2 = LAYER_BD, semi = 0;
            if (split) {
                uint16_t oc = 0;
                for (int k = 0; k < k0 - 1; k++) {
                    int L = order[k];
                    uint16_t c = (L & 7) == LAYER_OBJ ? ((obj.prio[px] == (L >> 3)) ? obj.c[px] : 0) : bgl[L].c[px];
                    if (c & 0x8000) { oc = c; break; }
                }
                over[line * 256 + px] = oc;
            }
            for (int k = k0; k < no; k++) {
                int L = order[k], lay;
                uint16_t c;
                if ((L & 7) == LAYER_OBJ) {
                    c = obj.c[px];
                    if (!(c & 0x8000) || obj.prio[px] != (L >> 3)) continue;
                    lay = LAYER_OBJ;
                } else {
                    c = bgl[L].c[px];
                    if (!(c & 0x8000)) continue;
                    lay = L;
                }
                if (l1 == LAYER_BD) {
                    c1 = c & 0x7FFF; l1 = lay;
                    if (lay == LAYER_OBJ) semi = obj.semi[px];
                    if (!need_two) break;
                } else { c2 = c & 0x7FFF; l2 = lay; break; }
            }
            uint16_t out = c1;
            int first = (bldcnt >> l1) & 1, second = (bldcnt >> (8 + l2)) & 1;
            int is3d = l1 == 0 && has3d;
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
            row[px] = out | 0x8000;
        }
    }
}

uint16_t *gpu2d_over;
uint16_t gpu2d_over_mb;
int gpu2d_over_screen, gpu2d_a_screen;

/* Everything an engine's picture depends on, hashed: when nothing changed since the
 * last render of that engine into the same buffer, the old picture is still right. */
static uint32_t hash_words(uint32_t h, const uint32_t *p, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}
static uint32_t hash_space(uint32_t h, uint32_t base, uint32_t size) {
    const uint8_t *last = NULL;
    for (uint32_t a = base; a < base + size; a += VRAM_PAGE_SIZE) {
        const uint8_t *pg = vram_ptr(a);
        if (!pg || pg == last) continue;   /* skip unmapped pages and the mirror of the previous one */
        h = hash_words(h, (const uint32_t *)pg, VRAM_PAGE_SIZE / 4);
        last = pg;
    }
    return h;
}
static uint32_t engine_hash(const Engine *e) {
    uint32_t h = 2166136261u;
    h = hash_words(h, (const uint32_t *)(nds_io + e->io), 0x70 / 4);
    h = hash_words(h, (const uint32_t *)(pal_ram + e->pal), 0x400 / 4);
    h = hash_words(h, (const uint32_t *)(oam_ram + e->oam), 0x400 / 4);
    h = hash_space(h, e->bg_base, e->is_a ? 0x80000 : 0x20000);
    h = hash_space(h, e->obj_base, e->is_a ? 0x40000 : 0x20000);
    uint8_t *const *xp = e->is_a ? vram_abg_extpal : vram_bbg_extpal;
    for (int i = 0; i < 4; i++) if (xp[i]) h = hash_words(h, (const uint32_t *)xp[i], 0x2000 / 4);
    uint8_t *xo = e->is_a ? vram_aobj_extpal : vram_bobj_extpal;
    if (xo) h = hash_words(h, (const uint32_t *)xo, 0x2000 / 4);
    if (e->is_a) h ^= (uint32_t)(NDS_IO32(0x304) & 0x8000) ^ (gpu2d_over ? 0x9E3779B9u : 0);
    return h;
}

static void render_cached(int idx, uint16_t *dst) {
    static uint32_t last_hash[2];
    static uint16_t *last_dst[2];
    static int valid[2];
    const Engine *e = &eng[idx];
    int has3d = e->is_a && (NDS_IO32(e->io) & 8);
    uint32_t h = engine_hash(e);
    /* with the 3D on the CPU (no split) the picture changes with every 3D frame */
    if (valid[idx] && h == last_hash[idx] && last_dst[idx] == dst && !(has3d && !gpu2d_over)) {
        if (has3d && gpu2d_over) gpu2d_over_screen = e->is_a ? gpu2d_a_screen : !gpu2d_a_screen;
        return;
    }
    render_engine(e, dst);
    last_hash[idx] = h; last_dst[idx] = dst; valid[idx] = 1;
}

void gpu2d_render(void) { gpu2d_render_mask(3); }

void gpu2d_render_mask(int mask) {
    gpu2d_over_screen = -1;
    gpu2d_a_screen = !((NDS_IO16(0x304) >> 15) & 1);   /* 0 = engine A on top */
    pal_ram = nds_mem_ptr(0x05000000u, 0x800);
    oam_ram = nds_mem_ptr(0x07000000u, 0x800);
    if (!pal_ram || !oam_ram) return;
    int a_top = (NDS_IO16(0x304) >> 15) & 1;   /* POWCNT1 bit 15: engine A on the top screen */
    if (mask & 1) render_cached(0, a_top ? gpu_top : gpu_bottom);
    if (mask & 2) render_cached(1, a_top ? gpu_bottom : gpu_top);
}
