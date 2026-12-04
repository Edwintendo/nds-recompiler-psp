/*
 * Software rasteriser for the polygons of a GxFrame (reference renderer, used on the PC;
 * the PSP draws the same polygons with the GE).
 *
 * Perspective-correct colour and texture coordinates, depth test (z/w), opaque
 * polygons first then translucent ones in order, alpha test and alpha blending
 * (DISP3DCNT), texture modulate / decal, all seven texture formats.
 * Toon and highlight shading (polygon mode 2) use TOON_TABLE.
 * Not yet: edge marking, anti-aliasing, fog, shadow polygons,
 * wireframe (alpha 0) polygons, rear-plane bitmap.
 */
#include "hle.h"
#include "gx.h"
#include "vram.h"
#include "../../runtime/nds_io.h"
#include <math.h>
#include <string.h>
#include <stdlib.h>

/* allocated on first use: the PSP draws 3D with the GE and never needs them */
uint32_t *gpu3d_out;
static float *zbuf;

static inline uint8_t tex8(uint32_t a) {
    uint8_t *s = vram_tex[(a >> 17) & 3];
    return s ? s[a & 0x1FFFF] : 0;
}
static inline uint16_t tex16(uint32_t a) { return (uint16_t)(tex8(a) | tex8(a + 1) << 8); }
static inline uint16_t pal16(uint32_t a) {
    uint8_t *s = vram_texpal[(a >> 14) & 7];
    return s ? *(uint16_t *)(s + (a & 0x3FFE)) : 0;
}

/* Texel as RGB555 + alpha (0..31) in bits 16-20; alpha 0 = transparent. */
uint32_t gpu3d_texel(uint32_t tp, uint32_t pltt, int s, int t) {
    int w = 8 << ((tp >> 20) & 7), h = 8 << ((tp >> 23) & 7);
    if (!(tp & (1u << 16))) s = s < 0 ? 0 : s >= w ? w - 1 : s;          /* clamp */
    else if (tp & (1u << 18)) { s &= 2 * w - 1; if (s >= w) s = 2 * w - 1 - s; }   /* mirror */
    else s &= w - 1;                                                     /* repeat */
    if (!(tp & (1u << 17))) t = t < 0 ? 0 : t >= h ? h - 1 : t;
    else if (tp & (1u << 19)) { t &= 2 * h - 1; if (t >= h) t = 2 * h - 1 - t; }
    else t &= h - 1;
    uint32_t base = (tp & 0xFFFF) * 8, fmt = (tp >> 26) & 7, i = (uint32_t)(t * w + s);
    uint32_t pb = pltt * 16, idx, a = 31;
    int c0t = (tp >> 29) & 1;
    switch (fmt) {
    case 1: { uint8_t b = tex8(base + i); idx = b & 31; a = (b >> 5) * 4 + (b >> 5) / 2; break; }
    case 2: idx = (tex8(base + i / 4) >> ((i & 3) * 2)) & 3; pb = pltt * 8;
            if (c0t && !idx) return 0; break;
    case 3: idx = (tex8(base + i / 2) >> ((i & 1) * 4)) & 15; if (c0t && !idx) return 0; break;
    case 4: idx = tex8(base + i); if (c0t && !idx) return 0; break;
    case 5: {   /* 4x4 compressed: 2-bit texels, per-block palette data in slot 1 */
        uint32_t bx = s / 4, by = t / 4, blk = by * (w / 4) + bx;
        uint32_t data = tex8(base + blk * 4 + (t & 3));
        uint32_t ti = (data >> ((s & 3) * 2)) & 3;
        uint32_t iaddr = 0x20000 + ((base & 0x1FFFF) >> 1) + ((base >= 0x40000) ? 0x10000 : 0) + blk * 2;
        uint32_t info = tex16(iaddr), pa = pb + (info & 0x3FFF) * 4, mode = info >> 14;
        uint16_t c0 = pal16(pa), c1 = pal16(pa + 2);
        if (ti == 0) return c0 | 31u << 16;
        if (ti == 1) return c1 | 31u << 16;
        #define MIX(x, y, wx, wy, d) (uint16_t)((((x & 31) * wx + (y & 31) * wy) / d) | \
            ((((x >> 5) & 31) * wx + ((y >> 5) & 31) * wy) / d) << 5 | ((((x >> 10) & 31) * wx + ((y >> 10) & 31) * wy) / d) << 10)
        if (ti == 2) {
            if (mode == 0 || mode == 2) return pal16(pa + 4) | 31u << 16;
            if (mode == 1) return MIX(c0, c1, 1, 1, 2) | 31u << 16;
            return MIX(c0, c1, 5, 3, 8) | 31u << 16;
        }
        if (mode == 2) return pal16(pa + 6) | 31u << 16;
        if (mode == 3) return MIX(c0, c1, 3, 5, 8) | 31u << 16;
        return 0;
        #undef MIX
    }
    case 6: { uint8_t b = tex8(base + i); idx = b & 7; a = b >> 3; break; }
    case 7: { uint16_t c = tex16(base + i * 2); return (c & 0x8000) ? (c & 0x7FFF) | 31u << 16 : 0; }
    default: return 31u << 16 | 0x7FFF;
    }
    if (!a) return 0;
    return pal16(pb + idx * 2) | a << 16;
}

