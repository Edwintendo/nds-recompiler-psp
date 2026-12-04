/*
 * IPC FIFO between the ARM9 and an HLE ARM7.
 *
 * Registers: 0x04000184 IPCFIFOCNT, 0x04000188 IPCFIFOSEND, 0x04100000 IPCFIFORECV.
 * NitroSDK's PXI layer sends 32-bit words: bits 0-4 tag, bit 5 error, bits 6-31 data.
 * Words sent by the ARM9 are handed straight to arm7_receive(); replies go into the
 * ARM9's receive queue and raise IRQ 18 (receive FIFO not empty) when enabled.
 */
#include "hle.h"
#include "../../runtime/nds_io.h"
#include "../plat.h"
#include <stdlib.h>

#define QLEN 16
#define CNT_SEND_EMPTY   (1u << 0)
#define CNT_SEND_FULL    (1u << 1)
#define CNT_SEND_IRQ     (1u << 2)
#define CNT_SEND_CLEAR   (1u << 3)
#define CNT_RECV_EMPTY   (1u << 8)
#define CNT_RECV_FULL    (1u << 9)
#define CNT_RECV_IRQ     (1u << 10)
#define CNT_ERROR        (1u << 14)
#define CNT_ENABLE       (1u << 15)
#define IRQ_IPC_RECV     (1u << 18)
#define IRQ_IPC_SEND     (1u << 17)

enum { TAG_SOUND = 7 };

static uint32_t q[QLEN], qhead, qcount, last_word;
static uint32_t cnt_ctl = 0;   /* writable bits: send IRQ, recv IRQ, enable */
static uint32_t error;

static void reply(uint32_t word) {
    if (qcount == QLEN) { error = 1; return; }
    q[(qhead + qcount) % QLEN] = word;
    qcount++;
    if (cnt_ctl & CNT_RECV_IRQ) hle_irq_raise(IRQ_IPC_RECV);
}

/*
 * Sound driver (NitroSDK SND, ARM7 side): the ARM9 posts linked lists of 0x18-byte
 * commands { next, id, arg[4] }. Command 29 (SHARED_WORK) gives the address of
 * SNDSharedWork, whose first word counts the lists the ARM7 has finished; the ARM9
 * waits on it. Each command is handed to the driver HLE in snd.c.
 */
#include "snd.h"
#define SND_CMD_SHARED_WORK 29
static uint32_t snd_shared;

static void snd_command_list(uint32_t list) {
    static int trace = -1;
    if (trace < 0) trace = getenv("NDSRC_TRACE_SND") != NULL;
    for (uint32_t c = list, k = 0; c && k < 1024; c = rt_r32(c), k++) {
        uint32_t id = rt_r32(c + 4);
        if (trace)
            plat_log("snd cmd %08x id %u args %08x %08x %08x %08x\n", c, id, rt_r32(c + 8),
                     rt_r32(c + 12), rt_r32(c + 16), rt_r32(c + 20));
        if (id == SND_CMD_SHARED_WORK) snd_shared = rt_r32(c + 8);
        snd_command(id, rt_r32(c + 8), rt_r32(c + 12), rt_r32(c + 16), rt_r32(c + 20));
    }
    if (snd_shared) rt_w32(snd_shared, rt_r32(snd_shared) + 1);   /* finishCommandTag */
}

/* The ARM7 side. Unknown tags are logged once and left unanswered. */
static void arm7_receive(uint32_t word) {
    uint32_t tag = word & 31;
    switch (tag) {
    case TAG_SOUND:
        snd_command_list(word >> 6);
        break;
    default: {
        static uint32_t seen;
        if (!(seen & (1u << tag))) {
            seen |= 1u << tag;
            plat_log("ndsrc: PXI tag %u from the ARM9 not handled (word %08x)\n", tag, word);
        }
    }
    }
}

uint32_t hle_pxi_read_cnt(void) {
    uint32_t v = cnt_ctl | CNT_SEND_EMPTY;
    if (qcount == 0) v |= CNT_RECV_EMPTY;
    if (qcount == QLEN) v |= CNT_RECV_FULL;
    if (error) v |= CNT_ERROR;
    return v;
}

void hle_pxi_write_cnt(uint32_t v) {
    uint32_t was = cnt_ctl;
    cnt_ctl = v & (CNT_SEND_IRQ | CNT_RECV_IRQ | CNT_ENABLE);
    if (v & CNT_ERROR) error = 0;
    if ((cnt_ctl & CNT_RECV_IRQ) && !(was & CNT_RECV_IRQ) && qcount) hle_irq_raise(IRQ_IPC_RECV);
    if ((cnt_ctl & CNT_SEND_IRQ) && !(was & CNT_SEND_IRQ)) hle_irq_raise(IRQ_IPC_SEND);
}

void hle_pxi_send(uint32_t word) {
    if (!(cnt_ctl & CNT_ENABLE)) return;
    arm7_receive(word);
}

uint32_t hle_pxi_recv(void) {
    if (!(cnt_ctl & CNT_ENABLE)) return last_word;
    if (qcount == 0) { error = 1; return last_word; }
    last_word = q[qhead];
    qhead = (qhead + 1) % QLEN;
    qcount--;
    return last_word;
}
