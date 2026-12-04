/*
 * DS geometry engine: GX command FIFO / ports -> transformed, lit, clipped polygons.
 *
 * Matrices use the DS row-vector convention (v' = v * M) and are kept as floats.
 * The output of a frame (between two SWAP_BUFFERS) is a GxFrame; at VBlank it becomes
 * the frame the rasteriser (PC) or the GE back-end (PSP) draws.
 *
 * Not yet: specular shininess table, fog, toon/highlight tables (polygon mode 2 is drawn
 * as modulate), shadow polygons, the texture-matrix normal/vertex sources (mode 2/3),
 * exact BOX_TEST (it always reports "visible", which only costs drawing).
 */
#include "hle.h"
#include "gx.h"
#include "../../runtime/nds_io.h"
#include <math.h>
#include <string.h>

typedef float Mtx[4][4];

GxFrame gx_frames[2];
int gx_shown = 1;
static int building;           /* frame being filled */
static int swap_pending;

static Mtx proj, pos, vec, tex, clip;
static Mtx pos_stack[32], vec_stack[32], proj_stack[1], tex_stack[1];
static int sp_pos, sp_proj;
static int mtx_mode;
static int clip_dirty = 1;

static uint32_t poly_attr, poly_attr_pending, tex_param, pltt_base;
static float vcol[3] = { 31, 31, 31 };
static float s_cur, t_cur, s_raw, t_raw;
static int prim, prim_count, odd;
static GxVertex strip[4];
static int16_t last_v[3];
static float light_vec[4][3], light_col[4][3], light_half[4][3];
static float dif[3], amb[3], spe[3], emi[3];
static int vcol_from_dif;

static uint32_t param[32];
static int nparam;
static uint32_t cur_cmd;
static uint32_t pending[4];
static int npending, pend_i;

static const uint8_t cmd_params[256] = {
    [0x10] = 1, [0x11] = 0, [0x12] = 1, [0x13] = 1, [0x14] = 1, [0x15] = 0, [0x16] = 16, [0x17] = 12,
    [0x18] = 16, [0x19] = 12, [0x1A] = 9, [0x1B] = 3, [0x1C] = 3,
    [0x20] = 1, [0x21] = 1, [0x22] = 1, [0x23] = 2, [0x24] = 1, [0x25] = 1, [0x26] = 1, [0x27] = 1,
    [0x28] = 1, [0x29] = 1, [0x2A] = 1, [0x2B] = 1,
    [0x30] = 1, [0x31] = 1, [0x32] = 1, [0x33] = 1, [0x34] = 32,
    [0x40] = 1, [0x41] = 0, [0x50] = 1, [0x60] = 1, [0x70] = 3, [0x71] = 2, [0x72] = 1,
};
static uint8_t cmd_valid[256];

static void ident(Mtx m) {
    memset(m, 0, sizeof(Mtx));
    m[0][0] = m[1][1] = m[2][2] = m[3][3] = 1;
}

static void mul(Mtx out, Mtx a, Mtx b) {   /* out = a * b */
    Mtx r;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            r[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j] + a[i][3] * b[3][j];
    memcpy(out, r, sizeof r);
}

/* out = a * b for affine matrices (last column 0,0,0,1): the position/vector stacks */
static void mul_affine(Mtx out, Mtx a, Mtx b) {
    Mtx r;
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 3; j++)
            r[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j] + (i == 3 ? b[3][j] : 0);
        r[i][3] = i == 3 ? 1.0f : 0.0f;
    }
    memcpy(out, r, sizeof r);
}

static float fx12(uint32_t v) { return (int32_t)v / 4096.0f; }

static void update_clip(void) {
    if (clip_dirty) { mul(clip, pos, proj); clip_dirty = 0; }
}

/* Apply `m` (already built) to the current matrix (or matrices) by left-multiplying. */
static void apply(Mtx m, int is_vec_too) {
    switch (mtx_mode) {
    case 0: mul(proj, m, proj); break;
    case 1: mul_affine(pos, m, pos); break;
    case 2: mul_affine(pos, m, pos); if (is_vec_too) mul_affine(vec, m, vec); break;
    case 3: mul(tex, m, tex); break;
    }
    clip_dirty = 1;
}

