/*
 * HLE of the NitroSDK sound driver (the ARM7 side of SND).
 *
 * The ARM9 sends command lists over PXI (see pxi.c); sequences (SSEQ data), banks (SBNK)
 * and wave archives (SWAR) stay in main RAM, where the game's sound system loaded them.
 * This file plays them: a sequencer that runs every 5.2 ms like the real driver
 * (tempo counter in units of 240 per tick, 48 ticks per quarter note), 16 mixer
 * channels (PCM8 / PCM16 / IMA-ADPCM samples, PSG square waves, noise) with the SDK's
 * ADSR envelopes, and SNDSharedWork updates (player status, tick counters) so the game
 * sees its sounds start and end.
 *
 * Volumes are summed in the SDK's 1/10 dB units and converted to linear gain at the end,
 * which is close to (not bit-exact with) the hardware volume tables.
 *
 * Output: snd_mix() renders interleaved stereo s16 at SND_OUT_RATE. The platform calls it
 * from its audio thread (PSP) or once per frame (PC, WAV dump); snd_lock/snd_unlock guard
 * the state against the emulation thread posting commands.
 */
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "nds_rt.h"
#include "snd.h"
#include "../plat.h"

#define NCH       16
#define NPLAYER   16
#define NTRACK    16
#define UPDATE_HZ 191.958          /* 33513982 / (64 * 2728) */
#define ENV_MIN   (-92544)
#define DB_MIN    (-723)

/* ---- guest memory: sound data is always in main RAM ---- */
static inline const uint8_t *ram(uint32_t a) {
    return ((a >> 24) == 2) ? nds_main + (a & (NDS_MAIN_SIZE - 1)) : NULL;
}
static inline uint32_t r8(uint32_t a) { const uint8_t *p = ram(a); return p ? *p : 0; }
static inline uint32_t r16(uint32_t a) { return r8(a) | (r8(a + 1) << 8); }
static inline uint32_t r32(uint32_t a) { return r16(a) | (r16(a + 2) << 16); }
static inline void w32(uint32_t a, uint32_t v) {
    uint8_t *p = (uint8_t *)ram(a);
    if (p && !((uintptr_t)p & 3)) *(volatile uint32_t *)p = v;
}

/* ---- decibels ---- */
static int16_t db_square[128];     /* SND_CalcDecibelSquare: 40 log10(x/127) in 1/10 dB */
static float db_gain[(-DB_MIN) + 1];

static void tables_init(void) {
    for (int i = 0; i < 128; i++) {
        double d = i ? 400.0 * log10(i / 127.0) : DB_MIN;
        db_square[i] = (int16_t)(d < DB_MIN ? DB_MIN : d);
    }
    for (int i = 0; i <= -DB_MIN; i++) db_gain[i] = (float)pow(10.0, -i / 200.0);
    db_gain[-DB_MIN] = 0;
}
static float gain(int db) {
    if (db >= 0) return 1.0f;
    if (db <= DB_MIN) return 0.0f;
    return db_gain[-db];
}

static int attack_rate(int a) {
    static const uint8_t t[19] = { 0, 1, 5, 14, 26, 38, 51, 63, 73, 84, 92, 100, 109, 116, 123, 127, 132, 137, 143 };
    return a < 109 ? 255 - a : t[127 - a];
}
static int fall_rate(int x) {   /* decay / release */
    if (x == 127) return 0xFFFF;
    if (x == 126) return 0x3C00;
    if (x < 50) return x * 2 + 1;
    return 0x1E00 / (126 - x);
}

/* ---- state ---- */
typedef struct Track Track;
typedef struct Player Player;

enum { CH_PCM, CH_PSG, CH_NOISE };
enum { ENV_ATTACK, ENV_DECAY, ENV_SUSTAIN, ENV_RELEASE };

typedef struct {
    int active, type, prio;
    Track *track;                  /* owner (NULL once the track lets it go) */
    int key, root, velocity, length;   /* length: ticks left, -1 = until released */
    int inst_pan;
    /* wave */
    uint32_t data;                 /* guest address of the samples */
    int format, loop;
    uint32_t loop_start, total;    /* in samples */
    float rate;                    /* samples per second at the root key */
    const uint8_t *src;            /* host pointer to the samples */
    uint32_t pos, frac;            /* position: integer part, 16-bit fraction */
    int duty;                      /* PSG */
    uint16_t lfsr;
    /* ADPCM */
    int ad_pred, ad_index, ad_loop_pred, ad_loop_index, ad_saved;
    uint32_t ad_next;              /* next sample to decode */
    int16_t ad_cur, ad_prev;
    /* envelope */
    int env, env_state, atk, dec, sus, rel;
    /* LFO */
    int lfo_delay, lfo_counter;
    /* computed per update */
    int32_t vol_l, vol_r;          /* 1.15 fixed point */
    uint32_t step;                 /* 16.16 samples per output sample */
} Channel;

