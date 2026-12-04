/* PSP audio: a thread pulls the sound driver's output (snd.c) into a hardware channel. */
#include <pspkernel.h>
#include <pspaudio.h>
#include <stdint.h>
#include <stdio.h>
#include "../core/snd.h"
#include "../plat.h"

#define AUDIO_FRAMES 1024   /* 32 ms per buffer at 32 kHz */

static SceUID lock_sema = -1;
uint64_t snd_mix_us;   /* time spent mixing, for the speed report */
void snd_lock(void) { if (lock_sema >= 0) sceKernelWaitSema(lock_sema, 1, NULL); }
void snd_unlock(void) { if (lock_sema >= 0) sceKernelSignalSema(lock_sema, 1); }

static int audio_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    static int16_t buf[2][AUDIO_FRAMES * 2] __attribute__((aligned(64)));
    /* the hardware resamples SND_OUT_RATE (32 kHz, close to the DS's 32.7 kHz) to 44.1 kHz */
    int ch = sceAudioSRCChReserve(AUDIO_FRAMES, SND_OUT_RATE, 2);
    if (ch < 0) { plat_log("ndsrc: no audio channel (%08x)\n", ch); return 0; }
    uint64_t t0 = sceKernelGetSystemTimeWide(), produced = 0;
    for (int i = 0;; i ^= 1) {
        uint64_t m0 = sceKernelGetSystemTimeWide();
        snd_lock();
        snd_mix(buf[i], AUDIO_FRAMES);
        snd_unlock();
        snd_mix_us += sceKernelGetSystemTimeWide() - m0;
        sceAudioSRCOutputBlocking(PSP_AUDIO_VOLUME_MAX, buf[i]);
        /* Never run ahead of real time, even where the output call does not block
         * (emulators without audio): this thread must not starve the game. */
        produced += AUDIO_FRAMES;
        uint64_t due = t0 + produced * 1000000ull / SND_OUT_RATE, now = sceKernelGetSystemTimeWide();
        if (now + 50000 < due) sceKernelDelayThread((SceUInt)(due - now - 50000));
    }
    return 0;
}

void plat_audio_start(void) {
    FILE *f = fopen("noaudio.txt", "rb");   /* testing aid: run without the audio thread */
    if (f) { fclose(f); return; }
    lock_sema = sceKernelCreateSema("ndssnd", 0, 1, 1, NULL);
    /* higher priority than the game threads so the buffer never runs dry */
    SceUID th = sceKernelCreateThread("ndsaudio", audio_thread, 0x12, 0x10000, PSP_THREAD_ATTR_USER, NULL);
    if (th >= 0) sceKernelStartThread(th, 0, NULL);
}