static void load(Mtx m) {
    switch (mtx_mode) {
    case 0: memcpy(proj, m, sizeof(Mtx)); break;
    case 1: memcpy(pos, m, sizeof(Mtx)); break;
    case 2: memcpy(pos, m, sizeof(Mtx)); memcpy(vec, m, sizeof(Mtx)); break;
    case 3: memcpy(tex, m, sizeof(Mtx)); break;
    }
    clip_dirty = 1;
}

static void read_mtx(Mtx m, int rows, int cols, const uint32_t *p) {
    ident(m);
    for (int i = 0; i < rows; i++)
        for (int j = 0; j < cols; j++) m[i][j] = fx12(p[i * cols + j]);
}

static float c5(uint32_t c, int sh) { return (float)((c >> sh) & 31); }

/* light colour x material, per light and component: rebuilt when either changes */
static float lit_dif[4][3], lit_spe[4][3], lit_amb[4][3];
static int lit_dirty = 1;

static void lit_update(void) {
    for (int l = 0; l < 4; l++)
        for (int c = 0; c < 3; c++) {
            float k = light_col[l][c] * (1.0f / 31.0f);
            lit_dif[l][c] = k * dif[c]; lit_spe[l][c] = k * spe[c]; lit_amb[l][c] = k * amb[c];
        }
    lit_dirty = 0;
}

static void do_light(float nx, float ny, float nz) {
    if (lit_dirty) lit_update();
    float n0 = nx * vec[0][0] + ny * vec[1][0] + nz * vec[2][0];
    float n1 = nx * vec[0][1] + ny * vec[1][1] + nz * vec[2][1];
    float n2 = nx * vec[0][2] + ny * vec[1][2] + nz * vec[2][2];
    float r = emi[0], g = emi[1], b = emi[2];
    for (int l = 0; l < 4; l++) {
        if (!(poly_attr & (1u << l))) continue;
        float d = -(light_vec[l][0] * n0 + light_vec[l][1] * n1 + light_vec[l][2] * n2);
        if (d < 0) d = 0;
        /* half vector between the light and the line of sight (0,0,-1), normalised when set */
        float sdot = -(light_half[l][0] * n0 + light_half[l][1] * n1 + light_half[l][2] * n2);
        if (sdot < 0) sdot = 0;
        float sp = sdot * sdot;
        r += lit_dif[l][0] * d + lit_spe[l][0] * sp + lit_amb[l][0];
        g += lit_dif[l][1] * d + lit_spe[l][1] * sp + lit_amb[l][1];
        b += lit_dif[l][2] * d + lit_spe[l][2] * sp + lit_amb[l][2];
    }
    vcol[0] = r > 31 ? 31 : r;
    vcol[1] = g > 31 ? 31 : g;
    vcol[2] = b > 31 ? 31 : b;
}

/* ---- clipping in homogeneous space ---- */
static int clip_plane(GxVertex *in, int n, GxVertex *out, int axis, float sign) {
    int m = 0;
    for (int i = 0; i < n; i++) {
        GxVertex *a = &in[i], *b = &in[(i + 1) % n];
        float da = a->w - sign * (&a->x)[axis], db = b->w - sign * (&b->x)[axis];
        if (da >= 0) out[m++] = *a;
        if ((da >= 0) != (db >= 0)) {
            float t = da / (da - db);
            GxVertex v;
            float *pa = &a->x, *pb = &b->x, *pv = &v.x;
            for (int k = 0; k < 9; k++) pv[k] = pa[k] + (pb[k] - pa[k]) * t;
            out[m++] = v;
        }
    }
    return m;
}