struct Track {
    int active, player;
    uint32_t base, cur;            /* sequence base and current position */
    int32_t wait;
    uint32_t call_stack[3];
    uint8_t loop_count[3];
    int depth;
    int prg, volume, volume2, pan, ext_pan, transpose, bend, bend_range, prio;
    int ext_fader, ext_pitch;
    int atk, dec, sus, rel;        /* 0xFF = instrument's */
    int note_wait, tie, mute, cmp;
    int sweep, porta, porta_key, porta_time;
    int mod_type, mod_speed, mod_depth, mod_range, mod_delay;
};

struct Player {
    int active, prepared, paused;
    uint32_t bank;
    int prio, volume, ext_fader, tempo, tempo_ratio, tempo_counter, main_volume;
    int tracks[NTRACK];            /* indices into tracks[], -1 unused */
    int16_t vars[16];
    uint32_t ticks;
};

static Channel ch[NCH];
static Track tracks[NPLAYER * NTRACK];
static Player players[NPLAYER];
static int16_t global_vars[16];
static uint32_t shared;            /* SNDSharedWork in main RAM */
static uint16_t locked_channels;
static int32_t update_acc;
static uint32_t rng = 0x12345678u;
static int inited;

static uint16_t rnd(void) { rng = rng * 1664525u + 1013904223u; return (uint16_t)(rng >> 16); }

static void init_once(void) {
    if (inited) return;
    inited = 1;
    tables_init();
    for (int p = 0; p < NPLAYER; p++) for (int t = 0; t < NTRACK; t++) players[p].tracks[t] = -1;
}

/* ---- channels ---- */
static void ch_release(Channel *c) {
    if (c->active && c->env_state != ENV_RELEASE) c->env_state = ENV_RELEASE;
}
static void ch_kill(Channel *c) { c->active = 0; c->track = NULL; }

static Channel *ch_alloc(int type, int prio) {
    uint16_t mask = type == CH_PSG ? 0x3F00 : type == CH_NOISE ? 0xC000 : 0xFFFF;
    mask &= ~locked_channels;
    Channel *best = NULL;
    for (int i = 0; i < NCH; i++) {
        if (!(mask >> i & 1)) continue;
        Channel *c = &ch[i];
        if (!c->active) return c;
        /* steal: lower priority first, then the quietest released one */
        if (c->prio > prio) continue;
        if (!best || c->prio < best->prio || (c->prio == best->prio && c->env < best->env)) best = c;
    }
    return best;
}

/* IMA-ADPCM */
static const int16_t ima_step[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66,
    73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449,
    494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272,
    2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442,
    11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767 };
static const int8_t ima_index[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };

static void adpcm_step(Channel *c) {
    uint32_t n = c->ad_next;
    if (c->loop && n == c->loop_start && !c->ad_saved) {
        c->ad_loop_pred = c->ad_pred; c->ad_loop_index = c->ad_index; c->ad_saved = 1;
    }
    int nib = (c->src[4 + (n >> 1)] >> ((n & 1) * 4)) & 0xF;
    int step = ima_step[c->ad_index];
    int diff = step >> 3;
    if (nib & 1) diff += step >> 2;
    if (nib & 2) diff += step >> 1;
    if (nib & 4) diff += step;
    int p = c->ad_pred + ((nib & 8) ? -diff : diff);
    c->ad_pred = p > 32767 ? 32767 : p < -32768 ? -32768 : p;
    int idx = c->ad_index + ima_index[nib & 7];
    c->ad_index = idx < 0 ? 0 : idx > 88 ? 88 : idx;
    c->ad_prev = c->ad_cur;
    c->ad_cur = (int16_t)c->ad_pred;
    c->ad_next = n + 1;
}

static inline int sample_at(const Channel *c, uint32_t i) {
    return c->format == 0 ? (int8_t)c->src[i] << 8 : (int16_t)(c->src[2 * i] | (c->src[2 * i + 1] << 8));
}

static inline void advance(Channel *c) {
    c->frac += c->step;
    c->pos += c->frac >> 16;
    c->frac &= 0xFFFF;
}

/* One output sample of channel c (s16 range), advancing it. Stops it at the end.
 * Integer only: the PSP has no double-precision FPU. */
