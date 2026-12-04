#ifndef NDS_GPU_H
#define NDS_GPU_H
#include <stdint.h>

/* Last rendered frame of each screen, 0x00RRGGBB. */
extern uint32_t gpu_top[256 * 192], gpu_bottom[256 * 192];

void gpu2d_render(void);

#endif