typedef struct { float x, y, z, iw, r, g, b, s, t; } SV;   /* screen vertex, attributes premultiplied by 1/w */

static void raster_tri(const GxPoly *p, SV *a, SV *b, SV *c, int blend_on, int atest, uint32_t aref, int tex_on) {
    float area = (b->x - a->x) * (c->y - a->y) - (c->x - a->x) * (b->y - a->y);
    if (fabsf(area) < 1e-6f) return;
    int minx = (int)floorf(fminf(a->x, fminf(b->x, c->x))), maxx = (int)ceilf(fmaxf(a->x, fmaxf(b->x, c->x)));
    int miny = (int)floorf(fminf(a->y, fminf(b->y, c->y))), maxy = (int)ceilf(fmaxf(a->y, fmaxf(b->y, c->y)));
    if (minx < 0) minx = 0;
    if (miny < 0) miny = 0;
    if (maxx > 255) maxx = 255;
    if (maxy > 191) maxy = 191;
    uint32_t palpha = (p->attr >> 16) & 31, mode = (p->attr >> 4) & 3;
    int textured = tex_on && ((p->tex >> 26) & 7);
    int depth_write = !p->translucent || (p->attr & (1u << 11));
    for (int y = miny; y <= maxy; y++) {
        for (int x = minx; x <= maxx; x++) {
            float px = x + 0.5f, py = y + 0.5f;
            float w0 = ((b->x - px) * (c->y - py) - (c->x - px) * (b->y - py)) / area;
            float w1 = ((c->x - px) * (a->y - py) - (a->x - px) * (c->y - py)) / area;
            float w2 = 1 - w0 - w1;
            if (w0 < 0 || w1 < 0 || w2 < 0) continue;
            float z = w0 * a->z + w1 * b->z + w2 * c->z;
            int o = y * 256 + x;
            if (z >= zbuf[o]) continue;
            float iw = w0 * a->iw + w1 * b->iw + w2 * c->iw, ww = 1.0f / iw;
            float r = (w0 * a->r + w1 * b->r + w2 * c->r) * ww;
            float g = (w0 * a->g + w1 * b->g + w2 * c->g) * ww;
            float bl = (w0 * a->b + w1 * b->b + w2 * c->b) * ww;
            int cr = (int)r, cg = (int)g, cb = (int)bl;
            uint32_t ca = palpha;
            int hr = 0, hg = 0, hb = 0;
            if (mode == 2) {   /* toon: the red component indexes the toon table; highlight: added after */
                uint16_t tc = NDS_IO16(0x380 + (cr & 31) * 2);
                if (NDS_IO16(0x060) & 2) { hr = tc & 31; hg = (tc >> 5) & 31; hb = (tc >> 10) & 31; cg = cb = cr; }
                else { cr = tc & 31; cg = (tc >> 5) & 31; cb = (tc >> 10) & 31; }
            }
            if (textured) {
                float s = (w0 * a->s + w1 * b->s + w2 * c->s) * ww, t = (w0 * a->t + w1 * b->t + w2 * c->t) * ww;
                uint32_t tx = gpu3d_texel(p->tex, p->pltt, (int)floorf(s), (int)floorf(t));
                uint32_t ta = tx >> 16;
                if (!ta) continue;
                int tr = tx & 31, tg = (tx >> 5) & 31, tb = (tx >> 10) & 31;
                if (mode == 1) {   /* decal */
                    cr = (tr * ta + cr * (31 - ta)) / 31; cg = (tg * ta + cg * (31 - ta)) / 31; cb = (tb * ta + cb * (31 - ta)) / 31;
                } else {           /* modulate */
                    cr = ((tr + 1) * (cr + 1) - 1) / 32; cg = ((tg + 1) * (cg + 1) - 1) / 32; cb = ((tb + 1) * (cb + 1) - 1) / 32;
                    ca = ((ta + 1) * (palpha + 1) - 1) / 32;
                }
            }
            cr += hr; cg += hg; cb += hb;
            if (cr > 31) cr = 31;
            if (cg > 31) cg = 31;
            if (cb > 31) cb = 31;
            if (atest && ca <= aref) continue;
            if (!ca) continue;
            uint32_t dst = gpu3d_out[o];
            if (blend_on && ca < 31 && (dst >> 16)) {
                int dr = dst & 31, dg = (dst >> 5) & 31, db = (dst >> 10) & 31, da = (dst >> 16) & 31;
                cr = (cr * (ca + 1) + dr * (31 - ca)) / 32;
                cg = (cg * (ca + 1) + dg * (31 - ca)) / 32;
                cb = (cb * (ca + 1) + db * (31 - ca)) / 32;
                ca = ca > (uint32_t)da ? ca : (uint32_t)da;
            }
            gpu3d_out[o] = (uint32_t)(cr | cg << 5 | cb << 10) | ca << 16;
            if (depth_write) zbuf[o] = z;
        }
    }
}