static void emit_poly(GxVertex *v, int n) {
    GxFrame *f = &gx_frames[building];
    if (f->count >= GX_MAX_POLYS || f->nvert > GX_MAX_VERTS - 10) return;
    GxVertex a[10], b[10];
    memcpy(a, v, sizeof(GxVertex) * n);
    /* most polygons are entirely inside: clip only when a vertex is out */
    int inside = 1;
    for (int i = 0; i < n && inside; i++) {
        float w = a[i].w;
        inside = fabsf(a[i].x) <= w && fabsf(a[i].y) <= w && fabsf(a[i].z) <= w;
    }
    if (!inside)
        for (int axis = 0; axis < 3 && n; axis++) {
            n = clip_plane(a, n, b, axis, 1);
            n = n ? clip_plane(b, n, a, axis, -1) : 0;
        }
    if (n < 3) return;
    /* back/front culling in screen space */
    float sx[10], sy[10], area = 0;
    for (int i = 0; i < n; i++) { float iw = 1.0f / a[i].w; sx[i] = a[i].x * iw; sy[i] = a[i].y * iw; }
    for (int i = 0; i < n; i++) {
        int j = i + 1 == n ? 0 : i + 1;
        area += sx[i] * sy[j] - sx[j] * sy[i];
    }
    int front = area > 0;   /* counter-clockwise on screen (y up) = front */
    if (front && !(poly_attr & 0x80)) return;
    if (!front && !(poly_attr & 0x40)) return;
    GxPoly *p = &f->poly[f->count++];
    p->first = (uint16_t)f->nvert;
    memcpy(&f->vert[f->nvert], a, sizeof(GxVertex) * n);
    f->nvert += n;
    p->n = (uint16_t)n;
    p->attr = poly_attr;
    p->tex = tex_param;
    p->pltt = pltt_base;
    uint32_t alpha = (poly_attr >> 16) & 31, fmt = (tex_param >> 26) & 7;
    p->translucent = (alpha && alpha < 31) || fmt == 1 || fmt == 6;
}

static void vertex(int16_t x, int16_t y, int16_t z) {
    last_v[0] = x; last_v[1] = y; last_v[2] = z;
    update_clip();
    float fx = x / 4096.0f, fy = y / 4096.0f, fz = z / 4096.0f;
    GxVertex v;
    v.x = fx * clip[0][0] + fy * clip[1][0] + fz * clip[2][0] + clip[3][0];
    v.y = fx * clip[0][1] + fy * clip[1][1] + fz * clip[2][1] + clip[3][1];
    v.z = fx * clip[0][2] + fy * clip[1][2] + fz * clip[2][2] + clip[3][2];
    v.w = fx * clip[0][3] + fy * clip[1][3] + fz * clip[2][3] + clip[3][3];
    v.r = vcol[0]; v.g = vcol[1]; v.b = vcol[2];
    v.s = s_cur; v.t = t_cur;
    if ((tex_param >> 30) == 3) {   /* vertex source texture coordinates */
        v.s = s_raw + (fx * tex[0][0] + fy * tex[1][0] + fz * tex[2][0]) * 16.0f / 16.0f;
        v.t = t_raw + (fx * tex[0][1] + fy * tex[1][1] + fz * tex[2][1]) * 16.0f / 16.0f;
    }
    strip[prim_count++] = v;
    switch (prim) {
    case 0: if (prim_count == 3) { emit_poly(strip, 3); prim_count = 0; } break;
    case 1: if (prim_count == 4) { emit_poly(strip, 4); prim_count = 0; } break;
    case 2:
        if (prim_count == 3) {
            GxVertex t[3] = { strip[0], strip[1], strip[2] };
            if (odd) { t[0] = strip[1]; t[1] = strip[0]; }
            emit_poly(t, 3);
            odd ^= 1;
            strip[0] = strip[1]; strip[1] = strip[2];
            prim_count = 2;
        }
        break;
    case 3:
        if (prim_count == 4) {
            GxVertex q[4] = { strip[0], strip[1], strip[3], strip[2] };
            emit_poly(q, 4);
            strip[0] = strip[2]; strip[1] = strip[3];
            prim_count = 2;
        }
        break;
    }
}

