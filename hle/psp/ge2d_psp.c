/*
 * DS 2D engines on the PSP GE.
 *
 * Each DS screen is drawn 1:1 into an off-screen 256x192 area of VRAM, then scaled to
 * the PSP screen. Layers are drawn back to front in the DS priority order (for each
 * priority 3..0: BG3..BG0, then the sprites of that priority, OBJ 127..0), so the
 * frontmost one wins as on the DS.
 *
 * Text BGs: the tiles of the layer's character block are copied into an atlas texture
 * (T4 or T8, 32 tiles per row; the DS tile rows have the GE's nibble order already),
 * and every visible map entry becomes a sprite. Sprites are grouped by palette so that
 * one draw call covers all tiles of a palette (CLUT start = palette number).
 * Sprites (OBJ): their tiles are copied into a small texture in the display list memory;
 * flips swap texture coordinates, affine sprites become two triangles.
 * The 3D layer (BG0) is drawn by ge3d_draw at its place in the order.
 *
 * Engines using affine/extended BGs, windows or display modes other than "graphics"
 * are not handled here: ge2d_can_draw() says so and the CPU renderer is used instead.
 * Blending: alpha blending (BLDCNT mode 1) and semi-transparent sprites blend against
 * whatever is below; brightness modes apply to the whole screen when every visible
 * layer is a first target; master brightness covers the screen.
 */
#include <pspgu.h>
#include <pspge.h>
#include <pspkernel.h>
#include <malloc.h>
#include <string.h>
#include "nds_rt.h"
#include "vram.h"
#include "gx.h"
#include "../../runtime/nds_io.h"
#include "../plat.h"
#include "ge3d_psp.h"
#include "ge2d_psp.h"

typedef struct { uint32_t io, bg_base, obj_base, pal, oam; int is_a; } Eng;
static const Eng engs[2] = {
    { 0x0000, 0x06000000u, 0x06400000u, 0x000, 0x000, 1 },
    { 0x1000, 0x06200000u, 0x06600000u, 0x400, 0x400, 0 },
};

typedef struct { short u, v, x, y, z; } V16;          /* 16-bit texture + position */
typedef struct { float u, v, x, y, z; } VF;

static const uint8_t *pal_ram, *oam_ram;

static int text_layer(uint32_t dispcnt, int bg) {
    int mode = dispcnt & 7;
    if (bg < 2) return 1;
    if (bg == 2) return mode == 0 || mode == 1 || mode == 3;
    return mode == 0;
}

static int affine_identity(int e, int bg);

int ge2d_can_draw(int e) {
    uint32_t dispcnt = NDS_IO32(engs[e].io);
    int dmode = (dispcnt >> 16) & 3;
    if (!engs[e].is_a && dmode > 1) dmode = 1;
    if (dmode != 1 || (dispcnt & 0x80)) return 0;          /* off, forced blank, VRAM display */
    if (dispcnt & 0xE000) return 0;                          /* windows */
    for (int bg = 0; bg < 4; bg++) {
        if (!(dispcnt & (0x100u << bg))) continue;
        if (bg == 0 && engs[e].is_a && (dispcnt & 8)) continue;   /* 3D */
        if (text_layer(dispcnt, bg)) continue;
        int mode = dispcnt & 7;
        if (mode == 6) return 0;
        int ext = (bg == 2 && mode == 5) || (bg == 3 && mode >= 3);
        uint16_t cnt = NDS_IO16(engs[e].io + 0x08 + bg * 2);
        if (ext && (cnt & 0x80)) return 0;                  /* bitmap */
        if (!affine_identity(e, bg)) return 0;
    }
    return 1;
}

/* ---- display-list scratch memory, 16-byte aligned ---- */
static void *list_mem(uint32_t bytes) {
    uint8_t *p = sceGuGetMemory(bytes + 16);
    return (void *)(((uintptr_t)p + 15) & ~(uintptr_t)15);
}

/* CLUT from DS palette entries: BGR555 with bit 15 = opaque; entry 0 of every group of
 * `group` entries transparent (16 for 4-bit graphics, 256 for 8-bit). */
static uint16_t *make_clut(const uint16_t *src, int n, int group) {
    uint16_t *c = list_mem(n * 2);
    for (int i = 0; i < n; i++) c[i] = (i % group) ? (src[i] | 0x8000) : 0;
    sceKernelDcacheWritebackRange(c, n * 2);
    return c;
}

