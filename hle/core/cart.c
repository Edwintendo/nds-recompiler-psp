/*
 * Game card bus as seen by the ARM9 (KEY2 "main data" mode, the state the BIOS and
 * ARM7 leave the card in before the game starts):
 *   0x040001A0 AUXSPICNT (bit 14: IRQ on transfer end)
 *   0x040001A4 ROMCTRL   (bit 31 busy/start, bit 23 data ready, bits 24-26 block size)
 *   0x040001A8 command (8 bytes, big-endian)
 *   0x04100010 data out (32-bit reads)
 * Commands: B7 = read 0x200 bytes at address, B8 = chip ID. Data comes from the
 * user's ROM file. A DMA channel in "card" timing is run when a transfer starts.
 */
#include "hle.h"
#include "../../runtime/nds_io.h"
#include "../plat.h"
#include <string.h>

static uint8_t buf[0x4000];
static uint32_t len, pos;

void hle_dma_card_start(void);   /* dma.c */

static uint32_t block_size(uint32_t ctrl) {
    uint32_t bs = (ctrl >> 24) & 7;
    if (bs == 0) return 0;
    if (bs == 7) return 4;
    return 0x100u << bs;
}

static void finish(void) {
    NDS_IO32(0x1A4) &= ~((1u << 31) | (1u << 23));
    if (NDS_IO16(0x1A0) & (1u << 14)) hle_irq_raise(1u << 19);
}

void hle_cart_start(uint32_t ctrl) {
    const uint8_t *cmd = nds_io + 0x1A8;
    uint32_t n = block_size(ctrl);
    len = n; pos = 0;
    if (n == 0) { finish(); return; }
    if (cmd[0] == 0xB7) {
        uint32_t addr = ((uint32_t)cmd[1] << 24) | (cmd[2] << 16) | (cmd[3] << 8) | cmd[4];
        if (addr < 0x8000u) addr = 0x8000u + (addr & 0x1FFu);   /* secure area is not readable */
        for (uint32_t i = 0; i < n; i += 0x200) {
            uint32_t a = (addr & ~0x1FFu) + i, chunk = n - i < 0x200 ? n - i : 0x200;
            if (hle_rom_read(a, buf + i, chunk)) memset(buf + i, 0xFF, chunk);
        }
    } else if (cmd[0] == 0xB8) {
        for (uint32_t i = 0; i < n; i += 4) { uint32_t id = 0x00001FC2u; memcpy(buf + i, &id, 4); }
    } else {
        memset(buf, 0xFF, n);
    }
    NDS_IO32(0x1A4) |= (1u << 31) | (1u << 23);
    hle_dma_card_start();
}

uint32_t hle_cart_read_data(void) {
    if (pos >= len) return 0xFFFFFFFFu;
    uint32_t v;
    memcpy(&v, buf + pos, 4);
    pos += 4;
    if (pos >= len) finish();
    return v;
}

int hle_cart_busy(void) { return pos < len; }
