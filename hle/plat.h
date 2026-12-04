/* Platform interface: implemented by hle/host (PC) and hle/psp (PSP). */
#ifndef NDS_PLAT_H
#define NDS_PLAT_H
#include <stdint.h>

void plat_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
__attribute__((noreturn)) void plat_exit(int code);
/* Blocks until the next frame (real time on the PSP, instant on the PC). */
void plat_wait_vblank(void);
/* Called at every VBlank before the wait: the platform renders / shows the frame if it wants. */
void plat_frame_ready(void);
/* DS buttons currently held: bits 0-9 as KEYINPUT (A B Select Start Right Left Up Down R L),
 * bit 10 X, bit 11 Y. 1 = pressed. */
uint32_t plat_keys(void);
uint64_t plat_frame_count(void);
/* Touch screen: 1 while the bottom screen is touched, at pixel (x, y). */
int plat_touch(int *x, int *y);
int plat_trace_threads(void);
int plat_prof_range(unsigned long *from, unsigned long *to);   /* debug: indirect-call profile */                 /* debug: log thread switches */
void plat_debug_where(const char *tag);        /* debug: log where the caller is */

/* Coroutines: one per guest thread. Only one runs at a time; switching is explicit. */
typedef struct PlatCo PlatCo;
PlatCo *plat_co_self(void);                                   /* the boot coroutine */
PlatCo *plat_co_create(void (*fn)(void *), void *arg, uint32_t stack_bytes);
void    plat_co_switch(PlatCo *from, PlatCo *to);             /* returns when `from` is resumed */

#endif
