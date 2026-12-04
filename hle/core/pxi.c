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
#include <string.h>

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

enum { TAG_NVRAM = 4, TAG_RTC = 5, TAG_TOUCH = 6, TAG_SOUND = 7, TAG_PM = 8, TAG_MIC = 9, TAG_FS = 11, TAG_WVR = 15 };
uint32_t hle_card_execute(uint32_t cmd, uint32_t req);

/* Firmware flash (256 KB). There is no firmware image, so it starts erased; it is only
 * allocated once the game writes to it (Wi-Fi setup code repairs its settings and reads
 * them back). Not saved: the game repairs it again next boot. */
#define FW_SIZE 0x40000u
static uint8_t *fw, fw_wel;
/* header word 0x20: user settings offset / 8. Games derive the Wi-Fi settings address
 * from it (user settings - 0x400), so an erased header sends them past the chip's end. */
static uint8_t fw_header(uint32_t a) { return a == 0x20 ? 0xC0 : a == 0x21 ? 0x7F : 0xFF; }
static int fw_alloc(void) {
    if (!fw && (fw = malloc(FW_SIZE)) != NULL) {
        memset(fw, 0xFF, FW_SIZE);
        fw[0x20] = fw_header(0x20); fw[0x21] = fw_header(0x21);
    }
    return fw != NULL;
}

static uint32_t q[QLEN], qhead, qcount, last_word;
static uint32_t cnt_ctl = 0;   /* writable bits: send IRQ, recv IRQ, enable */
static uint32_t error;

/* NDSRC_TRACE_PXI: log every word between the ARM9 and our ARM7 (sound excluded) */
static int pxi_trace(void) {
    static int t = -1;
    if (t < 0) t = getenv("NDSRC_TRACE_PXI") != NULL;
    return t;
}

static void reply(uint32_t word) {
    if (pxi_trace()) plat_log("pxi arm7->9 tag %2u data %07x%s\n", word & 31, word >> 6, word & 32 ? " err" : "");
    if (qcount == QLEN) { error = 1; return; }
    q[(qhead + qcount) % QLEN] = word;
    qcount++;
    if (cnt_ctl & CNT_RECV_IRQ) hle_irq_raise(IRQ_IPC_RECV);
}

/* Reply to an SPI request (touch, NVRAM, MIC, PM) the way the ARM7's SPIi_ReturnResult
 * does: 0x03000000 | (command | 0x80) << 8 | result (pokediamond arm7 SPI_main.s). */