static int ch_next(Channel *c) {
    int s;
    if (c->type == CH_PSG) {
        s = (int)(c->pos & 7) <= c->duty ? 0x3FFF : -0x3FFF;
        advance(c);
        c->pos &= 7;
        return s;
    }
    if (c->type == CH_NOISE) {
        uint32_t before = c->pos;
        advance(c);
        for (uint32_t k = c->pos - before; k > 0; k--) {
            int carry = c->lfsr & 1;
            c->lfsr >>= 1;
            if (carry) c->lfsr ^= 0x6000;
        }
        c->pos &= 0xFFFF;
        return (c->lfsr & 1) ? -0x3FFF : 0x3FFF;
    }
    if (c->pos >= c->total) {
        uint32_t len = c->total - c->loop_start;
        if (!c->loop || !len || c->total <= c->loop_start) { ch_kill(c); return 0; }
        c->pos = c->loop_start + (c->pos - c->total) % len;
        if (c->format == 2) {
            c->ad_pred = c->ad_loop_pred; c->ad_index = c->ad_loop_index;
            c->ad_next = c->loop_start; c->ad_cur = c->ad_prev = (int16_t)c->ad_pred;
        }
    }
    uint32_t i = c->pos;
    int f = (int)c->frac;
    if (c->format == 2) {
        while (c->ad_next <= i + 1 && c->ad_next < c->total) adpcm_step(c);
        s = c->ad_prev + (((c->ad_cur - c->ad_prev) * f) >> 16);
    } else {
        int a = sample_at(c, i);
        int b = (i + 1 < c->total) ? sample_at(c, i + 1) : a;
        s = a + (((b - a) * f) >> 16);
    }
    advance(c);
    return s;
}

/* ---- instruments ---- */
typedef struct { int type, swav, swar, note, atk, dec, sus, rel, pan; } Inst;

static void read_def(uint32_t a, int type, Inst *in) {
    in->type = type;
    in->swav = r16(a); in->swar = r16(a + 2); in->note = r8(a + 4);
    in->atk = r8(a + 5); in->dec = r8(a + 6); in->sus = r8(a + 7); in->rel = r8(a + 8); in->pan = r8(a + 9);
}

static int find_inst(uint32_t bank, int prg, int key, Inst *in) {
    if (!bank || prg < 0 || (uint32_t)prg >= r32(bank + 0x38)) return 0;
    uint32_t rec = r32(bank + 0x3C + prg * 4);
    int type = rec & 0xFF;
    uint32_t off = bank + (rec >> 8);
    switch (type) {
    case 1: case 2: case 3: case 4: read_def(off, type, in); return 1;
    case 16: {   /* drum set */
        int lo = r8(off), hi = r8(off + 1);
        if (key < lo || key > hi) return 0;
        uint32_t e = off + 2 + (key - lo) * 12;
        read_def(e + 2, r8(e), in);
        return in->type != 0;
    }
    case 17: {   /* key split */
        int n = 0;
        for (; n < 8; n++) {
            int top = r8(off + n);
            if (!top) return 0;
            if (key <= top) break;
        }
        if (n == 8) return 0;
        uint32_t e = off + 8 + n * 12;
        read_def(e + 2, r8(e), in);
        return in->type != 0;
    }
    default: return 0;
    }
}

/* wave n of the wave archive linked as slot `swar` of the bank */
static uint32_t find_wave(uint32_t bank, int swar, int swav) {
    if (swar < 0 || swar > 3) return 0;
    uint32_t arc = r32(bank + 0x18 + swar * 8);
    if (!ram(arc) || (uint32_t)swav >= r32(arc + 0x38)) return 0;
    uint32_t off = r32(arc + 0x3C + swav * 4);
    return off ? arc + off : 0;
}

