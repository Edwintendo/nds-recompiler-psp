/*
 * Card backup memory (EEPROM / FLASH / FRAM saves) without the ARM7.
 *
 * NitroSDK's CARDi_Request(common, request, retry) normally posts a command to the
 * ARM7 over PXI and sleeps until it answers. It is replaced by this function, which
 * runs the command against a save file. CARDiCommon starts with a pointer to the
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

void hle_card_request(NdsCtx *ctx) {
    uint32_t common = ctx->r[0], req = ctx->r[1];
    uint32_t cmd = rt_r32(common);
    uint32_t src = rt_r32(cmd + 0x0C), dst = rt_r32(cmd + 0x10), len = rt_r32(cmd + 0x14);
    uint32_t result = RESULT_SUCCESS;
    load();
    rt_w32(common + 0x114, rt_r32(common + 0x114) | 2u);   /* CARD_STAT_INIT */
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
    ctx->r[0] = result == RESULT_SUCCESS;
}