/* ---- BG tile atlases (persistent, one per engine and BG) ---- */
static uint8_t *atlas[2][4];
static uint32_t atlas_size[2][4];

void ge2d_free_caches(void) {
    for (int e = 0; e < 2; e++) for (int b = 0; b < 4; b++) { free(atlas[e][b]); atlas[e][b] = NULL; atlas_size[e][b] = 0; }
}

static uint8_t *build_atlas(int e, int bg, uint32_t chr, int bpp8) {
    uint32_t row_bytes = bpp8 ? 256 : 128;        /* 32 tiles * 8 texels */
    uint32_t size = row_bytes * 256;               /* 32 rows of tiles = 1024 tiles */
    if (atlas_size[e][bg] != size) {
        free(atlas[e][bg]);
        atlas[e][bg] = memalign(16, size);
        atlas_size[e][bg] = atlas[e][bg] ? size : 0;
    }
    uint8_t *a = atlas[e][bg];
    if (!a) return NULL;
    uint32_t tb = bpp8 ? 64 : 32, rb = bpp8 ? 8 : 4;
    for (int t = 0; t < 1024; t++) {
        const uint8_t *src = vram_ptr(chr + t * tb);
        uint8_t *dst = a + (t >> 5) * 8 * row_bytes + (t & 31) * rb;
        if (!src) { for (int y = 0; y < 8; y++) memset(dst + y * row_bytes, 0, rb); continue; }
        for (int y = 0; y < 8; y++) memcpy(dst + y * row_bytes, src + y * rb, rb);
    }
    sceKernelDcacheWritebackRange(a, size);
    return a;
}

/* ---- blending state per layer ---- */
static int bld_mode, eva, evb;
static uint16_t bldcnt;

static void set_blend(int layer_bit, int force_semi) {
    int first = (bldcnt >> layer_bit) & 1;
    if ((bld_mode == 1 && first && (bldcnt & 0x3F00)) || force_semi) {
        uint32_t fa = eva * 255 / 16, fb = evb * 255 / 16;
        sceGuEnable(GU_BLEND);
        sceGuBlendFunc(GU_ADD, GU_FIX, GU_FIX, fa | fa << 8 | fa << 16, fb | fb << 8 | fb << 16);
    } else sceGuDisable(GU_BLEND);
}

/* Draws n visible map entries (tile | hflip | vflip | palette, text BG format) with the
 * tiles of the character block at chr. */
static uint16_t ents[34 * 26];
static short pos[34 * 26][2];

static void draw_entries(int e, int bg, uint32_t chr, int bpp8, int extpal, uint8_t *xp, int n) {
    const Eng *g = &engs[e];
    uint8_t *a = build_atlas(e, bg, chr, bpp8);
    if (!a) return;
    int nb[16] = { 0 };
    for (int i = 0; i < n; i++) nb[(bpp8 && !extpal) ? 0 : ents[i] >> 12]++;
    V16 *bucket[16];
    int fillc[16] = { 0 };
    for (int p = 0; p < 16; p++) bucket[p] = nb[p] ? list_mem(nb[p] * 2 * sizeof(V16)) : NULL;
    for (int i = 0; i < n; i++) {
        uint32_t ent = ents[i], tile = ent & 0x3FF, pal = (bpp8 && !extpal) ? 0 : ent >> 12;
        short u = (short)((tile & 31) * 8), v = (short)((tile >> 5) * 8);
        short u0 = u, u1 = u + 8, v0 = v, v1 = v + 8;
        if (ent & 0x400) { u0 = u + 8; u1 = u; }
        if (ent & 0x800) { v0 = v + 8; v1 = v; }
        V16 *q = &bucket[pal][fillc[pal]];
        q[0] = (V16){ u0, v0, pos[i][0], pos[i][1], 0 };
        q[1] = (V16){ u1, v1, (short)(pos[i][0] + 8), (short)(pos[i][1] + 8), 0 };
        fillc[pal] += 2;
    }
    sceGuTexMode(bpp8 ? GU_PSM_T8 : GU_PSM_T4, 0, 0, 0);
    sceGuTexImage(0, 256, 256, 256, a);
    sceGuTexFlush();
    if (!extpal) {
        uint16_t *clut = make_clut((const uint16_t *)(pal_ram + g->pal), 256, bpp8 ? 256 : 16);
        sceGuClutMode(GU_PSM_5551, 0, 0xFF, 0);
        sceGuClutLoad(256 / 8, clut);
    }
    for (int p = 0; p < 16; p++) {
        if (!nb[p]) continue;
        if (extpal) {
            uint16_t *c = make_clut((const uint16_t *)(xp + p * 512), 256, 256);
            sceGuClutMode(GU_PSM_5551, 0, 0xFF, 0);
            sceGuClutLoad(256 / 8, c);
        } else if (!bpp8) sceGuClutMode(GU_PSM_5551, 0, 0x0F, p);   /* index | palette * 16 */
        sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_VERTEX_16BIT | GU_TRANSFORM_2D, nb[p] * 2, 0, bucket[p]);
    }
}