/* ---- notes ---- */
static void note_on(Player *p, Track *t, int key, int vel, int len) {
    if (t->mute) return;
    if (t->tie) {   /* tie mode: the playing note changes key */
        for (int i = 0; i < NCH; i++)
            if (ch[i].active && ch[i].track == t && ch[i].env_state != ENV_RELEASE) {
                ch[i].key = key; ch[i].velocity = vel; ch[i].length = -1;
                return;
            }
    }
    Inst in;
    if (!find_inst(p->bank, t->prg, key, &in)) return;
    int type = in.type == 1 ? CH_PCM : in.type == 2 ? CH_PSG : in.type == 3 ? CH_NOISE : -1;
    if (type < 0) return;
    int prio = p->prio + t->prio;
    Channel *c = ch_alloc(type, prio);
    if (!c) return;
    memset(c, 0, sizeof *c);
    c->type = type;
    c->prio = prio > 255 ? 255 : prio;
    c->track = t;
    c->key = key; c->root = in.note; c->velocity = vel;
    c->length = t->tie ? -1 : len;
    c->inst_pan = in.pan;
    if (type == CH_PCM) {
        uint32_t w = find_wave(p->bank, in.swar, in.swav);
        if (!w) return;
        c->format = r8(w);
        c->loop = r8(w + 1);
        c->rate = r16(w + 2);
        uint32_t ls = r16(w + 6) * 4u, ll = r32(w + 8) * 4u;
        c->data = w + 12;
        c->src = ram(c->data);
        if (!c->src) return;
        switch (c->format) {
        case 0: c->loop_start = ls; c->total = ls + ll; break;
        case 1: c->loop_start = ls / 2; c->total = (ls + ll) / 2; break;
        default:
            c->loop_start = ls >= 4 ? (ls - 4) * 2 : 0;
            c->total = (ls + ll) >= 4 ? (ls + ll - 4) * 2 : 0;
            c->ad_pred = (int16_t)r16(c->data);
            c->ad_index = r8(c->data + 2) > 88 ? 88 : r8(c->data + 2);
            c->ad_cur = c->ad_prev = (int16_t)c->ad_pred;
            break;
        }
        if (!c->rate || !c->total) return;
    } else if (type == CH_PSG) {
        c->duty = in.swav & 7;
        c->rate = 8.0f * 440.0f;   /* 8 steps per period, root key 69 */
        c->root = 69;
    } else {
        c->lfsr = 0x7FFF;
        c->rate = 8.0f * 440.0f;
        c->root = 69;
    }
    c->atk = attack_rate(t->atk != 0xFF ? t->atk : in.atk);
    c->dec = fall_rate(t->dec != 0xFF ? t->dec : in.dec);
    int sus = t->sus != 0xFF ? t->sus : in.sus;
    c->sus = sus >= 127 ? 0 : db_square[sus] << 7;
    c->rel = fall_rate(t->rel != 0xFF ? t->rel : in.rel);
    c->env = ENV_MIN;
    c->env_state = ENV_ATTACK;
    c->lfo_delay = t->mod_delay;
    c->active = 1;
}

/* ---- sequencer ---- */
static uint32_t vlv(Track *t) {
    uint32_t v = 0, b;
    do { b = r8(t->cur++); v = (v << 7) | (b & 0x7F); } while (b & 0x80);
    return v;
}

enum { A_U8, A_S8, A_S16, A_VLV };
/* the last argument of a command, possibly replaced by a random/variable prefix */
static int last_arg(Track *t, Player *p, int kind, int prefix) {
    if (prefix == 1) {   /* random: s16 min, s16 max */
        int lo = (int16_t)r16(t->cur), hi = (int16_t)r16(t->cur + 2);
        t->cur += 4;
        return lo + (hi >= lo ? rnd() % (hi - lo + 1) : 0);
    }
    if (prefix == 2) {   /* variable */
        int n = r8(t->cur++);
        return n < 16 ? p->vars[n] : global_vars[(n - 16) & 15];
    }
    switch (kind) {
    case A_U8: return r8(t->cur++);
    case A_S8: return (int8_t)r8(t->cur++);
    case A_S16: { int v = (int16_t)r16(t->cur); t->cur += 2; return v; }
    default: return (int)vlv(t);
    }
}

static uint32_t u24(Track *t) { uint32_t v = r8(t->cur) | (r8(t->cur + 1) << 8) | (r8(t->cur + 2) << 16); t->cur += 3; return v; }

static void track_init(Track *t, int player, uint32_t base, uint32_t off) {
    memset(t, 0, sizeof *t);
    t->active = 1; t->player = player;
    t->base = base; t->cur = base + off;
    t->volume = 127; t->volume2 = 127; t->pan = 64; t->bend_range = 2; t->prio = 64;
    t->atk = t->dec = t->sus = t->rel = 0xFF;
    t->note_wait = 1;
    t->mod_range = 1; t->mod_speed = 16; t->porta_key = 60;
}

static int16_t *var_ref(Player *p, int n) { return n < 16 ? &p->vars[n] : &global_vars[(n - 16) & 15]; }

static void track_release_channels(Track *t, int kill) {
    for (int i = 0; i < NCH; i++)
        if (ch[i].active && ch[i].track == t) { if (kill) ch_kill(&ch[i]); else { ch_release(&ch[i]); ch[i].track = NULL; } }
}

