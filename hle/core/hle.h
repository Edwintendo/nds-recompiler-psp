#ifndef NDS_HLE_H
#define NDS_HLE_H
#include "../../runtime/nds_rt.h"

void hle_set_ctrl(NdsCtx *ctx, uint32_t new_ctrl);   /* CPSR control byte, swaps banked SP/LR */
void hle_halt(NdsCtx *ctx);                           /* wait for the next interrupt (one frame) */
void hle_irq_raise(uint32_t bits);                    /* set IF bits */
void hle_irq_dispatch(NdsCtx *ctx);                   /* run the game's IRQ handler if IME/IE/IF allow */

#define NDS_MODE_IRQ 0x12u
#define NDS_MODE_SVC 0x13u
#define NDS_MODE_SYS 0x1Fu
#define NDS_CPSR_I   0x80u

#endif