static void spi_reply(uint32_t tag, uint32_t cmd, uint32_t result) {
    reply(tag | (0x03000000u | ((cmd | 0x80u) & 0xFFu) << 8 | (result & 0xFFu)) << 6);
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

/* RTC: the ARM7 leaves the date and time in shared RAM, in BCD:
 * 0x027FFDE8 year (0-99) | month << 8 | day << 16 | weekday << 24
 * 0x027FFDEC hour | minute << 8 | second << 16 (24-hour clock). Taken from the host clock. */
#include <time.h>
static uint32_t bcd(int v) { return (uint32_t)(((v / 10) << 4) | (v % 10)); }
static void rtc_fill(void) {
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    if (!t) return;
    rt_w32(0x027FFDE8u, bcd(t->tm_year % 100) | bcd(t->tm_mon + 1) << 8 | bcd(t->tm_mday) << 16 | (uint32_t)t->tm_wday << 24);
    rt_w32(0x027FFDECu, bcd(t->tm_hour) | bcd(t->tm_min) << 8 | bcd(t->tm_sec) << 16);
}

/* Touch screen state as the ARM7 leaves it in shared RAM (0x027FFFAA): x in bits 0-11,
 * y in 12-23 (ADC values), bit 24 touched, bits 25-26 validity. Input: plat_touch(). */
static int tp_auto;
static void touch_sample(void) {
    int px, py;
    if (!plat_touch(&px, &py)) { rt_w16(0x027FFFAAu, 0); rt_w16(0x027FFFACu, 0); return; }
    /* pixel -> ADC, inverting the calibration written to the user settings (rom.c):
     * (32,32) <-> ADC (0x2DF,0x32C), (224,160) <-> ADC (0xD3B,0xCE7) */
    uint32_t ax = (uint32_t)(0x2DF + (px - 32) * (0xD3B - 0x2DF) / (224 - 32)) & 0xFFF;
    uint32_t ay = (uint32_t)(0x32C + (py - 32) * (0xCE7 - 0x32C) / (160 - 32)) & 0xFFF;
    uint32_t v = ax | ay << 12 | 1u << 24;            /* touched, validity 0 (ok) */
    rt_w16(0x027FFFAAu, (uint16_t)v);
    rt_w16(0x027FFFACu, (uint16_t)(v >> 16));
}

/* Once per frame: auto sampling sends one "sample ready" message (command 0x10). */
void hle_pxi_vblank(void) {
    if (!tp_auto || !(cnt_ctl & CNT_ENABLE)) return;
    touch_sample();
    reply(TAG_TOUCH | (0x10u << 8) << 6);
}

/* The ARM7 side. Unknown tags are logged once and left unanswered. */
static void arm7_receive(uint32_t word) {
    uint32_t tag = word & 31;
    switch (tag) {
    case TAG_SOUND: {
        /* NitroSDK SND sends the address of a command list (main RAM, 4-aligned; it fits
         * the 26-bit PXI data field). Other words come from games with their
         * own ARM7 sound driver (Super Princess Peach), which is not emulated. */
        uint32_t list = word >> 6;
        if ((list & 3) == 0 && list - 0x02000000u < 0x00400000u)
            snd_command_list(list);
        else if (pxi_trace())
            plat_log("pxi: tag 7 word %07x is not an SDK sound command list (custom driver?)\n", list);
        break;
    }
    case TAG_TOUCH: {   /* touch screen (SPI_tp in the SDK): bit 25 first word, bit 24 last */
        static uint32_t tp_cmd;
        uint32_t data = word >> 6;
        if (data & (1u << 25)) tp_cmd = (data >> 8) & 0x7F;
        if (!(data & (1u << 24))) break;           /* more words to come */
        switch (tp_cmd) {
        case 0: touch_sample(); break;             /* one sample, read from 0x027FFFAA */
        case 1: tp_auto = 1; break;                /* auto sampling start */
        case 2: tp_auto = 0; break;                /* auto sampling stop */
        default: break;
        }
        spi_reply(TAG_TOUCH, tp_cmd, 0);   /* result: success */
        break;
    }
    case TAG_RTC: {   /* real-time clock (RTC_internal.c / RtcCommonCallback in the SDK) */
        uint32_t cmd = (word >> 6 >> 8) & 0x7F;
        rtc_fill();
        reply(TAG_RTC | ((cmd << 8) | 0u) << 6);   /* result 0: success */
        break;
    }
    case TAG_NVRAM: {   /* firmware flash (NVRAM_AnalyzeCommand on the ARM7 side): 16-bit slots,
                          * slot number in bits 16-19, bit 25 first word, bit 24 last */
        static uint16_t slot[16];
        uint32_t data = word >> 6;
        if (data & (1u << 25)) memset(slot, 0, sizeof slot);
        slot[(data >> 16) & 15] = (uint16_t)data;
        if (!(data & (1u << 24))) break;
        uint32_t cmd = slot[0] >> 8;
        uint32_t addr = ((uint32_t)(slot[0] & 0xFF) << 16 | slot[1]) & (FW_SIZE - 1);
        {
            static int trace = -1;
            if (trace < 0) trace = getenv("NDSRC_TRACE_NVRAM") != NULL;
            if (trace) plat_log("nvram cmd %02x slots %04x %04x %04x %04x %04x %04x\n", cmd,
                                slot[0], slot[1], slot[2], slot[3], slot[4], slot[5]);
        }
        switch (cmd) {   /* argument layouts from NVRAM_AnalyzeCommand (pokediamond arm7) */
        case 0x22: case 0x2C: {   /* read status register / silicon id -> 1 byte at dst */
            uint32_t dst = (uint32_t)(slot[0] & 0xFF) << 24 | (uint32_t)slot[1] << 8 | slot[2] >> 8;
            rt_w8(dst, cmd == 0x22 ? fw_wel : 0x20);   /* status: never busy (WIP=0), WEL bit */
            break;
        }
        case 0x20: fw_wel = 2; break;   /* write enable: WEL is set until the next write */
        case 0x21: fw_wel = 0; break;
        case 0x23: case 0x24: {   /* read: address, 32-bit size, destination */
            uint32_t size = (uint32_t)slot[2] << 16 | slot[3];
            uint32_t dst = (uint32_t)slot[4] << 16 | slot[5];
            for (uint32_t i = 0; i < size && i < FW_SIZE; i++)
                { uint32_t a = (addr + i) & (FW_SIZE - 1); rt_w8(dst + i, fw ? fw[a] : fw_header(a)); }
            break;
        }
        case 0x25: case 0x26: {   /* page write / page program: address, 16-bit size, source */
            uint32_t size = slot[2];
            if (size > 0x100 - (addr & 0xFF)) size = 0x100 - (addr & 0xFF);   /* ends at the page */
            uint32_t src = (uint32_t)slot[3] << 16 | slot[4];
            if (fw_alloc())
                for (uint32_t i = 0; i < size; i++) {
                    uint32_t a = addr + i;
                    uint8_t v = rt_r8(src + i);
                    fw[a] = cmd == 0x25 ? v : (uint8_t)(fw[a] & v);
                }
            fw_wel = 0;
            break;
        }
        case 0x27: case 0x28:     /* page erase (256 bytes) / sector erase (64 KB) */
            if (fw_alloc()) {
                uint32_t n = cmd == 0x27 ? 0x100 : 0x10000;
                memset(fw + (addr & ~(n - 1)), 0xFF, n);
            }
            fw_wel = 0;
            break;
        }
        spi_reply(TAG_NVRAM, cmd, 0);
        break;
    }
    case TAG_WVR:   /* wireless driver loader (WVR): the reply echoes the command in the high
                     * half with a result in the low byte; 0 = success. There is no wireless
                     * here, but games only stop it at boot or start it for multiplayer. */
        reply(TAG_WVR | ((word >> 6) & 0xFFFF0000u) << 6);
        break;
    case TAG_PM: case TAG_MIC: {   /* power management, microphone (SPI_pm / SPI_mic in the SDK):
                                     * same framing as the touch screen */
        static uint16_t slot[2][16];
        static uint8_t pm_reg[8] = { 0x0C };   /* control: both backlights on, amp off */
        uint16_t *sl = slot[tag == TAG_PM];
        uint32_t data = word >> 6;
        if (data & (1u << 25)) memset(sl, 0, sizeof slot[0]);
        sl[(data >> 16) & 15] = (uint16_t)data;
        if (!(data & (1u << 24))) break;
        uint32_t cmd = (sl[0] >> 8) & 0x7F;
        if (tag == TAG_PM && cmd == 0x64) {           /* write register: reg, value */
            pm_reg[sl[0] & 7] = (uint8_t)sl[1];
            spi_reply(tag, cmd, 0);
        } else if (tag == TAG_PM && cmd == 0x65) {    /* read register: the reply's command is
                                                       * 0x70 + register, its result the value */
            spi_reply(tag, (sl[0] + 0x70u) & 0x7F, pm_reg[sl[0] & 7]);
        } else {
            spi_reply(tag, cmd, 0);
        }
        break;
    }
    case TAG_FS: {   /* card backup requests (CARD_request.c in the SDK) */
        static uint32_t card_cmd;
        static int want_cmd;
        uint32_t data = word >> 6;
        if (want_cmd) {                  /* second word of CARD_REQ_INIT: the command block */
            want_cmd = 0;
            card_cmd = data;
            rt_w32(card_cmd, 0);         /* CARD_RESULT_SUCCESS */
        } else if (data == 0) {          /* CARD_REQ_INIT */
            want_cmd = 1;
            break;                       /* answered once the address has arrived */
        } else if (card_cmd) {
            hle_card_execute(card_cmd, data);
        }
        reply(TAG_FS | (1u << 5));       /* error bit: "request done" for CARDi_OnFifoRecv */
        break;
    }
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
    if (pxi_trace() && (word & 31) != TAG_SOUND)
        plat_log("pxi arm9->7 tag %2u data %07x\n", word & 31, word >> 6);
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
