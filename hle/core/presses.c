/* Scripted input for testing: "frame:mask[:frames],..." (default 6 frames). Masks use
 * "frame:@x,y[:frames]" touches the bottom screen at pixel (x, y). Key masks use
 * plat_keys bits: A=0x1 B=0x2 SELECT=0x4 START=0x8 RIGHT=0x10 LEFT=0x20 UP=0x40
 * DOWN=0x80 R=0x100 L=0x200 X=0x400 Y=0x800.
 * The PC reads it from NDSRC_PRESS, the PSP from press.txt next to the EBOOT. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "presses.h"

static int n;
static struct { unsigned long at, mask, len; int touch, x, y; } ev[256];

void presses_parse(const char *e) {
    n = 0;
    while (e && *e && n < 256) {
        unsigned long at = 0, mask = 0, len = 6;
        int used = 0;
        while (*e == ' ' || *e == '\n' || *e == '\r' || *e == ',') e++;
        int tx = 0, ty = 0, touch = 0;
        if (sscanf(e, "%lu:@%d,%d%n", &at, &tx, &ty, &used) == 3) touch = 1;   /* touch at x,y */
        else if (sscanf(e, "%lu:%li%n", &at, (long *)&mask, &used) < 2) break;
        e += used;
        if (*e == ':') { e++; len = strtoul(e, (char **)&e, 10); }
        ev[n].at = at; ev[n].mask = touch ? 0 : mask; ev[n].len = len;
        ev[n].touch = touch; ev[n].x = tx; ev[n].y = ty; n++;
    }
}

uint32_t presses_at(uint64_t frame) {
    uint32_t k = 0;
    for (int i = 0; i < n; i++)
        if (frame >= ev[i].at && frame < ev[i].at + ev[i].len) k |= (uint32_t)ev[i].mask;
    return k;
}

int presses_touch(uint64_t frame, int *x, int *y) {
    for (int i = 0; i < n; i++)
        if (ev[i].touch && frame >= ev[i].at && frame < ev[i].at + ev[i].len) { *x = ev[i].x; *y = ev[i].y; return 1; }
    return 0;
}