#ifdef GX_HIST   /* debug build: command histogram at exit */
#include <stdio.h>
unsigned long gx_hist[256];
__attribute__((destructor)) static void gx_hist_dump(void) {
    for (int i = 0; i < 256; i++) if (gx_hist[i] > 100000) fprintf(stderr, "gx %02x %lu\n", i, gx_hist[i]);
}
#endif
static void execute(uint32_t cmd, const uint32_t *p) {
    Mtx m;
#ifdef GX_HIST
    gx_hist[cmd]++;
#endif
    switch (cmd) {
    case 0x10: mtx_mode = p[0] & 3; break;
    case 0x11:
        if (mtx_mode == 0) { memcpy(proj_stack[0], proj, sizeof(Mtx)); sp_proj = 1; }
        else if (mtx_mode == 3) memcpy(tex_stack[0], tex, sizeof(Mtx));
        else if (sp_pos < 31) { memcpy(pos_stack[sp_pos], pos, sizeof(Mtx)); memcpy(vec_stack[sp_pos], vec, sizeof(Mtx)); sp_pos++; }
        break;
    case 0x12:
        if (mtx_mode == 0) { memcpy(proj, proj_stack[0], sizeof(Mtx)); sp_proj = 0; }
        else if (mtx_mode == 3) memcpy(tex, tex_stack[0], sizeof(Mtx));
        else {
            int off = ((int32_t)(p[0] << 26)) >> 26;
            sp_pos -= off;
            if (sp_pos < 0) sp_pos = 0;
            if (sp_pos > 31) sp_pos = 31;
            memcpy(pos, pos_stack[sp_pos], sizeof(Mtx)); memcpy(vec, vec_stack[sp_pos], sizeof(Mtx));
        }
        clip_dirty = 1;
        break;
    case 0x13:
        if (mtx_mode == 0) memcpy(proj_stack[0], proj, sizeof(Mtx));
        else if (mtx_mode == 3) memcpy(tex_stack[0], tex, sizeof(Mtx));
        else { int i = p[0] & 31; memcpy(pos_stack[i], pos, sizeof(Mtx)); memcpy(vec_stack[i], vec, sizeof(Mtx)); }
        break;
    case 0x14:
        if (mtx_mode == 0) memcpy(proj, proj_stack[0], sizeof(Mtx));
        else if (mtx_mode == 3) memcpy(tex, tex_stack[0], sizeof(Mtx));
        else { int i = p[0] & 31; memcpy(pos, pos_stack[i], sizeof(Mtx)); memcpy(vec, vec_stack[i], sizeof(Mtx)); }
        clip_dirty = 1;
        break;
    case 0x15: ident(m); load(m); break;
    case 0x16: read_mtx(m, 4, 4, p); load(m); break;
    case 0x17: read_mtx(m, 4, 3, p); load(m); break;
    case 0x18: read_mtx(m, 4, 4, p); apply(m, 1); break;
    case 0x19: read_mtx(m, 4, 3, p); apply(m, 1); break;
    case 0x1A: read_mtx(m, 3, 3, p); apply(m, 1); break;
    case 0x1B:
        if (mtx_mode == 1 || mtx_mode == 2) {   /* scale: S * pos scales its first three rows */
            float sc[3] = { fx12(p[0]), fx12(p[1]), fx12(p[2]) };
            for (int i = 0; i < 3; i++) for (int j = 0; j < 4; j++) pos[i][j] *= sc[i];
            clip_dirty = 1;
        } else { ident(m); m[0][0] = fx12(p[0]); m[1][1] = fx12(p[1]); m[2][2] = fx12(p[2]); apply(m, 0); }
        break;
    case 0x1C:
        if (mtx_mode == 1 || mtx_mode == 2) {   /* translate: row 3 += t * rows 0-2 (the vector matrix
                                                     only uses its 3x3 part, which does not change) */
            float t[3] = { fx12(p[0]), fx12(p[1]), fx12(p[2]) };
            for (int j = 0; j < 4; j++) pos[3][j] += t[0] * pos[0][j] + t[1] * pos[1][j] + t[2] * pos[2][j];
            if (mtx_mode == 2) for (int j = 0; j < 4; j++) vec[3][j] += t[0] * vec[0][j] + t[1] * vec[1][j] + t[2] * vec[2][j];
            clip_dirty = 1;
        } else { ident(m); m[3][0] = fx12(p[0]); m[3][1] = fx12(p[1]); m[3][2] = fx12(p[2]); apply(m, 1); }
        break;
    case 0x20: vcol[0] = c5(p[0], 0); vcol[1] = c5(p[0], 5); vcol[2] = c5(p[0], 10); break;
    case 0x21: {
        float nx = ((int32_t)(p[0] << 22) >> 22) / 512.0f, ny = ((int32_t)(p[0] << 12) >> 22) / 512.0f;
        float nz = ((int32_t)(p[0] << 2) >> 22) / 512.0f;
        if ((tex_param >> 30) == 2) {
            s_cur = s_raw + (nx * tex[0][0] + ny * tex[1][0] + nz * tex[2][0]) * 16.0f;
            t_cur = t_raw + (nx * tex[0][1] + ny * tex[1][1] + nz * tex[2][1]) * 16.0f;
        }
        do_light(nx, ny, nz);
        break;
    }
    case 0x22: {
        s_raw = (int16_t)(p[0] & 0xFFFF) / 16.0f;
        t_raw = (int16_t)(p[0] >> 16) / 16.0f;
        if ((tex_param >> 30) == 1) {   /* texcoord source: (s, t, 1/16, 1/16) * texture matrix */
            float s = s_raw, t = t_raw;
            s_cur = s * tex[0][0] + t * tex[1][0] + tex[2][0] / 16.0f + tex[3][0] / 16.0f;
            t_cur = s * tex[0][1] + t * tex[1][1] + tex[2][1] / 16.0f + tex[3][1] / 16.0f;
        } else { s_cur = s_raw; t_cur = t_raw; }
        break;
    }
    case 0x23: vertex((int16_t)p[0], (int16_t)(p[0] >> 16), (int16_t)p[1]); break;
    case 0x24: vertex((int16_t)((p[0] & 0x3FF) << 6), (int16_t)(((p[0] >> 10) & 0x3FF) << 6), (int16_t)(((p[0] >> 20) & 0x3FF) << 6)); break;
    case 0x25: vertex((int16_t)p[0], (int16_t)(p[0] >> 16), last_v[2]); break;
    case 0x26: vertex((int16_t)p[0], last_v[1], (int16_t)(p[0] >> 16)); break;
    case 0x27: vertex(last_v[0], (int16_t)p[0], (int16_t)(p[0] >> 16)); break;
    case 0x28: vertex((int16_t)(last_v[0] + ((int16_t)((p[0] & 0x3FF) << 6) >> 6)),
                      (int16_t)(last_v[1] + ((int16_t)(((p[0] >> 10) & 0x3FF) << 6) >> 6)),
                      (int16_t)(last_v[2] + ((int16_t)(((p[0] >> 20) & 0x3FF) << 6) >> 6))); break;
    case 0x29: poly_attr_pending = p[0]; break;
    case 0x2A: tex_param = p[0]; break;
    case 0x2B: pltt_base = p[0] & 0x1FFF; break;
    case 0x30:
        dif[0] = c5(p[0], 0); dif[1] = c5(p[0], 5); dif[2] = c5(p[0], 10);
        amb[0] = c5(p[0], 16); amb[1] = c5(p[0], 21); amb[2] = c5(p[0], 26);
        vcol_from_dif = (p[0] >> 15) & 1;
        lit_dirty = 1;
        if (vcol_from_dif) { vcol[0] = dif[0]; vcol[1] = dif[1]; vcol[2] = dif[2]; }
        break;
    case 0x31:
        spe[0] = c5(p[0], 0); spe[1] = c5(p[0], 5); spe[2] = c5(p[0], 10);
        emi[0] = c5(p[0], 16); emi[1] = c5(p[0], 21); emi[2] = c5(p[0], 26);
        lit_dirty = 1;
        break;
    case 0x32: {
        int l = p[0] >> 30;
        float lx = ((int32_t)(p[0] << 22) >> 22) / 512.0f, ly = ((int32_t)(p[0] << 12) >> 22) / 512.0f;
        float lz = ((int32_t)(p[0] << 2) >> 22) / 512.0f;
        for (int i = 0; i < 3; i++) light_vec[l][i] = lx * vec[0][i] + ly * vec[1][i] + lz * vec[2][i];
        float hx = light_vec[l][0], hy = light_vec[l][1], hz = light_vec[l][2] - 1;
        float hl = sqrtf(hx * hx + hy * hy + hz * hz);
        hl = hl > 0 ? 1.0f / hl : 0;
        light_half[l][0] = hx * hl; light_half[l][1] = hy * hl; light_half[l][2] = hz * hl;
        break;
    }
    case 0x33: { int l = p[0] >> 30; light_col[l][0] = c5(p[0], 0); light_col[l][1] = c5(p[0], 5); light_col[l][2] = c5(p[0], 10); lit_dirty = 1; break; }
    case 0x40: prim = p[0] & 3; prim_count = 0; odd = 0; poly_attr = poly_attr_pending; break;
    case 0x41: break;
    case 0x50: gx_frames[building].swap_flags = p[0]; swap_pending = 1; break;
    case 0x60: gx_frames[building].viewport = p[0]; break;
    case 0x70: NDS_IO32(0x600) |= 2; break;   /* BOX_TEST: "inside" */
    case 0x71: {                              /* POS_TEST: clip-space result */
        update_clip();
        float fx = (int16_t)p[0] / 4096.0f, fy = (int16_t)(p[0] >> 16) / 4096.0f, fz = (int16_t)p[1] / 4096.0f;
        for (int j = 0; j < 4; j++)
            NDS_IO32(0x620 + j * 4) = (uint32_t)(int32_t)((fx * clip[0][j] + fy * clip[1][j] + fz * clip[2][j] + clip[3][j]) * 4096.0f);
        break;
    }
    case 0x72: {
        float nx = ((int32_t)(p[0] << 22) >> 22) / 512.0f, ny = ((int32_t)(p[0] << 12) >> 22) / 512.0f;
        float nz = ((int32_t)(p[0] << 2) >> 22) / 512.0f;
        for (int j = 0; j < 3; j++)
            NDS_IO16(0x630 + j * 2) = (uint16_t)(int16_t)((nx * vec[0][j] + ny * vec[1][j] + nz * vec[2][j]) * 4096.0f);
        break;
    }
    }
}

