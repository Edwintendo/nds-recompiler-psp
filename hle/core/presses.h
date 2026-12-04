#ifndef NDS_PRESSES_H
#define NDS_PRESSES_H
#include <stdint.h>
void presses_parse(const char *spec);   /* see presses.c */
uint32_t presses_at(uint64_t frame);
#endif
