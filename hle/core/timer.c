/* Timers 0-3 (0x04000100-0x0400010F).
 *
 * There is no cycle-accurate clock: virtual time is ctx->cycles (advanced one frame at a
 * time by hle_halt) plus a small step every time a timer is read, so that code polling a
 * timer (OS_GetTick, busy waits) always sees time move forward. Counters are computed
 * lazily from the time their timer was started; overflow interrupts are raised when the
 * timers are checked (on reads, writes and once per frame). */
#include <stdint.h>
#include "nds_rt.h"
#include "nds_io.h"
#include "hle.h"

#define READ_STEP   64u          /* bus cycles a timer read is assumed to take */
#define FRAME_CYC   560190u

extern NdsCtx *nds_ctx;

typedef struct {
    uint16_t reload, ctrl;
    uint64_t start;              /* virtual time (or cascade overflow count) at 'base' */
    uint32_t base;               /* counter value at 'start' */
    uint64_t ovf_seen;           /* overflows already signalled */
} Timer;

static Timer tm[4];
static uint64_t sub_frame, sub_cyc;

static uint64_t now(int advance) {
    uint64_t f = nds_ctx ? nds_ctx->cycles : 0;
    if (f != sub_frame) { sub_frame = f; sub_cyc = 0; }
    if (advance && sub_cyc + READ_STEP < FRAME_CYC) sub_cyc += READ_STEP;
    return f + sub_cyc;
}

static const unsigned shift[4] = { 0, 6, 8, 10 };

/* Ticks fed to timer n since it started, and the total overflow count it produced. */
static uint64_t overflows(int n, uint64_t t, uint32_t *value);

static uint64_t ticks(int n, uint64_t t) {
    Timer *m = &tm[n];
    if (n > 0 && (m->ctrl & 4)) {                     /* count-up: driven by timer n-1 */
        uint32_t dummy;
        return overflows(n - 1, t, &dummy) - m->start;
    }
    return t > m->start ? (t - m->start) >> shift[m->ctrl & 3] : 0;
}

static uint64_t overflows(int n, uint64_t t, uint32_t *value) {
    Timer *m = &tm[n];
    if (!(m->ctrl & 0x80)) { *value = m->base; return 0; }
    uint64_t v = m->base + ticks(n, t);
    if (v < 0x10000) { *value = (uint32_t)v; return 0; }
    uint64_t period = 0x10000u - m->reload;
    uint64_t extra = v - 0x10000;
    *value = (uint32_t)(m->reload + extra % period);
    return 1 + extra / period;
}

static void check_irqs(uint64_t t) {
    for (int n = 0; n < 4; n++) {
        uint32_t v;
        uint64_t o = overflows(n, t, &v);
        if (o > tm[n].ovf_seen) {
            tm[n].ovf_seen = o;
            if (tm[n].ctrl & 0x40) NDS_IO32(REG_IF) |= 1u << (3 + n);
        }
    }
}

void hle_timer_tick(void) {
    check_irqs(now(0));
    hle_irq_update_line();
}

uint32_t hle_timer_read(uint32_t off, int size) {
    uint64_t t = now(1);
    int n = (off - 0x100) >> 2;
    uint32_t v;
    overflows(n, t, &v);
    uint32_t word = (v & 0xFFFFu) | ((uint32_t)tm[n].ctrl << 16);
    check_irqs(t);
    hle_irq_update_line();
    word >>= (off & 3) * 8;
    return size == 4 ? word : size == 2 ? (word & 0xFFFFu) : (word & 0xFFu);
}

/* Re-anchor timer n at the current time so later changes start from its current value. */
static void rebase(int n, uint64_t t) {
    uint32_t v;
    uint64_t o = overflows(n, t, &v);
    (void)o;
    tm[n].base = v;
    tm[n].ovf_seen = 0;
    if (n > 0 && (tm[n].ctrl & 4)) { uint32_t d; tm[n].start = overflows(n - 1, t, &d); }
    else tm[n].start = t;
}

void hle_timer_write(uint32_t off, uint32_t val, int size) {
    uint64_t t = now(0);
    check_irqs(t);
    for (int i = 0; i < size; i++) {
        uint32_t o = off + i, b = (val >> (i * 8)) & 0xFFu;
        int n = (o - 0x100) >> 2;
        Timer *m = &tm[n];
        switch (o & 3) {
        case 0: m->reload = (m->reload & 0xFF00u) | b; break;
        case 1: m->reload = (m->reload & 0x00FFu) | (b << 8); break;
        case 2: {
            uint16_t old = m->ctrl;
            rebase(n, t);
            m->ctrl = (uint16_t)b;
            if (!(old & 0x80) && (b & 0x80)) m->base = m->reload;   /* start: load reload */
            if (n > 0 && (m->ctrl & 4)) { uint32_t d; m->start = overflows(n - 1, t, &d); }
            else m->start = t;
            m->ovf_seen = 0;
            break;
        }
        default: break;
        }
    }
    hle_irq_update_line();
}