static void draw_text_bg(int e, int bg, int y0) {
    const Eng *g = &engs[e];
    uint32_t dispcnt = NDS_IO32(g->io);
    uint16_t cnt = NDS_IO16(g->io + 0x08 + bg * 2);
    uint32_t hofs = NDS_IO16(g->io + 0x10 + bg * 4) & 0x1FF, vofs = NDS_IO16(g->io + 0x12 + bg * 4) & 0x1FF;
    uint32_t chr = g->bg_base + ((cnt >> 2) & 15) * 0x4000u + (g->is_a ? ((dispcnt >> 24) & 7) * 0x10000u : 0);
    uint32_t scr = g->bg_base + ((cnt >> 8) & 31) * 0x800u + (g->is_a ? ((dispcnt >> 27) & 7) * 0x10000u : 0);
    int w = (cnt & 0x4000) ? 512 : 256, h = (cnt & 0x8000) ? 512 : 256;
    int bpp8 = (cnt >> 7) & 1;
    int extpal = bpp8 && (dispcnt & (1u << 30));
    int slot = bg < 2 && (cnt & 0x2000) ? bg + 2 : bg;
    uint8_t *xp = extpal ? (g->is_a ? vram_abg_extpal[slot] : vram_bbg_extpal[slot]) : NULL;
    if (extpal && !xp) return;
    int n = 0;
    for (int ty = -(int)(vofs & 7); ty < 192; ty += 8) {
        uint32_t y = (ty + vofs) & (h - 1);
        for (int tx = -(int)(hofs & 7); tx < 256; tx += 8) {
            uint32_t x = (tx + hofs) & (w - 1);
            uint32_t block = (x >> 8) + (y >> 8) * (w >> 8);
            ents[n] = (uint16_t)vram_r16(scr + block * 0x800u + (((y & 255) >> 3) * 32 + ((x & 255) >> 3)) * 2);
            pos[n][0] = (short)tx; pos[n][1] = (short)(ty + y0);
            n++;
        }
    }
    draw_entries(e, bg, chr, bpp8, extpal, xp, n);
}

/* Affine / extended-affine tile BG whose matrix is the identity: a scrolled tile map
 * (8bpp tiles; extended maps have 16-bit entries with flips and palettes). */
static int affine_identity(int e, int bg) {
    uint32_t o = engs[e].io + 0x20 + (bg - 2) * 0x10;
    return NDS_IO16(o) == 0x100 && NDS_IO16(o + 2) == 0 && NDS_IO16(o + 4) == 0 && NDS_IO16(o + 6) == 0x100;
}

static void draw_affine_bg(int e, int bg, int y0, int extended) {
    const Eng *g = &engs[e];
    uint32_t dispcnt = NDS_IO32(g->io);
    uint16_t cnt = NDS_IO16(g->io + 0x08 + bg * 2);
    uint32_t o = g->io + 0x20 + (bg - 2) * 0x10;
    int32_t rx = (int32_t)(NDS_IO32(o + 8) << 4) >> 12, ry = (int32_t)(NDS_IO32(o + 12) << 4) >> 12;
    uint32_t chr = g->bg_base + ((cnt >> 2) & 15) * 0x4000u + (g->is_a ? ((dispcnt >> 24) & 7) * 0x10000u : 0);
    uint32_t scr = g->bg_base + ((cnt >> 8) & 31) * 0x800u + (g->is_a ? ((dispcnt >> 27) & 7) * 0x10000u : 0);
    int size = 128 << (cnt >> 14), wrap = (cnt >> 13) & 1;
    int extpal = extended && (dispcnt & (1u << 30));
    uint8_t *xp = extpal ? (g->is_a ? vram_abg_extpal[bg] : vram_bbg_extpal[bg]) : NULL;
    if (extpal && !xp) return;
    int n = 0;
    for (int ty = -(ry & 7); ty < 192; ty += 8) {
        int y = ty + ry;
        if (wrap) y &= size - 1; else if (y < 0 || y >= size) continue;
        for (int tx = -(rx & 7); tx < 256; tx += 8) {
            int x = tx + rx;
            if (wrap) x &= size - 1; else if (x < 0 || x >= size) continue;
            uint32_t idx = (uint32_t)((y >> 3) * (size >> 3) + (x >> 3));
            ents[n] = extended ? (uint16_t)vram_r16(scr + idx * 2) : (uint16_t)vram_r8(scr + idx);
            pos[n][0] = (short)tx; pos[n][1] = (short)(ty + y0);
            n++;
        }
    }
    draw_entries(e, bg, chr, 1, extpal, xp, n);
}

