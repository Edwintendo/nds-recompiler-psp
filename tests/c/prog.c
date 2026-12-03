/* Compiler-generated test program: exercises the code shapes a C compiler emits
 * (switch tables, function pointers, recursion, structs, 64-bit math, division helpers). */
typedef unsigned int u32;
typedef int s32;
typedef unsigned long long u64;
typedef unsigned char u8;
typedef unsigned short u16;

#define OUT ((volatile u32 *)0x02100000)
#ifdef MIXED
#define TH __attribute__((target("thumb")))
#else
#define TH
#endif

/* --- runtime helpers the compiler may call --- */
void *memcpy(void *d, const void *s, unsigned n) { u8 *a = d; const u8 *b = s; while (n--) *a++ = *b++; return d; }
void *memset(void *d, int c, unsigned n) { u8 *a = d; while (n--) *a++ = (u8)c; return d; }
u32 __aeabi_uidiv(u32 n, u32 d) {
    u32 q = 0, r = 0;
    for (int i = 31; i >= 0; i--) { r = (r << 1) | ((n >> i) & 1); if (r >= d) { r -= d; q |= 1u << i; } }
    return q;
}
s32 __aeabi_idiv(s32 n, s32 d) {
    int neg = (n < 0) ^ (d < 0);
    u32 q = __aeabi_uidiv(n < 0 ? -(u32)n : (u32)n, d < 0 ? -(u32)d : (u32)d);
    return neg ? -(s32)q : (s32)q;
}
typedef struct { u32 q, r; } uq;
u64 __aeabi_uidivmod(u32 n, u32 d) { u32 q = __aeabi_uidiv(n, d); return ((u64)(n - q * d) << 32) | q; }
u64 __aeabi_idivmod(s32 n, s32 d) { s32 q = __aeabi_idiv(n, d); return ((u64)(u32)(n - q * d) << 32) | (u32)q; }

/* --- tests --- */
TH static u32 fib(u32 n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }

static void isort(s32 *a, int n) {
    for (int i = 1; i < n; i++) {
        s32 k = a[i]; int j = i - 1;
        while (j >= 0 && a[j] > k) { a[j + 1] = a[j]; j--; }
        a[j + 1] = k;
    }
}

TH __attribute__((noinline)) static u32 classify(u32 x) {
    switch (x & 15) {
    case 0: return 7; case 1: return x * 3; case 2: return x ^ 0x55; case 3: return x >> 2;
    case 4: return x + 100; case 5: return ~x; case 6: return x * x; case 7: return 1;
    case 8: return x - 9; case 9: return x << 3; case 10: return x | 0xF0; default: return 42;
    }
}

typedef u32 (*op_fn)(u32, u32);
__attribute__((noinline)) static u32 op_add(u32 a, u32 b) { return a + b; }
TH __attribute__((noinline)) static u32 op_mul(u32 a, u32 b) { return a * b; }
__attribute__((noinline)) static u32 op_div(u32 a, u32 b) { return b ? a / b : 0; }
TH __attribute__((noinline)) static u32 op_mod(u32 a, u32 b) { return b ? a % b : 0; }
static op_fn ops[4] = { op_add, op_mul, op_div, op_mod };

struct obj { const struct vt *vt; s32 x, y; };
struct vt { s32 (*area)(const struct obj *); void (*move)(struct obj *, s32); };
TH static s32 rect_area(const struct obj *o) { return o->x * o->y; }
static void rect_move(struct obj *o, s32 d) { o->x += d; o->y -= d; }
static s32 tri_area(const struct obj *o) { return o->x * o->y / 2; }
TH static void tri_move(struct obj *o, s32 d) { o->x -= d * 2; }
static const struct vt rect_vt = { rect_area, rect_move }, tri_vt = { tri_area, tri_move };

TH static u32 crc32(const u8 *p, int n) {
    u32 c = 0xFFFFFFFF;
    while (n--) { c ^= *p++; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320 & -(c & 1)); }
    return ~c;
}

static s32 fixmul(s32 a, s32 b) { return (s32)(((long long)a * b) >> 12); }

u32 test_main(void) {
    u32 acc = 0;
    OUT[0] = fib(15);
    s32 arr[24];
    u32 seed = 12345;
    for (int i = 0; i < 24; i++) { seed = seed * 1103515245 + 12345; arr[i] = (s32)(seed >> 8) - 0x400000; }
    isort(arr, 24);
    for (int i = 0; i < 24; i++) OUT[1 + i] = (u32)arr[i];
    for (u32 i = 0; i < 64; i++) acc += classify(i * 7 + 3);
    OUT[30] = acc;
    for (u32 i = 0; i < 40; i++) acc = ops[i & 3](acc, i + 3) + 1;
    OUT[31] = acc;
    struct obj objs[3] = { { &rect_vt, 10, 20 }, { &tri_vt, 7, 9 }, { &rect_vt, -3, 4 } };
    s32 area = 0;
    for (int r = 0; r < 5; r++)
        for (int i = 0; i < 3; i++) { objs[i].vt->move(&objs[i], r); area += objs[i].vt->area(&objs[i]); }
    OUT[32] = (u32)area;
    OUT[33] = crc32((const u8 *)OUT, 32 * 4);
    s32 f = 0x1000;
    for (int i = 0; i < 20; i++) f = fixmul(f, 0x1199) - (s32)i * 37;
    OUT[34] = (u32)f;
    s32 sd = -987654321;
    OUT[35] = (u32)(sd / 1234) ^ (u32)(sd % 1234);
    return acc ^ OUT[33] ^ (u32)area;
}

__attribute__((section(".text.start"))) u32 _start(void) { return test_main(); }
