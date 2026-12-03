/*
 * Access to the user's own ROM file at run time (file system reads, header) and the
 * shared main-RAM area the BIOS / ARM7 fill in before the ARM9 game starts.
 */
#include "hle.h"
#include "../plat.h"
#include <stdio.h>
#include <string.h>

static FILE *rom;

int hle_rom_open(const char *path) {
    rom = fopen(path, "rb");
    if (!rom) { plat_log("ndsrc: cannot open ROM %s\n", path); return -1; }
    return 0;
}

int hle_rom_read(uint32_t off, void *dst, uint32_t len) {
    if (!rom || fseek(rom, (long)off, SEEK_SET)) return -1;
    return fread(dst, 1, len, rom) == len ? 0 : -1;
}

/* Copies len bytes of the ROM to guest memory. */
int hle_rom_to_guest(uint32_t off, uint32_t dst, uint32_t len) {
    uint8_t buf[4096];
    while (len) {
        uint32_t n = len < sizeof buf ? len : sizeof buf;
        if (hle_rom_read(off, buf, n)) return -1;
        uint8_t *p = nds_mem_ptr(dst, n);
        if (p) memcpy(p, buf, n);
        else for (uint32_t i = 0; i < n; i++) rt_w8(dst + i, buf[i]);
        off += n; dst += n; len -= n;
    }
    return 0;
}

/* Shared work area at the end of main RAM (0x027FF000-0x027FFFFF), as left by the
 * BIOS and the ARM7 at boot. */
void hle_shared_init(void) {
    uint8_t hdr[0x170];
    if (rom && !hle_rom_read(0, hdr, sizeof hdr)) {
        for (uint32_t i = 0; i < sizeof hdr; i++) rt_w8(0x027FFE00u + i, hdr[i]);
    }
    const uint32_t chip_id = 0x00001FC2u;   /* a 32 MB mask ROM */
    rt_w32(0x027FF800u, chip_id);
    rt_w32(0x027FF804u, chip_id);
    rt_w32(0x027FFC00u, chip_id);
    rt_w32(0x027FFC04u, chip_id);
    rt_w16(0x027FFC10u, 0x5835);            /* boot indicator */
    rt_w16(0x027FFC40u, 1);                 /* booted from a card */
    /* firmware user settings (0x027FFC80, 0x70 bytes) */
    const uint32_t us = 0x027FFC80u;
    for (uint32_t i = 0; i < 0x70; i++) rt_w8(us + i, 0);
    rt_w16(us + 0x00, 5);                          /* version */
    rt_w8(us + 0x02, 11);                          /* favourite colour */
    rt_w8(us + 0x03, 1); rt_w8(us + 0x04, 1);      /* birthday */
    static const char nick[] = "NDSRC";
    for (uint32_t i = 0; nick[i]; i++) rt_w16(us + 0x06 + i * 2, (uint8_t)nick[i]);
    rt_w16(us + 0x1A, sizeof nick - 1);
    /* touch screen calibration: two reference points, ADC value -> pixel */
    rt_w16(us + 0x58, 0x02DF); rt_w16(us + 0x5A, 0x032C); rt_w8(us + 0x5C, 0x20); rt_w8(us + 0x5D, 0x20);
    rt_w16(us + 0x5E, 0x0D3B); rt_w16(us + 0x60, 0x0CE7); rt_w8(us + 0x62, 0xE0); rt_w8(us + 0x63, 0xA0);
    rt_w16(us + 0x64, 0x0001 | (3u << 3));         /* English, backlight level */
    rt_w8(us + 0x66, 26);                          /* year (2026) */

    /* PXI: the ARM7 has registered a callback for every FIFO tag */
    rt_w32(0x027FFF8Cu, 0xFFFFFFFFu);
}