static const uint8_t obj_w[3][4] = { { 8, 16, 32, 64 }, { 16, 32, 32, 64 }, { 8, 8, 16, 32 } };
static const uint8_t obj_h[3][4] = { { 8, 16, 32, 64 }, { 8, 8, 16, 32 }, { 16, 32, 32, 64 } };

static uint16_t *obj_clut4, *obj_clut8;

static void draw_sprites(int e, int prio, int y0) {
    const Eng *g = &engs[e];
    uint32_t dispcnt = NDS_IO32(g->io);
    int map1d = (dispcnt >> 4) & 1;
    uint32_t bound = 32u << ((dispcnt >> 20) & 3);
    int extpal = (dispcnt >> 31) & 1;
    uint8_t *xp = g->is_a ? vram_aobj_extpal : vram_bobj_extpal;
    int cur_fmt = -1, cur_pal = -1, cur_semi = -1;
    for (int i = 127; i >= 0; i--) {
        const uint16_t *o = (const uint16_t *)(oam_ram + g->oam + i * 8);
        uint32_t a0 = o[0], a1 = o[1], a2 = o[2];
        if (((a2 >> 10) & 3) != (uint32_t)prio) continue;
        int affine = (a0 >> 8) & 1;
        if (!affine && (a0 & 0x200)) continue;
        int mode = (a0 >> 10) & 3;
        if (mode == 2) continue;
        int shape = a0 >> 14, sz = a1 >> 14;
        if (shape == 3) continue;
        int w = obj_w[shape][sz], h = obj_h[shape][sz];
        int bw = w, bh = h;
        if (affine && (a0 & 0x200)) { bw *= 2; bh *= 2; }
        int sy = a0 & 0xFF, sx = a1 & 0x1FF;
        if (sx >= 256) sx -= 512;
        if (sy + bh > 256) sy -= 256;
        if (sx + bw <= 0 || sx >= 256 || sy + bh <= 0 || sy >= 192) continue;
        int bpp8 = (a0 >> 13) & 1, pal = a2 >> 12;
        uint32_t tile = a2 & 0x3FF;

        /* texture: the sprite's tiles in display list memory */
        int fmt;
        void *tex;
        int tbw;
        if (mode == 3) {   /* bitmap sprite (1D layout), direct colour */
            fmt = GU_PSM_5551; tbw = w < 8 ? 8 : w;
            uint16_t *t = list_mem(tbw * h * 2);
            uint32_t base = g->obj_base + tile * ((dispcnt & 0x40) ? (128u << ((dispcnt >> 22) & 1)) : 16u);
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) t[y * tbw + x] = (uint16_t)vram_r16(base + (y * w + x) * 2);
            tex = t;
        } else {
            fmt = bpp8 ? GU_PSM_T8 : GU_PSM_T4;
            tbw = bpp8 ? (w < 16 ? 16 : w) : (w < 32 ? 32 : w);
            uint32_t rowb = bpp8 ? (uint32_t)tbw : (uint32_t)tbw / 2;
            uint8_t *t = list_mem(rowb * h);
            int tb = bpp8 ? 64 : 32, rb = bpp8 ? 8 : 4;
            for (int ty = 0; ty < h / 8; ty++)
                for (int tx = 0; tx < w / 8; tx++) {
                    uint32_t addr = map1d ? g->obj_base + tile * bound + (ty * (w >> 3) + tx) * tb
                                          : g->obj_base + (tile + ty * 32 + tx * (bpp8 ? 2 : 1)) * 32;
                    const uint8_t *src = vram_ptr(addr);
                    for (int y = 0; y < 8; y++) {
                        uint8_t *d = t + (ty * 8 + y) * rowb + tx * rb;
                        if (src) memcpy(d, src + y * rb, rb); else memset(d, 0, rb);
                    }
                }
            tex = t;
        }
        sceKernelDcacheWritebackRange(tex, 64 * 64 * 2);

        if (fmt != cur_fmt || (fmt == GU_PSM_T4 && pal != cur_pal) || (fmt == GU_PSM_T8 && extpal)) {
            if (fmt == GU_PSM_T4) { sceGuClutMode(GU_PSM_5551, 0, 0x0F, pal); sceGuClutLoad(256 / 8, obj_clut4); }
            else if (fmt == GU_PSM_T8) {
                if (extpal && xp) {
                    uint16_t *c = make_clut((const uint16_t *)(xp + pal * 512), 256, 256);
                    sceGuClutMode(GU_PSM_5551, 0, 0xFF, 0); sceGuClutLoad(256 / 8, c);
                } else { sceGuClutMode(GU_PSM_5551, 0, 0xFF, 0); sceGuClutLoad(256 / 8, obj_clut8); }
            }
            cur_fmt = fmt; cur_pal = pal;
        }
        int pw = 8; while (pw < tbw) pw <<= 1;
        int ph = 8; while (ph < h) ph <<= 1;
        sceGuTexMode(fmt, 0, 0, 0);
        sceGuTexImage(0, pw, ph, tbw, tex);
        sceGuTexFlush();
        int semi = mode == 1;
        if (semi != cur_semi) { set_blend(4, semi); cur_semi = semi; }

        if (!affine) {
            V16 *v = sceGuGetMemory(2 * sizeof(V16));
            short u0 = 0, u1 = (short)w, v0 = 0, v1 = (short)h;
            if (a1 & 0x1000) { u0 = (short)w; u1 = 0; }
            if (a1 & 0x2000) { v0 = (short)h; v1 = 0; }
            v[0] = (V16){ u0, v0, (short)sx, (short)(sy + y0), 0 };
            v[1] = (V16){ u1, v1, (short)(sx + w), (short)(sy + h + y0), 0 };
            sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_VERTEX_16BIT | GU_TRANSFORM_2D, 2, 0, v);
        } else {
            /* screen -> texture: t = M * (p - centre) + (w/2, h/2); invert M for the corners */
            uint32_t gidx = ((a1 >> 9) & 31) * 32 + g->oam;
            const uint16_t *m = (const uint16_t *)(oam_ram);
            float pa = (int16_t)m[(gidx + 6) / 2] / 256.0f, pb = (int16_t)m[(gidx + 14) / 2] / 256.0f;
            float pc = (int16_t)m[(gidx + 22) / 2] / 256.0f, pd = (int16_t)m[(gidx + 30) / 2] / 256.0f;
            float det = pa * pd - pb * pc;
            if (det > -1e-6f && det < 1e-6f) continue;
            float ia = pd / det, ib = -pb / det, ic = -pc / det, id = pa / det;
            float cxs = sx + bw * 0.5f, cys = sy + bh * 0.5f + y0;
            static const float cu[4] = { 0, 1, 0, 1 }, cv[4] = { 0, 0, 1, 1 };
            VF *v = sceGuGetMemory(4 * sizeof(VF));
            for (int k = 0; k < 4; k++) {
                float tu = cu[k] * w - w * 0.5f, tv = cv[k] * h - h * 0.5f;
                v[k] = (VF){ cu[k] * w, cv[k] * h, cxs + ia * tu + ib * tv, cys + ic * tu + id * tv, 0 };
            }
            sceGuDrawArray(GU_TRIANGLE_STRIP, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 4, 0, v);
        }
    }
    if (cur_semi == 1) sceGuDisable(GU_BLEND);
}