static void draw(const GxFrame *f, const GxPoly *p, int blend_on, int atest, uint32_t aref, int tex_on) {
    if (((p->attr >> 4) & 3) == 3) return;              /* shadow polygons: not yet */
    if (!((p->attr >> 16) & 31)) return;                /* wireframe: not yet */
    int vx1 = f->viewport & 0xFF, vy1 = (f->viewport >> 8) & 0xFF;
    int vx2 = (f->viewport >> 16) & 0xFF, vy2 = f->viewport >> 24;
    float vw = (float)(vx2 - vx1 + 1), vh = (float)(vy2 - vy1 + 1);
    SV sv[10];
    for (int i = 0; i < p->n; i++) {
        const GxVertex *v = &f->vert[p->first + i];
        float iw = 1.0f / v->w;
        sv[i].x = (v->x * iw + 1) * vw * 0.5f + vx1;
        sv[i].y = 191 - ((v->y * iw + 1) * vh * 0.5f + vy1) + 1;
        sv[i].z = v->z * iw;
        sv[i].iw = iw;
        sv[i].r = v->r * iw; sv[i].g = v->g * iw; sv[i].b = v->b * iw;
        sv[i].s = v->s * iw; sv[i].t = v->t * iw;
    }
    for (int i = 1; i + 1 < p->n; i++) raster_tri(p, &sv[0], &sv[i], &sv[i + 1], blend_on, atest, aref, tex_on);
}

void gpu3d_render(void) {
    if (!gpu3d_out) {
        gpu3d_out = malloc(256 * 192 * sizeof *gpu3d_out);
        zbuf = malloc(256 * 192 * sizeof *zbuf);
        if (!gpu3d_out || !zbuf) { free(gpu3d_out); free(zbuf); gpu3d_out = NULL; zbuf = NULL; return; }
    }
    const GxFrame *f = &gx_frames[gx_shown];
    uint32_t cc = NDS_IO32(0x350), d3 = NDS_IO16(0x060);
    uint32_t clear = (cc & 0x7FFF) | (((cc >> 16) & 31) << 16);
    for (int i = 0; i < 256 * 192; i++) { gpu3d_out[i] = clear; zbuf[i] = 1e30f; }
    int tex_on = d3 & 1, atest = (d3 >> 2) & 1, blend_on = (d3 >> 3) & 1;
    uint32_t aref = NDS_IO16(0x340) & 31;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < f->count; i++)
            if (f->poly[i].translucent == pass) draw(f, &f->poly[i], blend_on, atest, aref, tex_on);
}
