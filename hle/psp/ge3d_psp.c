/*
 * DS 3D on the PSP GE.
 *
 * gx.c already runs the DS geometry engine (matrices, lighting, clipping) and leaves
 * clip-space polygons in a GxFrame. Here they are handed to the GE instead of the
 * software rasteriser in gpu3d.c, which costs ~200 ms per frame on the PSP's CPU.
 *
 * Positions: perspective frames send (x, y, w) and a projection matrix that rebuilds
 * clip space with w' = w and a depth that grows with w (the GE has no vertex w input);
 * orthographic frames (all w equal) send (x, y, z) as they are. The GE then does the
 * perspective-correct interpolation itself.
 *
 * Textures: converted from DS VRAM into a cache (5551, or 4444 for formats with
 * translucent texels), keyed by TEXIMAGE_PARAM + PLTT_BASE and checked with a hash of
 * their data once per frame. Mirrored repeat is done by converting a mirrored copy.
 *
 * Approximations: toon/highlight shading per vertex instead of per pixel, no edge
 * marking, fog, anti-aliasing or shadow polygons.
 */
#include <pspgu.h>
#include <pspkernel.h>
#include <malloc.h>
#include <string.h>
#include <math.h>
#include "gx.h"
#include "vram.h"
#include "../../runtime/nds_io.h"
#include "../plat.h"
#include "ge3d_psp.h"

typedef struct { float u, v; uint32_t color; float x, y, z; } GVtx;

/* ---- texture cache ---- */
#define TC_SLOTS   128
#define TC_BUDGET  (384 * 1024)   /* bytes of converted textures kept */

typedef struct {
    uint32_t tex, pltt, hash, frame;
    uint16_t w, h;                /* GE size (doubled on mirrored axes) */
    int psm;
    void *data;
    uint32_t bytes;
    uint32_t last_use;
} TexEntry;

static TexEntry tc[TC_SLOTS];
static uint32_t tc_bytes, frame_no;

static const int tex_bpp[8] = { 0, 8, 2, 4, 8, 2, 8, 16 };

static uint32_t data_hash(uint32_t tex, uint32_t pltt) {
    int w = 8 << ((tex >> 20) & 7), h = 8 << ((tex >> 23) & 7), fmt = (tex >> 26) & 7;
    uint32_t base = (tex & 0xFFFF) * 8, bytes = (uint32_t)(w * h * tex_bpp[fmt] / 8);
    uint32_t hsh = 2166136261u;
    for (uint32_t a = base; a < base + bytes; a += 4) {
        uint8_t *s = vram_tex[(a >> 17) & 3];
        uint32_t v = s ? *(uint32_t *)(s + (a & 0x1FFFC)) : 0;
        hsh = (hsh ^ v) * 16777619u;
    }
    int ncol = fmt == 2 ? 4 : fmt == 3 ? 16 : fmt == 7 ? 0 : 256;
    uint32_t pb = pltt * (fmt == 2 ? 8 : 16);
    for (int i = 0; i < ncol; i += 2) {
        uint32_t a = pb + i * 2;
        uint8_t *s = vram_texpal[(a >> 14) & 7];
        hsh = (hsh ^ (s ? *(uint32_t *)(s + (a & 0x3FFC)) : 0)) * 16777619u;
    }
    if (fmt == 5) hsh ^= 0x5A5A5A5Au;   /* palette data of compressed textures sits elsewhere: always rebuilt on change of params */
    return hsh;
}

static void tc_evict(uint32_t need) {
    while (tc_bytes + need > TC_BUDGET) {
        int victim = -1;
        for (int i = 0; i < TC_SLOTS; i++)
            if (tc[i].data && tc[i].frame != frame_no && (victim < 0 || tc[i].last_use < tc[victim].last_use)) victim = i;
        if (victim < 0) return;
        free(tc[victim].data);
        tc_bytes -= tc[victim].bytes;
        tc[victim].data = NULL;
    }
}

