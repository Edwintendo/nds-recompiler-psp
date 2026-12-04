/*
 * Card backup memory (EEPROM / FLASH / FRAM saves) without the ARM7.
 *
 * NitroSDK's CARDi_Request(common, request, retry) posts the request number to the ARM7
 * over PXI (tag FS; CARD_REQ_INIT also sends the address of the command block) and sleeps
 * until the ARM7 answers with the error bit set. pxi.c plays the ARM7: it runs the
 * request here, against a save file. Older packs hook CARDi_Request itself instead. CARDiCommon starts with a pointer to the
 * command block: +0x00 result, +0x0C src, +0x10 dest, +0x14 len.
 * Reads: src = backup offset, dest = memory. Writes: src = memory, dest = backup offset.
 */
#include "hle.h"
#include "../plat.h"
#include <stdio.h>
#include <string.h>

#define BACKUP_MAX (512u * 1024u)

enum {
    REQ_INIT, REQ_ACK, REQ_IDENTIFY, REQ_READ_ID, REQ_READ_ROM, REQ_WRITE_ROM,
    REQ_READ_BACKUP, REQ_WRITE_BACKUP, REQ_PROGRAM_BACKUP, REQ_VERIFY_BACKUP,
    REQ_ERASE_PAGE_BACKUP, REQ_ERASE_SECTOR_BACKUP, REQ_ERASE_CHIP_BACKUP,
    REQ_READ_STATUS, REQ_WRITE_STATUS
};
enum { RESULT_SUCCESS = 0, RESULT_FAILURE = 1, RESULT_UNSUPPORTED = 3 };

static uint8_t backup[BACKUP_MAX];
static const char *save_path;
static int loaded;

void hle_card_set_save_path(const char *path) { save_path = path; }

static void load(void) {
    if (loaded) return;
    loaded = 1;
    memset(backup, 0xFF, sizeof backup);
    FILE *f = save_path ? fopen(save_path, "rb") : NULL;
    if (f) {
        size_t n = fread(backup, 1, sizeof backup, f);
        fclose(f);
        plat_log("ndsrc: save %s loaded (%u bytes)\n", save_path, (unsigned)n);
    }
}

static void flush(uint32_t off, uint32_t len) {
    if (!save_path) return;
    FILE *f = fopen(save_path, "r+b");
    if (!f) {
        f = fopen(save_path, "wb");          /* first write: create the whole file */
        if (!f) return;
        fwrite(backup, 1, sizeof backup, f);
        fclose(f);
        return;
    }
    fseek(f, (long)off, SEEK_SET);
    fwrite(backup + off, 1, len, f);
    fclose(f);
}

static int in_range(uint32_t off, uint32_t len) {
    return off <= BACKUP_MAX && len <= BACKUP_MAX - off;
}

/* Runs one backup request on the command block `cmd` (CARDiCommandArg) and stores the
 * result in it; used by both the PXI path and the CARDi_Request hook. */
uint32_t hle_card_execute(uint32_t cmd, uint32_t req) {
    uint32_t src = rt_r32(cmd + 0x0C), dst = rt_r32(cmd + 0x10), len = rt_r32(cmd + 0x14);
    uint32_t result = RESULT_SUCCESS;
    load();
    switch (req) {
    case REQ_INIT: case REQ_ACK: case REQ_IDENTIFY: case REQ_READ_ID:
    case REQ_READ_STATUS: case REQ_WRITE_STATUS:
        break;
    case REQ_READ_BACKUP:
        if (!in_range(src, len)) { result = RESULT_FAILURE; break; }
        for (uint32_t i = 0; i < len; i++) rt_w8(dst + i, backup[src + i]);
        break;
    case REQ_WRITE_BACKUP: case REQ_PROGRAM_BACKUP:
        if (!in_range(dst, len)) { result = RESULT_FAILURE; break; }
        for (uint32_t i = 0; i < len; i++) backup[dst + i] = (uint8_t)rt_r8(src + i);
        flush(dst, len);
        break;
    case REQ_VERIFY_BACKUP:
        if (!in_range(dst, len)) { result = RESULT_FAILURE; break; }
        for (uint32_t i = 0; i < len; i++)
            if (backup[dst + i] != (uint8_t)rt_r8(src + i)) { result = RESULT_FAILURE; break; }
        break;
    case REQ_ERASE_PAGE_BACKUP: case REQ_ERASE_SECTOR_BACKUP:
        if (!in_range(dst, len)) { result = RESULT_FAILURE; break; }
        memset(backup + dst, 0xFF, len);
        flush(dst, len);
        break;
    case REQ_ERASE_CHIP_BACKUP:
        memset(backup, 0xFF, sizeof backup);
        flush(0, sizeof backup);
        break;
    default:
        plat_log("ndsrc: card request %u not supported\n", req);
        result = RESULT_UNSUPPORTED;
    }
    rt_w32(cmd, result);
    return result;
}

/* Hook form (packs that replace CARDi_Request(common, request, retry) directly). */
void hle_card_request(NdsCtx *ctx) {
    uint32_t common = ctx->r[0], req = ctx->r[1];
    rt_w32(common + 0x114, rt_r32(common + 0x114) | 2u);   /* CARD_STAT_INIT */
    ctx->r[0] = hle_card_execute(rt_r32(common), req) == RESULT_SUCCESS;
}
