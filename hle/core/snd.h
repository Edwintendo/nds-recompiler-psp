/* HLE of the NitroSDK ARM7 sound driver (snd.c). */
#ifndef NDS_SND_H
#define NDS_SND_H
#include <stdint.h>

#define SND_OUT_RATE 32000   /* the DS mixes at 32.7 kHz */

/* A command of an SND command list (ids as in the SDK's SndCommandID). */
void snd_command(uint32_t id, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3);
/* Renders `frames` stereo frames (interleaved s16) and advances the driver. */
void snd_mix(int16_t *out, int frames);

/* Provided by the platform: guards the driver state between the emulation thread
 * (commands) and whoever calls snd_mix (an audio thread on the PSP). */
void snd_lock(void);
void snd_unlock(void);

#endif
