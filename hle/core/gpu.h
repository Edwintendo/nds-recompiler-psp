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

#endif