static int alloc_track(void) {
    for (int i = 0; i < NPLAYER * NTRACK; i++) if (!tracks[i].active) return i;
    return -1;
}

/* Runs one track for one tick. */
static void track_tick(Player *p, Track *t) {
    if (t->wait > 0 && --t->wait > 0) return;
    for (int guard = 0; guard < 256 && t->active && t->wait == 0; guard++) {
        int prefix = 0, cond = 1;
        uint32_t cmd = r8(t->cur++);
        for (int k = 0; k < 3 && (cmd == 0xA0 || cmd == 0xA1 || cmd == 0xA2); k++) {
            if (cmd == 0xA0) prefix = 1;
            else if (cmd == 0xA1) prefix = 2;
            else cond = t->cmp;
            cmd = r8(t->cur++);
        }
        if (cmd < 0x80) {
            int vel = r8(t->cur++);
            int len = last_arg(t, p, A_VLV, prefix);
            if (!cond) continue;
            int key = (int)cmd + t->transpose;
            key = key < 0 ? 0 : key > 127 ? 127 : key;
            note_on(p, t, key, vel & 0x7F, len);
            if (t->note_wait) t->wait = len;
            continue;
        }
        switch (cmd) {
        case 0x80: { int v = last_arg(t, p, A_VLV, prefix); if (cond) t->wait = v; break; }
        case 0x81: { int v = last_arg(t, p, A_VLV, prefix); if (cond) t->prg = v; break; }
        case 0x93: {
            int n = r8(t->cur++); uint32_t off = u24(t);
            if (cond && n < NTRACK) {
                int i = alloc_track();
                if (i >= 0) {
                    if (p->tracks[n] >= 0) tracks[p->tracks[n]].active = 0;
                    p->tracks[n] = i;
                    track_init(&tracks[i], (int)(p - players), t->base, off);
                }
            }
            break;
        }
        case 0x94: { uint32_t off = u24(t); if (cond) t->cur = t->base + off; break; }
        case 0x95: {
            uint32_t off = u24(t);
            if (cond && t->depth < 3) { t->call_stack[t->depth++] = t->cur; t->cur = t->base + off; }
            break;
        }
        case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6:
        case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: {
            int n = r8(t->cur++);
            int v = last_arg(t, p, A_S16, prefix);
            if (!cond) break;
            int16_t *x = var_ref(p, n);
            switch (cmd) {
            case 0xB0: *x = (int16_t)v; break;
            case 0xB1: *x += v; break;
            case 0xB2: *x -= v; break;
            case 0xB3: *x *= v; break;
            case 0xB4: if (v) *x /= v; break;
            case 0xB5: *x = v >= 0 ? (int16_t)(*x << v) : (int16_t)(*x >> -v); break;
            case 0xB6: { int neg = v < 0; int m = neg ? -v : v; int r = rnd() % (m + 1); *x = (int16_t)(neg ? -r : r); break; }
            case 0xB8: t->cmp = *x == v; break;
            case 0xB9: t->cmp = *x >= v; break;
            case 0xBA: t->cmp = *x > v; break;
            case 0xBB: t->cmp = *x <= v; break;
            case 0xBC: t->cmp = *x < v; break;
            case 0xBD: t->cmp = *x != v; break;
            }
            break;
        }
        case 0xC3: case 0xC4: {
            int v = last_arg(t, p, A_S8, prefix);
            if (cond) { if (cmd == 0xC3) t->transpose = v; else t->bend = v; }
            break;
        }
        case 0xE0: case 0xE1: case 0xE3: {
            int v = last_arg(t, p, A_S16, prefix);
            if (!cond) break;
            if (cmd == 0xE0) t->mod_delay = v;
            else if (cmd == 0xE1) p->tempo = v;
            else t->sweep = v;
            break;
        }
        case 0xFC:
            if (cond && t->depth > 0) {
                int d = t->depth - 1;
                if (t->loop_count[d] == 0 || --t->loop_count[d] > 0) t->cur = t->call_stack[d];
                else t->depth--;
            }
            break;
        case 0xFD: if (cond && t->depth > 0) t->cur = t->call_stack[--t->depth]; break;
        case 0xFE: t->cur += 2; break;
        case 0xFF:
            if (cond) { t->active = 0; track_release_channels(t, 0); }
            break;
        default:
            if (cmd >= 0xC0 && cmd <= 0xDF) {
                int v = last_arg(t, p, A_U8, prefix);
                if (!cond) break;
                switch (cmd) {
                case 0xC0: t->pan = v; break;
                case 0xC1: t->volume = v; break;
                case 0xC2: p->main_volume = v; break;
                case 0xC5: t->bend_range = v; break;
                case 0xC6: t->prio = v; break;
                case 0xC7: t->note_wait = v & 1; break;
                case 0xC8: t->tie = v & 1; track_release_channels(t, 0); break;
                case 0xC9: t->porta_key = v + t->transpose; t->porta = 1; break;
                case 0xCA: t->mod_depth = v; break;
                case 0xCB: t->mod_speed = v; break;
                case 0xCC: t->mod_type = v; break;
                case 0xCD: t->mod_range = v; break;
                case 0xCE: t->porta = v & 1; break;
                case 0xCF: t->porta_time = v; break;
                case 0xD0: t->atk = v; break;
                case 0xD1: t->dec = v; break;
                case 0xD2: t->sus = v; break;
                case 0xD3: t->rel = v; break;
                case 0xD4:
                    if (t->depth < 3) { t->loop_count[t->depth] = (uint8_t)v; t->call_stack[t->depth++] = t->cur; }
                    break;
                case 0xD5: t->volume2 = v; break;
                default: break;
                }
            } else {
                /* unknown command: stop the track rather than run garbage */
                t->active = 0;
                track_release_channels(t, 0);
            }
        }
    }
}