static void init_once(void) {
    static int done;
    if (done) return;
    done = 1;
    for (int i = 0; i < 256; i++) cmd_valid[i] = 0;
    for (int c = 0x10; c <= 0x1C; c++) cmd_valid[c] = 1;
    for (int c = 0x20; c <= 0x2B; c++) cmd_valid[c] = 1;
    for (int c = 0x30; c <= 0x34; c++) cmd_valid[c] = 1;
    cmd_valid[0x40] = cmd_valid[0x41] = cmd_valid[0x50] = cmd_valid[0x60] = 1;
    cmd_valid[0x70] = cmd_valid[0x71] = cmd_valid[0x72] = 1;
    ident(proj); ident(pos); ident(vec); ident(tex);
}

/* Commands with all their parameters collected run here. */
static void feed(uint32_t cmd, uint32_t v, int has_value) {
    if (cur_cmd != cmd || nparam == 0) { cur_cmd = cmd; nparam = 0; }
    if (has_value) param[nparam++] = v;
    if (nparam >= cmd_params[cmd]) {
        execute(cmd, param);
        nparam = 0;
    }
}

void gx_port_write(uint32_t cmd, uint32_t v) {
    init_once();
    if (!cmd_valid[cmd & 0xFF]) return;
    feed(cmd, v, cmd_params[cmd] != 0);
}