static TexEntry *tex_get(uint32_t tex, uint32_t pltt) {
    tex &= 0x3FFFFFFFu | (1u << 29);
    uint32_t key = (tex * 2654435761u) ^ (pltt * 40503u);
    int free_slot = -1;
    TexEntry *e = NULL;
    for (int i = 0; i < TC_SLOTS; i++) {
        if (tc[i].data && tc[i].tex == tex && tc[i].pltt == pltt) { e = &tc[i]; break; }
        if (!tc[i].data && free_slot < 0) free_slot = i;
    }
    (void)key;
    if (e && e->frame == frame_no) { e->last_use = frame_no; return e; }
    uint32_t hsh = data_hash(tex, pltt);
    if (e && e->hash == hsh) { e->frame = e->last_use = frame_no; return e; }

    int w = 8 << ((tex >> 20) & 7), h = 8 << ((tex >> 23) & 7), fmt = (tex >> 26) & 7;
    int mx = (tex >> 16 & 1) && (tex >> 18 & 1), my = (tex >> 17 & 1) && (tex >> 19 & 1);
    int gw = w << mx, gh = h << my;
    if (gw > 512 || gh > 512) return NULL;
    int psm = (fmt == 1 || fmt == 6) ? GU_PSM_4444 : GU_PSM_5551;
    uint32_t bytes = (uint32_t)(gw * gh * 2);
    if (!e) {
        tc_evict(bytes);
        if (free_slot < 0) {   /* no free slot: take the least recently used one */
            for (int i = 0; i < TC_SLOTS; i++)
                if (tc[i].frame != frame_no && (free_slot < 0 || tc[i].last_use < tc[free_slot].last_use)) free_slot = i;
            if (free_slot < 0) return NULL;
            free(tc[free_slot].data); tc_bytes -= tc[free_slot].bytes; tc[free_slot].data = NULL;
        }
        e = &tc[free_slot];
    } else { free(e->data); tc_bytes -= e->bytes; e->data = NULL; tc_evict(bytes); }
    e->data = memalign(16, bytes);
    if (!e->data) return NULL;
    e->tex = tex; e->pltt = pltt; e->hash = hsh; e->frame = e->last_use = frame_no;
    e->w = (uint16_t)gw; e->h = (uint16_t)gh; e->psm = psm; e->bytes = bytes;
    tc_bytes += bytes;
    /* convert with the reference sampler; wrap bits cleared so it never clamps */
    uint32_t tp = tex & ~(0xFu << 16);
    uint16_t *out = e->data;
    for (int y = 0; y < gh; y++)
        for (int x = 0; x < gw; x++) {
            int sx = x < w ? x : 2 * w - 1 - x, sy = y < h ? y : 2 * h - 1 - y;
            uint32_t t = gpu3d_texel(tp, pltt, sx, sy);
            uint32_t a = t >> 16, c = t & 0x7FFF;
            if (psm == GU_PSM_5551) out[y * gw + x] = (uint16_t)(c | (a ? 0x8000 : 0));
            else {
                uint32_t r = (c & 31) >> 1, g = ((c >> 5) & 31) >> 1, b = ((c >> 10) & 31) >> 1;
                out[y * gw + x] = (uint16_t)(r | g << 4 | b << 8 | (a >> 1) << 12);
            }
        }
    sceKernelDcacheWritebackRange(e->data, bytes);
    return e;
}

void ge3d_free_caches(void) {
    for (int i = 0; i < TC_SLOTS; i++) { free(tc[i].data); tc[i].data = NULL; }
    tc_bytes = 0;
}

/* ---- drawing ---- */
static inline uint32_t vcolor(const GxVertex *v, uint32_t attr, int mode) {
    int r = (int)v->r, g = (int)v->g, b = (int)v->b;
    if (mode == 2) {   /* toon / highlight, per vertex */
        uint16_t tc16 = NDS_IO16(0x380 + (r & 31) * 2);
        if (NDS_IO16(0x060) & 2) { r += tc16 & 31; g = r; b = r; }
        else { r = tc16 & 31; g = (tc16 >> 5) & 31; b = (tc16 >> 10) & 31; }
    }
    r = r > 31 ? 31 : r < 0 ? 0 : r; g = g > 31 ? 31 : g < 0 ? 0 : g; b = b > 31 ? 31 : b < 0 ? 0 : b;
    uint32_t a = (attr >> 16) & 31;
    return (uint32_t)(r * 255 / 31) | (uint32_t)(g * 255 / 31) << 8 | (uint32_t)(b * 255 / 31) << 16 | (a * 255 / 31) << 24;
}