static void player_stop(int n, int kill) {
    Player *p = &players[n];
    for (int k = 0; k < NTRACK; k++) {
        int i = p->tracks[k];
        if (i < 0) continue;
        track_release_channels(&tracks[i], kill);
        tracks[i].active = 0;
        p->tracks[k] = -1;
    }
    p->active = p->prepared = 0;
}

static void player_prepare(int n, uint32_t base, uint32_t off, uint32_t bank) {
    player_stop(n, 1);
    Player *p = &players[n];
    int i = alloc_track();
    if (i < 0) return;
    int prio = p->prio, ext = p->ext_fader;
    memset(p->vars, 0xFF, sizeof p->vars);   /* -1 */
    p->bank = bank;
    p->tempo = 120; p->tempo_ratio = 256; p->tempo_counter = 240;   /* first tick at once */
    p->main_volume = 127; p->volume = 127;
    p->prio = prio; p->ext_fader = ext;
    p->ticks = 0;
    p->paused = 0;
    for (int k = 0; k < NTRACK; k++) p->tracks[k] = -1;
    p->tracks[0] = i;
    track_init(&tracks[i], n, base, off);
    p->prepared = 1;
}

static void player_tick(int n) {
    Player *p = &players[n];
    /* note lengths count down in ticks */
    for (int i = 0; i < NCH; i++) {
        Channel *c = &ch[i];
        if (c->active && c->track && c->track->player == n && c->length > 0 && --c->length == 0) ch_release(c);
    }
    for (int k = 0; k < NTRACK; k++) {
        int i = p->tracks[k];
        if (i >= 0 && tracks[i].active) track_tick(p, &tracks[i]);
    }
    p->ticks++;
    int alive = 0;
    for (int k = 0; k < NTRACK; k++) if (p->tracks[k] >= 0 && tracks[p->tracks[k]].active) alive = 1;
    if (!alive) player_stop(n, 0);
}

static int16_t lfo_sin(int counter) {   /* counter 0..0x7FFF = one period -> -127..127 */
    return (int16_t)(127.0f * sinf(counter * (6.2831853f / 32768.0f)));
}

