/* DS 3D drawn by the PSP GE (ge3d_psp.c). */
#ifndef NDS_GE3D_PSP_H
#define NDS_GE3D_PSP_H
/* Draws the shown GX frame into the PSP screen rectangle that holds the DS screen. */
void ge3d_draw(int x, int y, int w, int h);
void ge3d_free_caches(void);   /* memory pressure: drop the converted textures */
#endif
