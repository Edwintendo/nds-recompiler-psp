/* PSP entry point: loads nds_image.bin from the EBOOT's folder and boots the game. */
#include <pspkernel.h>
#include <pspdebug.h>
#include <psppower.h>
#include "../core/hle.h"
#include "../plat.h"

PSP_MODULE_INFO("NDSRC", 0, 0, 1);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
/* translated calls nest like the guest's calls: give the C stack room */
PSP_MAIN_THREAD_STACK_SIZE_KB(1024);
/* leave room for the coroutine threads stacks (one per guest thread) */
PSP_HEAP_SIZE_KB(10240);   /* a negative size leaves only ~512 KB for thread stacks */

int hle_load_image(const char *path, uint32_t *entry);
void hle_boot(NdsCtx *ctx, uint32_t entry);

static int exit_cb(int a, int b, void *c) { (void)a; (void)b; (void)c; sceKernelExitGame(); return 0; }
static int cb_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    int cb = sceKernelCreateCallback("exit", exit_cb, NULL);
    sceKernelRegisterExitCallback(cb);
    sceKernelSleepThreadCB();
    return 0;
}

void plat_audio_start(void);
static NdsCtx ctx;

int main(void) {
    int th = sceKernelCreateThread("cb", cb_thread, 0x11, 0xFA0, 0, 0);
    if (th >= 0) sceKernelStartThread(th, 0, 0);
    scePowerSetClockFrequency(333, 333, 166);   /* homebrew starts at 222 MHz */
    pspDebugScreenInit();
    plat_log("NDSRC: %u KB free\n", (unsigned)(sceKernelMaxFreeMemSize() >> 10));
    uint32_t entry;
    nds_mem_init();
    if (hle_load_image("nds_image.bin", &entry)) plat_exit(1);
    if (hle_rom_open("game.nds")) plat_exit(1);
    hle_card_set_save_path("save.bin");
    plat_audio_start();
    hle_boot(&ctx, entry);
    plat_exit(0);
    return 0;
}
