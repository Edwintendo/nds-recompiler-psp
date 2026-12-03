/* Generic hook bodies for functions whose effect does not matter in the port. */
#include "hle.h"

void hle_nop(NdsCtx *ctx) { (void)ctx; }
void hle_ret0(NdsCtx *ctx) { ctx->r[0] = 0; }
void hle_ret1(NdsCtx *ctx) { ctx->r[0] = 1; }
