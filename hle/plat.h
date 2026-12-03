/* Platform interface: implemented by hle/host (PC) and hle/psp (PSP). */
#ifndef NDS_PLAT_H
#define NDS_PLAT_H
#include <stdint.h>

void plat_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
__attribute__((noreturn)) void plat_exit(int code);
/* Blocks until the next frame (real time on the PSP, instant on the PC). */
void plat_wait_vblank(void);
uint64_t plat_frame_count(void);

#endif
