#ifndef NDS_PRESSES_H
#define NDS_PRESSES_H
#include <stdint.h>
void presses_parse(const char *spec);   /* see presses.c */
uint32_t presses_at(uint64_t frame);
int presses_touch(uint64_t frame, int *x, int *y);   /* 1 if touching, pixel coords */
#endif
