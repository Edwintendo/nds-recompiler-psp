#ifndef NDS_HLE_H
#define NDS_HLE_H
#include "../../runtime/nds_rt.h"

void hle_set_ctrl(NdsCtx *ctx, uint32_t new_ctrl);   /* CPSR control byte, swaps banked SP/LR */
void hle_halt(NdsCtx *ctx);                           /* wait for the next interrupt (one frame) */
void hle_irq_raise(uint32_t bits);                    /* set IF bits */
void hle_irq_dispatch(NdsCtx *ctx);                   /* run the game's IRQ handler if IME/IE/IF allow */
void hle_irq_poll(void);                              /* deliver a pending IRQ if the CPU would take it now */
void hle_irq_update_line(void);                       /* recompute nds_irq_line after IF/IE/IME change */
extern NdsCtx *nds_ctx;

int  hle_rom_open(const char *path);
int  hle_rom_read(uint32_t off, void *dst, uint32_t len);
int  hle_rom_to_guest(uint32_t off, uint32_t dst, uint32_t len);
void hle_shared_init(void);
void hle_card_set_save_path(const char *path);

#define NDS_MODE_IRQ 0x12u
#define NDS_MODE_SVC 0x13u
#define NDS_MODE_SYS 0x1Fu
#define NDS_CPSR_I   0x80u

#endif
