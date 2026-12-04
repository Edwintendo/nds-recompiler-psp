/*
 * On-demand overlay code for the PSP.
 *
 * The translated code of each DS overlay is a relocatable MIPS object (ovl/oNNN.o, made
 * with `ld -r`), kept out of the EBOOT. When the game runs code of an overlay that is in
 * DS RAM, its object is read from the memory stick, relocated into a heap block and its
 * dispatch table handed to the runtime. Objects whose overlay is no longer in DS RAM are
 * freed when another one needs loading, so PSP memory holds roughly what the DS holds.
 *
 * Symbols an object needs from the EBOOT come from syms.txt ("hexaddr name" per line,
 * written from the linked ELF at build time); symbols of other overlays come from the
 * objects already loaded (an object that needs one not loaded yet loads it first).
 */
#include <stdio.h>
#include <stdlib.h>
#include <malloc.h>
#include <string.h>
#include <stdint.h>
#include <pspkernel.h>
#include "nds_rt.h"
#include "../plat.h"
#include "ge2d_psp.h"
#include "ge3d_psp.h"

/* ---- ELF32 (only what a MIPS REL object needs) ---- */
typedef struct { uint8_t ident[16]; uint16_t type, machine; uint32_t version, entry, phoff, shoff, flags;
                 uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx; } Ehdr;
typedef struct { uint32_t name, type, flags, addr, offset, size, link, info, addralign, entsize; } Shdr;
typedef struct { uint32_t name, value, size; uint8_t info, other; uint16_t shndx; } Sym;
typedef struct { uint32_t offset, info; } Rel;

#define SHT_SYMTAB 2
#define SHT_NOBITS 8
#define SHT_REL    9
#define SHF_ALLOC  2
#define SHN_UNDEF  0
#define SHN_ABS    0xFFF1
#define SHN_COMMON 0xFFF2
#define R_MIPS_NONE 0
#define R_MIPS_32   2
#define R_MIPS_26   4
#define R_MIPS_HI16 5
#define R_MIPS_LO16 6

/* ---- EBOOT symbol table ---- */
typedef struct { uint32_t hash, addr; const char *name; } HSym;
static HSym *msyms;
static unsigned msym_cap;      /* power of two, open addressing */
static char *msym_text;

static uint32_t str_hash(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) h = (h ^ (uint8_t)*s++) * 16777619u;
    return h ? h : 1;
}

static int load_main_symbols(void) {
    FILE *f = fopen("syms.txt", "rb");
    if (!f) { plat_log("ndsrc: syms.txt missing\n"); return -1; }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    msym_text = malloc(len + 1);
    if (!msym_text || fread(msym_text, 1, len, f) != (size_t)len) { fclose(f); return -1; }
    fclose(f);
    msym_text[len] = 0;
    unsigned lines = 0;
    for (long i = 0; i < len; i++) lines += msym_text[i] == '\n';
    for (msym_cap = 1024; msym_cap < lines * 2; msym_cap <<= 1) {}
    msyms = calloc(msym_cap, sizeof *msyms);
    if (!msyms) return -1;
    for (char *p = msym_text; *p;) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        char *sp = strchr(p, ' ');
        if (sp) {
            *sp = 0;
            HSym s = { str_hash(sp + 1), (uint32_t)strtoul(p, NULL, 16), sp + 1 };
            unsigned i = s.hash & (msym_cap - 1);
            while (msyms[i].hash) i = (i + 1) & (msym_cap - 1);
            msyms[i] = s;
        }
        if (!nl) break;
        p = nl + 1;
    }
    return 0;
}

static uint32_t main_symbol(const char *name) {
    uint32_t h = str_hash(name);
    for (unsigned i = h & (msym_cap - 1); msyms[i].hash; i = (i + 1) & (msym_cap - 1))
        if (msyms[i].hash == h && !strcmp(msyms[i].name, name)) return msyms[i].addr;
    return 0;
}

/* ---- loaded overlay objects ---- */
typedef struct {
    uint8_t *mem;                     /* relocated sections */
    uint32_t size;
    const NdsFnEntry *table;
    unsigned n;
    Sym *syms; unsigned nsyms;        /* for other objects that link against this one */
    char *strtab;
    uint32_t *secbase;                /* runtime address of each section (0 = not loaded) */
    uint32_t deps[4];                 /* bitset over nds_overlays indices: objects used */
} Loaded;

#define GRAVE 32
static struct { void *mem; uint64_t frame; } grave[GRAVE];

#define MAX_OVL 256
static Loaded *loaded[MAX_OVL];
static int sym_ready;

static int find_index(uint32_t id) {
    for (unsigned i = 0; i < nds_overlays_n && i < MAX_OVL; i++)
        if (nds_overlays[i].id == id) return (int)i;
    return -1;
}


