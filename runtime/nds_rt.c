/*
 * Runtime core: dispatch of indirect transfers, CPSR access with banked SP/LR,
 * CP15 (TCM placement, halt) and fatal-error reporting.
 */
#include "nds_rt.h"
#include "../hle/plat.h"
#include <stdlib.h>
#include <stdio.h>
#include "../hle/core/hle.h"

/* ---- dispatch ---- */
#define DCACHE_BITS 10
static struct { uint32_t guest; NdsFn fn; } dcache[1u << DCACHE_BITS];

static NdsFn search(const NdsFnEntry *t, unsigned n, uint32_t guest) {
    unsigned lo = 0, hi = n;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        uint32_t g = t[mid].guest;
        if (g == guest) return t[mid].fn;
        if (g < guest) lo = mid + 1; else hi = mid;
    }
    return NULL;
}

/* Overlay code: find the overlay currently in RAM over `guest` (several overlays share
 * address ranges). Not cached: RAM can change whenever another overlay is loaded. */
#ifdef NDS_DYN_OVERLAYS
int nds_ovl_get(unsigned index, const NdsFnEntry **table, unsigned *n);
#endif
static NdsFn overlay_lookup(uint32_t guest) {
    uint32_t a = guest & ~1u;
    for (unsigned i = 0; i < nds_overlays_n; i++) {
        const NdsOverlay *o = &nds_overlays[i];
        if (a - o->base >= o->size) continue;
        const uint8_t *p = nds_mem_ptr(o->base, NDS_OVL_SIG_BYTES);
        if (!p || nds_ovl_hash(p) != o->hash) continue;
        const NdsFnEntry *t = o->table;
        unsigned n = t ? *o->table_n : 0;
#ifdef NDS_DYN_OVERLAYS
        if (!t && nds_ovl_get(i, &t, &n)) continue;   /* code loaded on demand */
#endif
        NdsFn fn = search(t, n, guest);
        if (fn) return fn;
    }
    return NULL;
}

NdsFn rt_lookup(uint32_t guest) {
    guest = (guest & 1u) ? guest : (guest & ~3u);
    uint32_t h = (guest >> 1) & ((1u << DCACHE_BITS) - 1);
    if (dcache[h].guest == guest && dcache[h].fn) return dcache[h].fn;
    NdsFn fn = search(nds_dispatch, nds_dispatch_n, guest);
    if (fn) {
        dcache[h].guest = guest;
        dcache[h].fn = fn;
        return fn;
    }
    return overlay_lookup(guest);
}

/* Debug profile of indirect calls: NDSRC_PROF=first:last frames, dumped at the end. */
#define PROF_SLOTS 4096
static struct { uint32_t guest, count; } prof[PROF_SLOTS];
static int prof_on = -1;
static unsigned long prof_from, prof_to;

static void prof_dump(void) {
    for (int k = 0; k < 40; k++) {
        int best = -1;
        for (int i = 0; i < PROF_SLOTS; i++)
            if (prof[i].count && (best < 0 || prof[i].count > prof[best].count)) best = i;
        if (best < 0) break;
        plat_log("prof %08x %u\n", prof[best].guest, prof[best].count);
        prof[best].count = 0;
    }
}

static void prof_hit(uint32_t guest) {
    if (prof_on < 0) {
        prof_on = plat_prof_range(&prof_from, &prof_to);
        if (prof_on) atexit(prof_dump);
    }
    if (!prof_on) return;
    uint64_t f = plat_frame_count();
    if (f < prof_from || f > prof_to) return;
    uint32_t h = (guest * 2654435761u) >> 20;
    for (int i = 0; i < PROF_SLOTS; i++) {
        uint32_t k = (h + i) & (PROF_SLOTS - 1);
        if (prof[k].guest == guest || !prof[k].count) { prof[k].guest = guest; prof[k].count++; return; }
    }
}

void rt_call(NdsCtx *ctx, uint32_t target) {
    prof_hit(target);
    NdsFn fn = rt_lookup(target);
    if (!fn) {
        /* only addresses where game code can live (ITCM, main RAM): a call through a null
         * or garbage pointer is a bug elsewhere, not code to translate */
        uint32_t a = target & ~1u;
        int plausible = (a >= 0x01FF8000u && a < 0x02000000u) || (a >= 0x02000000u && a < 0x02400000u);
        FILE *sf = plausible ? fopen("seeds_found.txt", "a") : NULL;   /* read by `ndsrc build` from patches/ */
        if (sf) { fprintf(sf, "0x%08x %s\n", (unsigned)(target & ~1u), (target & 1u) ? "thumb" : "arm"); fclose(sf); }
        if (plausible)
            plat_log("ndsrc: no translated function at %08x (%s). It was added to seeds_found.txt:\n"
                     "copy that file into the game's patches/ folder and build again.\n",
                     a, (target & 1u) ? "thumb" : "arm");
        else
            plat_log("ndsrc: call to %08x, which cannot be code (a null or corrupt function pointer)\n", target);
        rt_fatal(ctx, target, 0, "unknown call target");
    }
    fn(ctx);
}