void ge3d_draw(int rx, int ry, int rw, int rh) {
    const GxFrame *f = &gx_frames[gx_shown];
    frame_no++;
    if (!f->count) return;
    uint32_t d3 = NDS_IO16(0x060);
    int tex_on = d3 & 1, atest = (d3 >> 2) & 1, blend_on = (d3 >> 3) & 1;
    uint32_t aref = NDS_IO16(0x340) & 31;
    float sx = rw / 256.0f, sy = rh / 192.0f;

    /* orthographic if every vertex has the same w */
    int ortho = 1;
    float w0 = f->nvert ? f->vert[0].w : 1, wmin = 1e30f;
    for (int i = 0; i < f->nvert; i++) {
        float w = f->vert[i].w;
        if (fabsf(w - w0) > 1e-4f * fabsf(w0)) ortho = 0;
        if (w > 0 && w < wmin) wmin = w;
    }
    if (wmin > 1e29f) wmin = 1;

    /* viewport: DS pixels (y from the bottom) to the destination rectangle */
    int vx1 = f->viewport & 0xFF, vy1 = (f->viewport >> 8) & 0xFF;
    int vx2 = (f->viewport >> 16) & 0xFF, vy2 = f->viewport >> 24;
    float vw = (float)(vx2 - vx1 + 1), vh = (float)(vy2 - vy1 + 1);
    float cx = rx + (vx1 + vw * 0.5f) * sx, cy = ry + (192 - (vy1 + vh * 0.5f)) * sy;
    sceGuOffset(2048 - 240, 2048 - 136);
    sceGuViewport(2048 - 240 + (int)cx, 2048 - 136 + (int)cy, (int)(vw * sx), (int)(vh * sy));
    sceGuScissor(rx, ry, rx + rw, ry + rh);

    ScePspFMatrix4 id = { {1,0,0,0}, {0,1,0,0}, {0,0,1,0}, {0,0,0,1} };
    ScePspFMatrix4 proj = id;
    if (!ortho) {
        /* vertex (x, y, w): clip w' = w, z' = a*w + b gives z'/w' = a + b/w, increasing with w */
        proj.z = (ScePspFVector4){ 0, 0, 1.0f, 1.0f };
        proj.w = (ScePspFVector4){ 0, 0, -2.0f * wmin * 0.999f, 0 };
    }
    sceGuSetMatrix(GU_PROJECTION, &proj);
    sceGuSetMatrix(GU_VIEW, &id);
    sceGuSetMatrix(GU_MODEL, &id);

    sceGuEnable(GU_DEPTH_TEST);
    sceGuDepthFunc(GU_GEQUAL);
    sceGuEnable(GU_ALPHA_TEST);
    sceGuEnable(GU_CLIP_PLANES);
    sceGuShadeModel(GU_SMOOTH);
    sceGuDisable(GU_CULL_FACE);

    /* rear plane: an opaque clear colour covers the layers behind the 3D */
    uint32_t cc = NDS_IO32(0x350);
    if ((cc >> 16) & 31) {
        sceGuDisable(GU_TEXTURE_2D);
        sceGuDisable(GU_DEPTH_TEST);
        GVtx *q = sceGuGetMemory(2 * sizeof(GVtx));
        uint32_t c = cc & 0x7FFF;
        uint32_t col = (c & 31) * 255 / 31 | ((c >> 5) & 31) * 255 / 31 << 8 | ((c >> 10) & 31) * 255 / 31 << 16 | 0xFF000000u;
        q[0] = (GVtx){ 0, 0, col, (float)rx, (float)ry, 0 };
        q[1] = (GVtx){ 0, 0, col, (float)(rx + rw), (float)(ry + rh), 0 };
        sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, q);
        sceGuEnable(GU_DEPTH_TEST);
    }

    /* state changes only when the polygon needs different state */
    TexEntry *cur_tex = (TexEntry *)-1;
    int cur_blend = -1, cur_dmask = -1, cur_tfx = -1;
    uint32_t cur_wrap = ~0u;
    sceGuAlphaFunc(GU_GREATER, atest ? (int)(aref * 255 / 31) : 0, 0xFF);
    /* the list must keep room for what follows the 3D; stop drawing before it overflows */
    unsigned list_used = 0;
    extern const unsigned ge_list_bytes;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < f->count; i++) {
            if (list_used > ge_list_bytes - 16384) break;
            const GxPoly *p = &f->poly[i];
            if (p->translucent != pass) continue;
            list_used += p->n * sizeof(GVtx) + 96;   /* vertices + state commands, upper bound */
            int mode = (p->attr >> 4) & 3;
            if (mode == 3 || !((p->attr >> 16) & 31)) continue;   /* shadow, wireframe */
            int textured = tex_on && ((p->tex >> 26) & 7);
            TexEntry *te = textured ? tex_get(p->tex, p->pltt) : NULL;
            if (textured && !te) textured = 0;
            if (!textured) te = NULL;
            if (te != cur_tex) {
                if (te) {
                    if (!cur_tex || cur_tex == (TexEntry *)-1) sceGuEnable(GU_TEXTURE_2D);
                    sceGuTexMode(te->psm, 0, 0, 0);
                    sceGuTexImage(0, te->w, te->h, te->w, te->data);
                    sceGuTexFlush();
                    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
                    sceGuTexScale(1.0f / te->w, 1.0f / te->h);
                    sceGuTexOffset(0, 0);
                } else sceGuDisable(GU_TEXTURE_2D);
                cur_tex = te;
            }
            if (te) {
                int tfx = mode == 1 ? GU_TFX_DECAL : GU_TFX_MODULATE;
                if (tfx != cur_tfx) { sceGuTexFunc(tfx, GU_TCC_RGBA); cur_tfx = tfx; }
                uint32_t wrap = (p->tex >> 16) & 3;
                if (wrap != cur_wrap) { sceGuTexWrap(wrap & 1 ? GU_REPEAT : GU_CLAMP, wrap & 2 ? GU_REPEAT : GU_CLAMP); cur_wrap = wrap; }
            }
            int blend = blend_on && p->translucent;
            if (blend != cur_blend) {
                if (blend) { sceGuEnable(GU_BLEND); sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0); }
                else sceGuDisable(GU_BLEND);
                cur_blend = blend;
            }
            int dmask = p->translucent && !(p->attr & (1u << 11));
            if (dmask != cur_dmask) { sceGuDepthMask(dmask ? GU_TRUE : GU_FALSE); cur_dmask = dmask; }

            int n = p->n;
            GVtx *v = sceGuGetMemory(n * sizeof(GVtx));
            for (int k = 0; k < n; k++) {
                const GxVertex *s = &f->vert[p->first + k];
                v[k].u = s->s; v[k].v = s->t;
                v[k].color = vcolor(s, p->attr, mode);
                if (ortho) {   /* constant w (often not 1): divide here */
                    float iw = 1.0f / s->w;
                    v[k].x = s->x * iw; v[k].y = s->y * iw; v[k].z = s->z * iw;
                } else { v[k].x = s->x; v[k].y = s->y; v[k].z = s->w; }
            }
            sceGuDrawArray(GU_TRIANGLE_FAN, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                           n, 0, v);
        }
    }
    sceGuDepthMask(GU_FALSE);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_ALPHA_TEST);
    sceGuEnable(GU_TEXTURE_2D);
    sceGuViewport(2048, 2048, 480, 272);
    sceGuScissor(0, 0, 480, 272);
}