static void fill(int x, int y, int w, int h, uint32_t abgr) {
    sceGuDisable(GU_TEXTURE_2D);
    V16 *v = sceGuGetMemory(2 * sizeof(V16));
    v[0] = (V16){ 0, 0, (short)x, (short)y, 0 };
    v[1] = (V16){ 0, 0, (short)(x + w), (short)(y + h), 0 };
    sceGuColor(abgr);
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_VERTEX_16BIT | GU_TRANSFORM_2D, 2, 0, v);
    sceGuEnable(GU_TEXTURE_2D);
}

static uint32_t abgr(uint16_t c, uint32_t a) {
    return (c & 31) * 255 / 31 | ((c >> 5) & 31) * 255 / 31 << 8 | ((c >> 10) & 31) * 255 / 31 << 16 | a << 24;
}

/* brightness over the screen: up (white) or down (black) by f/16 */
void ge2d_brightness(int x, int y, int w, int h, int up, int f) {
    if (f <= 0) return;
    if (f > 16) f = 16;
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    fill(x, y, w, h, (up ? 0x00FFFFFFu : 0) | (uint32_t)(f * 255 / 16) << 24);
    sceGuDisable(GU_BLEND);
}

void ge2d_draw(int e, int y0) {
    const Eng *g = &engs[e];
    pal_ram = nds_mem_ptr(0x05000000u, 0x800);
    oam_ram = nds_mem_ptr(0x07000000u, 0x800);
    if (!pal_ram || !oam_ram) return;
    uint32_t dispcnt = NDS_IO32(g->io);
    bldcnt = NDS_IO16(g->io + 0x50);
    uint16_t bldalpha = NDS_IO16(g->io + 0x52);
    bld_mode = (bldcnt >> 6) & 3;
    eva = bldalpha & 31; evb = (bldalpha >> 8) & 31;
    if (eva > 16) eva = 16;
    if (evb > 16) evb = 16;
    int has3d = g->is_a && (dispcnt & 8) && (dispcnt & 0x100);

    sceGuScissor(0, y0, 256, y0 + 192);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDisable(GU_BLEND);
    sceGuEnable(GU_ALPHA_TEST);
    sceGuAlphaFunc(GU_GREATER, 0, 0xFF);
    sceGuEnable(GU_TEXTURE_2D);
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    sceGuTexScale(1, 1); sceGuTexOffset(0, 0);

    /* backdrop */
    uint16_t backdrop = *(const uint16_t *)(pal_ram + g->pal) & 0x7FFF;
    fill(0, y0, 256, 192, abgr(backdrop, 255));
    if (has3d) sceGuClear(GU_DEPTH_BUFFER_BIT);   /* within the scissor */

    if (dispcnt & 0x1000) {
        obj_clut4 = make_clut((const uint16_t *)(pal_ram + g->pal + 0x200), 256, 16);
        obj_clut8 = make_clut((const uint16_t *)(pal_ram + g->pal + 0x200), 256, 256);
    }
    for (int bg = 0; bg < 4; bg++)   /* atlases of hidden layers give their memory back */
        if (!(dispcnt & (0x100u << bg)) && atlas[e][bg]) { free(atlas[e][bg]); atlas[e][bg] = NULL; atlas_size[e][bg] = 0; }
    for (int p = 3; p >= 0; p--) {
        for (int bg = 3; bg >= 0; bg--) {
            if (!(dispcnt & (0x100u << bg))) continue;
            if ((NDS_IO16(g->io + 0x08 + bg * 2) & 3) != p) continue;
            if (bg == 0 && has3d) {
                ge3d_draw(0, y0, 256, 192);
                /* back to 2D state */
                sceGuScissor(0, y0, 256, y0 + 192);
                sceGuEnable(GU_ALPHA_TEST);
                sceGuAlphaFunc(GU_GREATER, 0, 0xFF);
                sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
                sceGuTexFilter(GU_NEAREST, GU_NEAREST);
                sceGuTexWrap(GU_CLAMP, GU_CLAMP);
                sceGuTexScale(1, 1); sceGuTexOffset(0, 0);
                continue;
            }
            set_blend(bg, 0);
            if (text_layer(dispcnt, bg)) draw_text_bg(e, bg, y0);
            else {
                int mode = dispcnt & 7;
                draw_affine_bg(e, bg, y0, (bg == 2 && mode == 5) || (bg == 3 && mode >= 3));
            }
            sceGuDisable(GU_BLEND);
        }
        if (dispcnt & 0x1000) draw_sprites(e, p, y0);
    }
    sceGuDisable(GU_ALPHA_TEST);

    /* BLDCNT brightness when it covers every visible layer (a whole-screen fade) */
    if (bld_mode >= 2) {
        uint32_t vis = ((dispcnt >> 8) & 0x1F);
        if ((bldcnt & vis) == vis) ge2d_brightness(0, y0, 256, 192, bld_mode == 2, NDS_IO16(g->io + 0x54) & 31);
    }
    uint16_t mb = NDS_IO16(g->io + 0x6C);
    if ((mb >> 14) == 1 || (mb >> 14) == 2) ge2d_brightness(0, y0, 256, 192, (mb >> 14) == 1, mb & 31);
}