/*
 * A return whose target is not the LR the function was entered with. The usual cause
 * is a false function entry in the middle of a real function (reached as a "tail call"
 * after that function had already pushed its own LR): returning in C then lands
 * exactly where the guest returns to. So we return; the log shows how often it happens.
 */
void rt_bad_return(NdsCtx *ctx, uint32_t at, uint32_t target, uint32_t expected) {
    static int reported;
    (void)ctx;
    if (reported < 8) {
        reported++;
        plat_log("ndsrc: return at %08x goes to %08x, function was entered with lr=%08x (unwinding)\n",
                 at, target, expected);
    }
}

void rt_fatal(NdsCtx *ctx, uint32_t addr, uint32_t raw, const char *why) {
    plat_log("ndsrc: FATAL at %08x (raw %08x): %s\n", addr, raw, why);
    for (int i = 0; i < 16; i += 4)
        plat_log("  r%-2d %08x  r%-2d %08x  r%-2d %08x  r%-2d %08x\n",
                 i, ctx->r[i], i + 1, ctx->r[i + 1], i + 2, ctx->r[i + 2], i + 3, ctx->r[i + 3]);
    plat_log("  cpsr %08x\n", rt_mrs(ctx, 0));
    plat_exit(1);
}

/* ---- CPSR ---- */
static unsigned bank_of(uint32_t mode) {
    mode &= 31;
    return mode == 0x1F ? 0x10 : mode;   /* SYS shares the USR bank */
}

uint32_t rt_mrs(NdsCtx *ctx, int spsr) {
    if (spsr) return ctx->spsr;
    return (ctx->n << 31) | (ctx->z << 30) | (ctx->c << 29) | (ctx->v << 28) | (ctx->q << 27) | ctx->ctrl;
}

void rt_msr(NdsCtx *ctx, int spsr, uint32_t mask, uint32_t val) {
    uint32_t bm = ((mask & 1) ? 0x000000FFu : 0) | ((mask & 2) ? 0x0000FF00u : 0) |
                  ((mask & 4) ? 0x00FF0000u : 0) | ((mask & 8) ? 0xFF000000u : 0);
    if (spsr) { ctx->spsr = (ctx->spsr & ~bm) | (val & bm); return; }
    if (mask & 8) {
        ctx->n = val >> 31; ctx->z = (val >> 30) & 1; ctx->c = (val >> 29) & 1;
        ctx->v = (val >> 28) & 1; ctx->q = (val >> 27) & 1;
    }
    if (mask & 1) {
        uint32_t nc = (val & 0xDFu) | (ctx->ctrl & 0x20u);   /* T cannot be changed by MSR */
        uint32_t was_masked = ctx->ctrl & NDS_CPSR_I;
        hle_set_ctrl(ctx, nc);
        if (was_masked && !(nc & NDS_CPSR_I)) hle_irq_poll();
    }
}

void hle_set_ctrl(NdsCtx *ctx, uint32_t nc) {
    unsigned ob = bank_of(ctx->ctrl), nb = bank_of(nc);
    if (ob != nb) {
        ctx->bank_sp[ob] = ctx->r[13]; ctx->bank_lr[ob] = ctx->r[14];
        ctx->r[13] = ctx->bank_sp[nb]; ctx->r[14] = ctx->bank_lr[nb];
    }
    ctx->ctrl = nc;
}

/* ---- CP15 ---- */
static uint32_t cp15_regs[16][16][8];

void rt_mcr(NdsCtx *ctx, uint32_t cp, uint32_t opc1, uint32_t crn, uint32_t crm, uint32_t opc2, uint32_t v) {
    if (cp != 15) rt_fatal(ctx, 0, cp, "MCR to a coprocessor other than CP15");
    (void)opc1;
    cp15_regs[crn][crm][opc2] = v;
    if (crn == 9 && crm == 1 && opc2 == 0) {          /* DTCM region */
        nds_dtcm_base = v & 0xFFFFF000u;
        nds_mem_remap();
    } else if (crn == 9 && crm == 1 && opc2 == 1) {   /* ITCM region: base is always 0 */
        nds_itcm_limit = 512u << ((v >> 1) & 0x1F);
        nds_mem_remap();
    } else if (crn == 7 && ((crm == 0 && opc2 == 4) || (crm == 8 && opc2 == 2))) {
        hle_halt(ctx);                                /* wait for interrupt */
    }
}

uint32_t rt_mrc(NdsCtx *ctx, uint32_t cp, uint32_t opc1, uint32_t crn, uint32_t crm, uint32_t opc2) {
    if (cp != 15) rt_fatal(ctx, 0, cp, "MRC from a coprocessor other than CP15");
    (void)opc1;
    if (crn == 0 && crm == 0) {
        if (opc2 == 0) return 0x41059461u;   /* ARM946E-S main ID */
        if (opc2 == 1) return 0x0F0D2112u;   /* cache type */
        if (opc2 == 2) return 0x00140180u;   /* TCM size */
    }
    return cp15_regs[crn][crm][opc2];
}