static void unload(unsigned i) {
    Loaded *l = loaded[i];
    if (!l) return;
    loaded[i] = NULL;
    /* anything linked against this object goes too */
    for (unsigned j = 0; j < MAX_OVL; j++)
        if (loaded[j] && (loaded[j]->deps[i >> 5] >> (i & 31) & 1)) unload(j);
    /* The code may still be on the C stack (the call that replaced the overlay in DS RAM
     * has not returned yet), so its memory is freed a couple of frames later. */
    for (unsigned g = 0; g < GRAVE; g++)
        if (!grave[g].mem) { grave[g].mem = l->mem; grave[g].frame = plat_frame_count(); l->mem = NULL; break; }
    free(l->mem); free(l->syms); free(l->strtab); free(l->secbase); free(l);
}

static void reap(void) {
    for (unsigned g = 0; g < GRAVE; g++)
        if (grave[g].mem && plat_frame_count() > grave[g].frame + 2) { free(grave[g].mem); grave[g].mem = NULL; }
}

static int still_in_ram(unsigned i) {
    const NdsOverlay *o = &nds_overlays[i];
    const uint8_t *p = nds_mem_ptr(o->base, NDS_OVL_SIG_BYTES);
    return p && nds_ovl_hash(p) == o->hash;
}

static int load(unsigned index);

static uint32_t loaded_symbol(Loaded *self, const char *name) {
    /* fn_oNNN_... lives in overlay NNN */
    if (!strncmp(name, "fn_o", 4) || !strncmp(name, "nds_dispatch_o", 14)) {
        const char *d = name + (name[3] == 'o' ? 4 : 14);
        int idx = find_index((uint32_t)atoi(d));
        if (idx < 0) return 0;
        if (!loaded[idx] && load((unsigned)idx)) return 0;
        Loaded *o = loaded[idx];
        self->deps[idx >> 5] |= 1u << (idx & 31);
        for (unsigned k = 0; k < o->nsyms; k++) {
            Sym *s = &o->syms[k];
            if (s->shndx == SHN_UNDEF || (s->info >> 4) == 0) continue;   /* skip locals */
            if (!strcmp(o->strtab + s->name, name))
                return s->shndx == SHN_ABS ? s->value : o->secbase[s->shndx] + s->value;
        }
        return 0;
    }
    return main_symbol(name);
}

