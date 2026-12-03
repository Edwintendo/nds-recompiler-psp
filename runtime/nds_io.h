#ifndef NDS_IO_H
#define NDS_IO_H
#include <stdint.h>

/* ARM9 I/O registers 0x04000000-0x04FFFFFF (hle/core/io.c) */
uint32_t nds_io_read(uint32_t a, int size);
void     nds_io_write(uint32_t a, uint32_t v, int size);

/* register file shared with other HLE modules (byte offset from 0x04000000) */
#define NDS_IO_SIZE 0x2000u
extern uint8_t nds_io[NDS_IO_SIZE];

#define NDS_IO16(off) (*(uint16_t *)(nds_io + (off)))
#define NDS_IO32(off) (*(uint32_t *)(nds_io + (off)))

#define REG_DISPSTAT 0x004
#define REG_VCOUNT   0x006
#define REG_IPCSYNC  0x180
#define REG_IME      0x208
#define REG_IE       0x210
#define REG_IF       0x214
#define REG_DIVCNT   0x280
#define REG_SQRTCNT  0x2B0

#define IRQ_VBLANK   (1u << 0)

#endif
