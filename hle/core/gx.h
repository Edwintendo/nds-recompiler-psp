#ifndef NDS_GX_H
#define NDS_GX_H
#include <stdint.h>

/* One vertex after the geometry engine: clip-space position, colour, texture coords. */
typedef struct {
    float x, y, z, w;
    float r, g, b;            /* 0..31 */
    float s, t;               /* texels */
} GxVertex;

typedef struct {
    uint16_t first;           /* index of the first vertex in the frame's pool */
    uint16_t n;               /* vertices after clipping: up to 4 + 6 planes */
    uint32_t attr;            /* POLYGON_ATTR */
    uint32_t tex;             /* TEXIMAGE_PARAM */
    uint32_t pltt;            /* PLTT_BASE */
    int translucent;
} GxPoly;

#define GX_MAX_POLYS 2048
#define GX_MAX_VERTS 8192        /* clipped vertices per frame (the DS keeps 6144) */

typedef struct {
    GxPoly poly[GX_MAX_POLYS];
    GxVertex vert[GX_MAX_VERTS];
    int count, nvert;
    uint32_t viewport;        /* x1 | y1<<8 | x2<<16 | y2<<24 */
    uint32_t swap_flags;      /* SWAP_BUFFERS parameter */
} GxFrame;

extern GxFrame gx_frames[2];
extern int gx_shown;          /* index of the last completed frame */

void gx_fifo_write(uint32_t word);              /* 0x04000400-0x0400043F */
void gx_port_write(uint32_t cmd, uint32_t v);   /* 0x04000440-0x040005FF */
uint32_t gx_read(uint32_t off);                 /* 0x04000600-0x040006A3 (results) */
void gx_vblank(void);                           /* buffers swap at VBlank */

/* Software rasteriser (PC / reference): RGB555 + alpha (bits 16-20) per pixel, 0 = empty */
extern uint32_t *gpu3d_out;            /* NULL until gpu3d_render runs */
uint32_t gpu3d_texel(uint32_t texparam, uint32_t pltt, int s, int t);   /* RGB555 | alpha 0-31 << 16 */
void gpu3d_render(void);

#endif