/* Packed FIFO: a word of up to four command bytes, then their parameters in order. */
static void run_zero_param(void) {
    while (pend_i < npending && cmd_params[pending[pend_i]] == 0) {
        execute(pending[pend_i], param);
        pend_i++;
    }
}

void gx_fifo_write(uint32_t word) {
    if (__builtin_expect(!cmd_valid[0x23], 0)) init_once();
    if (pend_i >= npending) {   /* expecting a command word */
        npending = 0; pend_i = 0; nparam = 0;
        for (int i = 0; i < 4; i++) {
            uint32_t c = (word >> (i * 8)) & 0xFF;
            if (c && cmd_valid[c]) pending[npending++] = c;
        }
        run_zero_param();
        return;
    }
    uint32_t cmd = pending[pend_i];
    param[nparam++] = word;
    if (nparam >= cmd_params[cmd]) {
        execute(cmd, param);
        nparam = 0;
        pend_i++;
        run_zero_param();
    }
}

void gx_vblank(void) {
    if (!swap_pending) return;
    swap_pending = 0;
    gx_shown = building;
    building ^= 1;
    gx_frames[building].count = 0;
    gx_frames[building].nvert = 0;
    gx_frames[building].viewport = gx_frames[gx_shown].viewport;
}

uint32_t gx_read(uint32_t off) {
    update_clip();
    if (off >= 0x640 && off < 0x680) {   /* CLIPMTX_RESULT */
        int i = (off - 0x640) / 4;
        return (uint32_t)(int32_t)(clip[i / 4][i % 4] * 4096.0f);
    }
    if (off >= 0x680 && off < 0x6A4) {   /* VECMTX_RESULT (3x3) */
        int i = (off - 0x680) / 4;
        return (uint32_t)(int32_t)(vec[i / 3][i % 3] * 4096.0f);
    }
    if (off == 0x604) return (uint32_t)gx_frames[building].count;   /* RAM_COUNT: polygons */
    return NDS_IO32(off & ~3u);
}