/* One driver frame (5.2 ms): sequencer ticks, envelopes, channel parameters. */
static void driver_update(void) {
    for (int n = 0; n < NPLAYER; n++) {
        Player *p = &players[n];
        if (!p->active || p->paused) continue;
        p->tempo_counter += p->tempo * p->tempo_ratio / 256;
        while (p->tempo_counter >= 240 && p->active) { p->tempo_counter -= 240; player_tick(n); }
    }
    for (int i = 0; i < NCH; i++) {
        Channel *c = &ch[i];
        if (!c->active) continue;
        switch (c->env_state) {
        case ENV_ATTACK:
            c->env = (int)(((int64_t)c->atk * c->env) / 255);
            if (c->env == 0 || c->atk == 0) { c->env = 0; c->env_state = ENV_DECAY; }
            break;
        case ENV_DECAY:
            c->env -= c->dec;
            if (c->env <= c->sus) { c->env = c->sus; c->env_state = ENV_SUSTAIN; }
            break;
        case ENV_SUSTAIN: break;
        default:
            c->env -= c->rel;
            if (c->env <= ENV_MIN) { ch_kill(c); continue; }
        }
        Track *t = c->track;
        Player *p = t ? &players[t->player] : NULL;
        int db = (c->env >> 7) + db_square[c->velocity & 127];
        int pan = 64 + (c->inst_pan - 64);
        int pitch = (c->key - c->root) * 64;
        if (t) {
            db += db_square[t->volume & 127] + db_square[t->volume2 & 127] + t->ext_fader;
            db += db_square[p->main_volume & 127] + db_square[p->volume & 127] + p->ext_fader;
            pan += (t->pan - 64) + t->ext_pan;
            pitch += t->bend * t->bend_range / 2 + t->ext_pitch;
            if (t->mod_depth) {
                if (c->lfo_delay > 0) c->lfo_delay--;
                else {
                    c->lfo_counter = (c->lfo_counter + (t->mod_speed << 6)) & 0x7FFF;
                    int v = lfo_sin(c->lfo_counter) * t->mod_depth * t->mod_range;
                    if (t->mod_type == 0) pitch += v >> 8;
                    else if (t->mod_type == 1) db += v >> 7;
                    else pan += v >> 8;
                }
            }
        }
        pan = pan < 0 ? 0 : pan > 127 ? 127 : pan;
        float g = gain(db) * 32767.0f;
        c->vol_l = (int32_t)(g * (127 - pan) * (1.0f / 127.0f));
        c->vol_r = (int32_t)(g * pan * (1.0f / 127.0f));
        c->step = (uint32_t)(c->rate * powf(2.0f, pitch * (1.0f / 768.0f)) * (65536.0f / SND_OUT_RATE));
    }
    if (shared) {
        uint32_t status = 0;
        uint16_t chs = 0;
        for (int n = 0; n < NPLAYER; n++) {
            if (players[n].active) status |= 1u << n;
            w32(shared + 0x20 + n * 0x24 + 0x20, players[n].ticks);
        }
        for (int i = 0; i < NCH; i++) if (ch[i].active) chs |= 1u << i;
        w32(shared + 4, status);
        uint32_t w = r32(shared + 8);
        w32(shared + 8, (w & 0xFFFF0000u) | chs);
    }
}

void snd_mix(int16_t *out, int frames) {
    init_once();
    /* driver updates every SND_OUT_RATE / 191.958 output samples, kept in 16.16 */
    const int32_t per_update = (int32_t)(SND_OUT_RATE * 65536.0 / UPDATE_HZ);
    for (int f = 0; f < frames; f++) {
        if ((update_acc -= 65536) <= 0) { update_acc += per_update; driver_update(); }
        int32_t l = 0, r = 0;
        for (int i = 0; i < NCH; i++) {
            Channel *c = &ch[i];
            if (!c->active || !c->step) continue;
            int smp = ch_next(c);
            l += (smp * c->vol_l) >> 16;   /* >> 15 for the gain, >> 1 for headroom */
            r += (smp * c->vol_r) >> 16;
        }
        out[2 * f] = (int16_t)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
        out[2 * f + 1] = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
    }
}

/* ---- commands from the ARM9 (called with the lock held by snd_command) ---- */
enum {
    CMD_START_SEQ, CMD_STOP_SEQ, CMD_PREPARE_SEQ, CMD_START_PREPARED_SEQ, CMD_PAUSE_SEQ,
    CMD_SKIP_SEQ, CMD_PLAYER_PARAM, CMD_TRACK_PARAM, CMD_MUTE_TRACK, CMD_ALLOCATABLE_CHANNEL,
    CMD_PLAYER_LOCAL_VAR, CMD_PLAYER_GLOBAL_VAR, CMD_START_TIMER, CMD_STOP_TIMER,
    CMD_SETUP_CHANNEL_PCM, CMD_SETUP_CHANNEL_PSG, CMD_SETUP_CHANNEL_NOISE, CMD_SETUP_CAPTURE,
    CMD_SETUP_ALARM, CMD_CHANNEL_TIMER, CMD_CHANNEL_VOLUME, CMD_CHANNEL_PAN, CMD_SURROUND_DECAY,
    CMD_MASTER_VOLUME, CMD_MASTER_PAN, CMD_OUTPUT_SELECTOR, CMD_LOCK_CHANNEL, CMD_UNLOCK_CHANNEL,
    CMD_STOP_UNLOCKED_CHANNEL, CMD_SHARED_WORK, CMD_INVALIDATE_SEQ, CMD_INVALIDATE_BANK,
    CMD_INVALIDATE_WAVE, CMD_READ_DRIVER_INFO
};

