/* DS 2D engines on the PSP GE (ge2d_psp.c). */
#ifndef NDS_GE2D_PSP_H
#define NDS_GE2D_PSP_H
/* 1 if the GE path can draw engine e (0 = A, 1 = B) this frame. */
int ge2d_can_draw(int e);
/* Draws engine e into the current draw buffer at rows y0..y0+191 (1:1). */
void ge2d_draw(int e, int y0);
void ge2d_brightness(int x, int y, int w, int h, int up, int f);
void ge2d_free_caches(void);   /* memory pressure: drop the tile atlases */
#endif
