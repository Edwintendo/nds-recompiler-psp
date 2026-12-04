#ifndef NDS_GPU_H
#define NDS_GPU_H
#include <stdint.h>

/* Last rendered frame of both screens, top then bottom: BGR555 with bit 15 set. */
extern uint16_t gpu_screens[2][256 * 192];
#define gpu_top    (gpu_screens[0])
#define gpu_bottom (gpu_screens[1])

static inline uint32_t gpu_rgb888(uint16_t c) {   /* 0x00RRGGBB */
    uint32_t r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return ((r << 3 | r >> 2) << 16) | ((g << 3 | g >> 2) << 8) | (b << 3 | b >> 2);
}

void gpu2d_render(void);
void gpu2d_render_mask(int engines);   /* bit 0 = engine A, bit 1 = engine B */

/* Split rendering for a GPU that draws the 3D layer itself (PSP): when gpu2d_over is set,
 * the screen with 3D gets only the layers behind the 3D layer, gpu2d_over (256x192,
 * bit 15 = opaque) the ones in front, and the master brightness of that engine is left
 * in gpu2d_over_mb. gpu2d_over_screen says which screen that was (0 top, 1 bottom,
 * -1 no 3D this frame). */
extern uint16_t *gpu2d_over;
extern uint16_t gpu2d_over_mb;
extern int gpu2d_over_screen;

#endif