static void set_track_param(Track *t, uint32_t off, int32_t v) {
    switch (off) {
    case 0x04: t->volume = v & 0xFF; break;
    case 0x05: t->volume2 = v & 0xFF; break;
    case 0x06: t->bend = (int8_t)v; break;
    case 0x08: t->pan = (int8_t)v; break;
    case 0x09: t->ext_pan = (int8_t)v; break;
    case 0x0A: t->ext_fader = (int16_t)v; break;
    case 0x0C: t->ext_pitch = (int16_t)v; break;
    case 0x13: t->transpose = (int8_t)v; break;
    default: break;
    }
}

void snd_command(uint32_t id, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    init_once();
    snd_lock();
    switch (id) {
    case CMD_START_SEQ:
        if (a0 < NPLAYER) { player_prepare(a0, a1, a2, a3); players[a0].active = 1; }
        break;
    case CMD_PREPARE_SEQ:
        if (a0 < NPLAYER) player_prepare(a0, a1, a2, a3);
        break;
    case CMD_START_PREPARED_SEQ:
        if (a0 < NPLAYER && players[a0].prepared) players[a0].active = 1;
        break;
    case CMD_STOP_SEQ:
        if (a0 < NPLAYER) player_stop(a0, 0);
        break;
    case CMD_PAUSE_SEQ:
        if (a0 < NPLAYER) {
            players[a0].paused = a1 != 0;
            if (a1) for (int k = 0; k < NTRACK; k++)
                if (players[a0].tracks[k] >= 0) track_release_channels(&tracks[players[a0].tracks[k]], 0);
        }
        break;
    case CMD_SKIP_SEQ:
        if (a0 < NPLAYER) for (uint32_t k = 0; k < a1 && players[a0].active; k++) player_tick(a0);
        break;
    case CMD_PLAYER_PARAM:
        if (a0 < NPLAYER) {
            Player *p = &players[a0];
            if (a1 == 4) p->prio = a2 & 0xFF;
            else if (a1 == 5) p->volume = a2 & 0xFF;
            else if (a1 == 6) p->ext_fader = (int16_t)a2;
            else if (a1 == 0x1A) p->tempo_ratio = a2 & 0xFFFF;
        }
        break;
    case CMD_TRACK_PARAM: {
        uint32_t n = a0 & 0xFFFFFF;
        if (n >= NPLAYER) break;
        for (int k = 0; k < NTRACK; k++)
            if ((a1 >> k & 1) && players[n].tracks[k] >= 0) set_track_param(&tracks[players[n].tracks[k]], a2, (int32_t)a3);
        break;
    }
    case CMD_MUTE_TRACK:
        if (a0 < NPLAYER)
            for (int k = 0; k < NTRACK; k++)
                if ((a1 >> k & 1) && players[a0].tracks[k] >= 0) {
                    Track *t = &tracks[players[a0].tracks[k]];
                    t->mute = a2 != 0;
                    if (a2) track_release_channels(t, a2 >= 2);
                }
        break;
    case CMD_PLAYER_LOCAL_VAR:
        if (a0 < NPLAYER && a1 < 16) players[a0].vars[a1] = (int16_t)a2;
        break;
    case CMD_PLAYER_GLOBAL_VAR:
        if (a1 < 16) global_vars[a1] = (int16_t)a2;
        break;
    case CMD_LOCK_CHANNEL:
        locked_channels |= a0 & 0xFFFF;
        for (int i = 0; i < NCH; i++) if (a0 >> i & 1) ch_kill(&ch[i]);
        break;
    case CMD_UNLOCK_CHANNEL: locked_channels &= ~a0; break;
    case CMD_SHARED_WORK: shared = a0; break;
    case CMD_INVALIDATE_SEQ:
        for (int n = 0; n < NPLAYER; n++) {
            int k0 = players[n].tracks[0];
            if (players[n].active && k0 >= 0 && tracks[k0].base >= a0 && tracks[k0].base < a1) player_stop(n, 1);
        }
        break;
    case CMD_INVALIDATE_BANK:
        for (int n = 0; n < NPLAYER; n++)
            if ((players[n].active || players[n].prepared) && players[n].bank >= a0 && players[n].bank < a1) player_stop(n, 1);
        break;
    case CMD_INVALIDATE_WAVE:
        for (int i = 0; i < NCH; i++)
            if (ch[i].active && ch[i].type == CH_PCM && ch[i].data >= a0 && ch[i].data < a1) ch_kill(&ch[i]);
        break;
    default:
        break;   /* timers, capture, direct channels, output routing: not modelled */
    }
    snd_unlock();
}