static int load(unsigned index) {
    char path[64];
    const NdsOverlay *ov = &nds_overlays[index];
    snprintf(path, sizeof path, "ovl/o%03u.o", (unsigned)ov->id);
    FILE *f = fopen(path, "rb");
    if (!f) { plat_log("ndsrc: %s missing\n", path); return -1; }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *file = malloc(len);
    if (!file || fread(file, 1, len, f) != (size_t)len) { fclose(f); free(file); return -1; }
    fclose(f);

    Ehdr *eh = (Ehdr *)file;
    Shdr *sh = (Shdr *)(file + eh->shoff);
    Loaded *l = calloc(1, sizeof *l);
    l->secbase = calloc(eh->shnum, sizeof *l->secbase);

    /* lay out the allocated sections in one block */
    uint32_t total = 0;
    for (unsigned k = 0; k < eh->shnum; k++) {
        if (!(sh[k].flags & SHF_ALLOC) || !sh[k].size) continue;
        uint32_t al = sh[k].addralign ? sh[k].addralign : 1;
        total = (total + al - 1) & ~(al - 1);
        l->secbase[k] = total;
        total += sh[k].size;
    }
    l->mem = memalign(64, total ? total : 4);
    if (!l->mem) {
        /* make room: graphics caches are rebuilt on demand, old overlay code is not running
         * any more once the game loads another overlay over it */
        ge3d_free_caches();
        ge2d_free_caches();
        for (unsigned g = 0; g < GRAVE; g++) if (grave[g].mem) { free(grave[g].mem); grave[g].mem = NULL; }
        l->mem = memalign(64, total ? total : 4);
    }
    l->size = total;
    if (!l->mem) {
        plat_log("ndsrc: no memory for overlay %u (%u bytes)\n", (unsigned)ov->id, (unsigned)total);
        free(file); free(l->secbase); free(l);
        return -1;
    }
    for (unsigned k = 0; k < eh->shnum; k++) {
        if (!(sh[k].flags & SHF_ALLOC) || !sh[k].size) continue;
        l->secbase[k] += (uint32_t)l->mem;
        if (sh[k].type == SHT_NOBITS) memset((void *)l->secbase[k], 0, sh[k].size);
        else memcpy((void *)l->secbase[k], file + sh[k].offset, sh[k].size);
    }

    /* symbol table: kept so other overlays can link against this one */
    for (unsigned k = 0; k < eh->shnum; k++) {
        if (sh[k].type != SHT_SYMTAB) continue;
        l->nsyms = sh[k].size / sizeof(Sym);
        l->syms = malloc(sh[k].size);
        memcpy(l->syms, file + sh[k].offset, sh[k].size);
        Shdr *st = &sh[sh[k].link];
        l->strtab = malloc(st->size);
        memcpy(l->strtab, file + st->offset, st->size);
    }
    loaded[index] = l;   /* visible now: two overlays may refer to each other */

    /* resolve undefined symbols once */
    uint32_t *symval = calloc(l->nsyms ? l->nsyms : 1, 4);
    int bad = 0;
    for (unsigned k = 1; k < l->nsyms; k++) {
        Sym *s = &l->syms[k];
        if (s->shndx == SHN_UNDEF) {
            symval[k] = loaded_symbol(l, l->strtab + s->name);
            if (!symval[k]) { plat_log("ndsrc: o%03u: undefined %s\n", (unsigned)ov->id, l->strtab + s->name); bad = 1; }
        } else if (s->shndx == SHN_ABS) symval[k] = s->value;
        else if (s->shndx == SHN_COMMON) { plat_log("ndsrc: common symbol %s\n", l->strtab + s->name); bad = 1; }
        else if (s->shndx < eh->shnum) symval[k] = l->secbase[s->shndx] + s->value;
    }

    /* relocate */
    for (unsigned k = 0; k < eh->shnum && !bad; k++) {
        if (sh[k].type != SHT_REL || !l->secbase[sh[k].info]) continue;
        uint32_t target = l->secbase[sh[k].info];
        Rel *r = (Rel *)(file + sh[k].offset);
        unsigned nr = sh[k].size / sizeof(Rel);
        uint32_t *hi[64]; unsigned nhi = 0;   /* HI16s waiting for their LO16 */
        for (unsigned j = 0; j < nr; j++) {
            uint32_t *w = (uint32_t *)(target + r[j].offset);
            uint32_t S = symval[r[j].info >> 8], type = r[j].info & 0xFF;
            switch (type) {
            case R_MIPS_NONE: break;
            case R_MIPS_32: *w += S; break;
            case R_MIPS_26: {
                uint32_t a = (*w & 0x3FFFFFFu) << 2;
                uint32_t dst = (a | ((uint32_t)w & 0xF0000000u)) + S;
                *w = (*w & 0xFC000000u) | ((dst >> 2) & 0x3FFFFFFu);
                break;
            }
            case R_MIPS_HI16:
                if (nhi < 64) hi[nhi++] = w;
                else bad = 1;
                break;
            case R_MIPS_LO16: {
                int32_t lo = (int16_t)(*w & 0xFFFF);
                for (unsigned h = 0; h < nhi; h++) {
                    uint32_t ahl = ((*hi[h] & 0xFFFFu) << 16) + lo;
                    uint32_t v = S + ahl;
                    *hi[h] = (*hi[h] & 0xFFFF0000u) | (((v + 0x8000u) >> 16) & 0xFFFFu);
                }
                nhi = 0;
                *w = (*w & 0xFFFF0000u) | ((S + lo) & 0xFFFFu);
                break;
            }
            default:
                plat_log("ndsrc: o%03u: relocation type %u not handled\n", (unsigned)ov->id, (unsigned)type);
                bad = 1;
            }
        }
    }
    free(symval);
    free(file);
    if (bad) { unload(index); return -1; }

    char tab[32];
    snprintf(tab, sizeof tab, "nds_dispatch_o%03u", (unsigned)ov->id);
    uint32_t t = 0, tn = 0;
    for (unsigned k = 1; k < l->nsyms; k++) {
        const char *nm = l->strtab + l->syms[k].name;
        if (!strncmp(nm, tab, strlen(tab))) {
            uint32_t a = l->secbase[l->syms[k].shndx] + l->syms[k].value;
            if (!nm[strlen(tab)]) t = a;
            else if (!strcmp(nm + strlen(tab), "_n")) tn = a;
        }
    }
    if (!t || !tn) { plat_log("ndsrc: o%03u: no dispatch table\n", (unsigned)ov->id); unload(index); return -1; }
    l->table = (const NdsFnEntry *)t;
    l->n = *(const unsigned *)tn;

    sceKernelDcacheWritebackInvalidateAll();
    sceKernelIcacheInvalidateAll();
    plat_log("ndsrc: overlay %u code loaded (%u KB)\n", (unsigned)ov->id, (unsigned)(total >> 10));
    return 0;
}

int nds_ovl_get(unsigned index, const NdsFnEntry **table, unsigned *n) {
    if (index >= MAX_OVL) return -1;
    if (!sym_ready) {
        if (load_main_symbols()) return -1;
        /* a syms.txt from another build would link overlays to the wrong addresses */
        if (main_symbol("nds_ovl_get") != (uint32_t)nds_ovl_get) {
            plat_log("ndsrc: syms.txt does not belong to this EBOOT.PBP: copy both from the same build\n");
            plat_exit(1);
        }
        sym_ready = 1;
    }
    if (!loaded[index]) {
        /* drop objects whose overlay has left DS RAM before taking more memory */
        reap();
        for (unsigned i = 0; i < MAX_OVL && i < nds_overlays_n; i++) {
            if (!loaded[i] || still_in_ram(i)) continue;
            int needed = 0;   /* kept while an overlay still in RAM links against it */
            for (unsigned j = 0; j < MAX_OVL && !needed; j++)
                needed = loaded[j] && j != i && (loaded[j]->deps[i >> 5] >> (i & 31) & 1) && still_in_ram(j);
            if (!needed) unload(i);
        }
        if (load(index)) return -1;
    }
    *table = loaded[index]->table;
    *n = loaded[index]->n;
    return 0;
}
