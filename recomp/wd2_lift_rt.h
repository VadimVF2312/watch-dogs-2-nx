/*
 * Runtime support for C code emitted by tools/wd2_lift.py.
 *
 * Plain C with GCC vector extensions: the same text builds for x86-64 (tests)
 * and for AArch64 (Switch). Build lifted code with
 *   -fno-strict-aliasing -ffp-contract=off -fwrapv -fno-math-errno
 * AArch64 GCC fuses a*b+c by default, which would change results.
 */
#pragma once
#include <setjmp.h>
#include <stdint.h>
#include <string.h>

typedef uint8_t u8;   typedef int8_t i8;
typedef uint16_t u16; typedef int16_t i16;
typedef uint32_t u32; typedef int32_t i32;
typedef uint64_t u64; typedef int64_t i64;
typedef unsigned __int128 u128; typedef __int128 i128;

#define WD2_VEC(t) __attribute__((vector_size(16))) t
typedef union V {
    WD2_VEC(float) ps;  WD2_VEC(double) pd;
    WD2_VEC(u8) b;   WD2_VEC(u16) w;  WD2_VEC(u32) d;  WD2_VEC(u64) q;
    WD2_VEC(i8) sb;  WD2_VEC(i16) sw; WD2_VEC(i32) sd; WD2_VEC(i64) sq;
} V;

typedef struct Wd2Cpu {
    u64 r[16];                      /* rax rcx rdx rbx rsp rbp rsi rdi r8..r15 */
    struct { V lo, hi; } v[16];     /* ymm0..ymm15 */
    u64 fs_base;
    u32 mxcsr;
    u32 pad;
    u64 host_rsp;                   /* PC only, offset used by lifted_native_call.S */
} Wd2Cpu;
_Static_assert(__builtin_offsetof(Wd2Cpu, host_rsp) == 656, "lifted_native_call.S");

/*
 * Where guest memory is.
 *
 * WD2_RELOCATED: the image is an ordinary array of the program and the heaps
 * are in one arena whose base is chosen at run time, so nothing depends on a
 * particular address being free (Horizon: 39-bit space, randomised layout).
 * Otherwise (the differential test) everything has its original address.
 */
#ifdef WD2_RELOCATED
#define WD2_IMAGE_SIZE 0x67EC000u       /* image span rounded up to 16 KiB */
#define WD2_STUB_SPACE 0x200000u        /* import stub addresses follow the image */
extern u8 wd2_image_space[];
extern u64 wd2_arena_base;
#define WD2_IMAGE_BASE ((u64)(uintptr_t)wd2_image_space)
#define WD2_ARENA_SIZE 0x740000000ull   /* 29 GiB of addresses, not of memory */
static inline __attribute__((always_inline, unused)) u64 WD2_HEAP(u64 original) {
    u64 at = 0;                         /* 0 to 8 GiB: maps without a hint */
    switch (original) {
        case 0x4000000000ull: at = 0x200000000ull; break;   /* 8 GiB */
        case 0x5000000000ull: at = 0x400000000ull; break;   /* 4 GiB */
        case 0x5100000001ull: at = 0x500000001ull; break;   /* its end, + 1 */
        case 0xB000000000ull: at = 0x500000000ull; break;   /* 0xB8600000 */
        case 0xD000000000ull: at = 0x5C0000000ull; break;   /* 0xBB800000 */
        case 0xE000000000ull: at = 0x680000000ull; break;   /* 0x7D000000 */
        case 0xC000000000ull: at = 0x700000000ull; break;   /* 0x19000000 */
        case 0xC100000000ull: at = 0x720000000ull; break;   /* 0x19000000 */
        default: __builtin_trap();
    }
    return wd2_arena_base + at;
}
/* The guest tests (p >> 36) > 4 for the lower bound of the 0x50.. area. */
#define WD2_HEAP_TEST(p) ((p) >= WD2_HEAP(0x5000000000ull) ? 0x5000000000ull : 0)
#else
#ifndef WD2_IMAGE_BASE
#define WD2_IMAGE_BASE 0x200000000ull
#endif
#define WD2_HEAP(original) (original)
#define WD2_HEAP_TEST(p) (p)
#endif
#define IMG(va) (WD2_IMAGE_BASE + (va))

/* Provided by the embedder. */
void wd2_call_indirect(Wd2Cpu* c, u64 target);
void wd2_call_import(Wd2Cpu* c, u32 symbol_index);
__attribute__((noreturn)) void wd2_trap(Wd2Cpu* c, u64 va);
u64 wd2_rdtsc(void);
void wd2_cpuid(u32 leaf, u32 subleaf, u32 out[4]);   /* eax ebx ecx edx */
/* Guest setjmp: keeps the guest registers and the address of the host jmp_buf in the guest buffer. */
void wd2_setjmp_save(Wd2Cpu* c, void* host_jmp_buf);
#define WD2_SETJMP(c, jb) do { wd2_setjmp_save(c, &(jb)); (c)->r[0] = (u32)setjmp(jb); } while (0)

#define INL static inline __attribute__((always_inline, unused))

#ifdef WD2_LIFT_CHECKED
/* Test builds: validate every access, bound loops, record coverage. */
void* wd2_checked_ptr(u64 a, unsigned size, int write);
u64 wd2_aligned16(u64 a);   /* movaps & co. fault on misaligned addresses */
void* wd2_atomic_ptr(u64 a, unsigned size);
void wd2_check_return(u64 rsp, u64 expected);
void wd2_loop_tick(void);
void wd2_cov_hit(u32 point);
#define RP(a, n) wd2_checked_ptr((a), (n), 0)
#define WP(a, n) wd2_checked_ptr((a), (n), 1)
#define A16(a) wd2_aligned16(a)
#define AP(a, n) wd2_atomic_ptr((a), (n))
/* Lifted code returns through C; notice when the guest smashed its return address. */
#define ENTER() const u64 ret_ = *(u64*)RP(c->r[4], 8)
#define RET_CHECK() wd2_check_return(rsp, ret_)
#define LOOP() wd2_loop_tick()
#define COV(i) wd2_cov_hit(i)
#else
#define RP(a, n) ((void*)(uintptr_t)(a))
#define WP(a, n) ((void*)(uintptr_t)(a))
#define A16(a) (a)
#define AP(a, n) WP(a, n)
#define ENTER() ((void)0)
#define RET_CHECK() ((void)0)
#define LOOP() ((void)0)
#define COV(i) ((void)0)
#endif

/*
 * x86 is TSO, AArch64 is not. Loads must not pass later accesses and stores
 * must not pass earlier ones, so non-stack accesses carry barriers. The stack
 * (S variants) is treated as thread-private. WD2_NO_TSO removes the barriers.
 */
#if defined(__aarch64__) && !defined(WD2_NO_TSO)
#define LD_FENCE() __asm__ __volatile__("dmb ishld" ::: "memory")
#define ST_FENCE() __asm__ __volatile__("dmb ish" ::: "memory")
#else
#define LD_FENCE() __asm__ __volatile__("" ::: "memory")
#define ST_FENCE() __asm__ __volatile__("" ::: "memory")
#endif

#define WD2_MEM(sfx, T, n) \
    INL T LDS##sfx(u64 a) { T v; memcpy(&v, RP(a, n), n); return v; } \
    INL void STS##sfx(u64 a, T v) { memcpy(WP(a, n), &v, n); } \
    INL T LD##sfx(u64 a) { T v; memcpy(&v, RP(a, n), n); LD_FENCE(); return v; } \
    INL void ST##sfx(u64 a, T v) { ST_FENCE(); memcpy(WP(a, n), &v, n); }
WD2_MEM(1, u8, 1)
WD2_MEM(2, u16, 2)
WD2_MEM(4, u32, 4)
WD2_MEM(8, u64, 8)
WD2_MEM(16, V, 16)

static const V VZ = {.q = {0, 0}};
INL V vq(u64 a) { V r = {.q = {a, 0}}; return r; }
INL V vqq(u64 a, u64 b) { V r = {.q = {a, b}}; return r; }
INL u8 parity8(u64 v) { return !__builtin_parity((unsigned)(v & 0xff)); }

/*
 * ---- locked operations ----
 * x86 allows misaligned ones, AArch64 (the A57 at least) raises an alignment
 * fault. The game has not been seen to need them; a crash here means it does.
 */
#define WD2_ATOM(sfx, T, n) \
    INL T XADD##sfx(u64 a, T v) { return __atomic_fetch_add((T*)AP(a, n), v, __ATOMIC_SEQ_CST); } \
    INL T XCHG##sfx(u64 a, T v) { return __atomic_exchange_n((T*)AP(a, n), v, __ATOMIC_SEQ_CST); } \
    INL T XOR_##sfx(u64 a, T v) { return __atomic_fetch_xor((T*)AP(a, n), v, __ATOMIC_SEQ_CST); } \
    INL T XORR##sfx(u64 a, T v) { return __atomic_fetch_or((T*)AP(a, n), v, __ATOMIC_SEQ_CST); } \
    INL T XAND##sfx(u64 a, T v) { return __atomic_fetch_and((T*)AP(a, n), v, __ATOMIC_SEQ_CST); } \
    /* Returns the old value; it equals `e` exactly when the swap happened. */ \
    INL T CAS##sfx(u64 a, T e, T v) { \
        __atomic_compare_exchange_n((T*)AP(a, n), &e, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); \
        return e; }
WD2_ATOM(1, u8, 1)
WD2_ATOM(2, u16, 2)
WD2_ATOM(4, u32, 4)
WD2_ATOM(8, u64, 8)

INL u8 CAS16B(u64 a, u64* lo, u64* hi, u64 nlo, u64 nhi) {
    u64* p = (u64*)AP(a, 16);
#if defined(__aarch64__)
    u64 l, h; u32 fail;
    do {
        __asm__ __volatile__("ldaxp %0, %1, %2" : "=&r"(l), "=&r"(h) : "Q"(*(u128*)p) : "memory");
        const int same = l == *lo && h == *hi;
        /* Write the old value back on mismatch so the 128-bit read is atomic. */
        __asm__ __volatile__("stlxp %w0, %2, %3, %1"
                             : "=&r"(fail), "=Q"(*(u128*)p)
                             : "r"(same ? nlo : l), "r"(same ? nhi : h) : "memory");
    } while (fail);
    __asm__ __volatile__("dmb ish" ::: "memory");
    const u8 ok = l == *lo && h == *hi;
    *lo = l; *hi = h;
    return ok;
#else
    u8 ok;
    __asm__ __volatile__("lock cmpxchg16b %1; sete %0"
                         : "=q"(ok), "+m"(*(u128*)p), "+a"(*lo), "+d"(*hi)
                         : "b"(nlo), "c"(nhi) : "memory", "cc");
    return ok;
#endif
}

/* ---- floating-point environment: rounding, flush-to-zero ------------------- */
INL void SET_MXCSR(Wd2Cpu* c, u32 v) {
    c->mxcsr = v;
#if defined(WD2_LIFT_CHECKED)
#elif defined(__aarch64__)
    /* MXCSR.RC: nearest, down, up, zero; FPCR.RMode: nearest, up, down, zero. */
    static const u8 mode[4] = {0, 2, 1, 3};
    const u64 fpcr = (u64)mode[v >> 13 & 3] << 22 | (v & 0x8040 ? 1ull << 24 : 0);
    __asm__ __volatile__("msr fpcr, %0" :: "r"(fpcr));
#elif defined(__SSE__)
    __asm__ __volatile__("ldmxcsr %0" :: "m"(v));
#endif
}
INL u32 GET_MXCSR(Wd2Cpu* c) {
#if defined(__SSE__) && !defined(WD2_LIFT_CHECKED)
    __asm__ __volatile__("stmxcsr %0" : "=m"(c->mxcsr));
#endif
    return c->mxcsr;
}

/* ---- conversions: x86 returns "integer indefinite" where ARM saturates ---- */
INL u32 cvtt_d2i32(double v) { return (v > -2147483649.0 && v < 2147483648.0) ? (u32)(i32)v : 0x80000000u; }
INL u32 cvtt_f2i32(float v) { return (v >= -2147483648.0f && v < 2147483648.0f) ? (u32)(i32)v : 0x80000000u; }
INL u64 cvtt_d2i64(double v) { return (v >= -9223372036854775808.0 && v < 9223372036854775808.0) ? (u64)(i64)v : 1ull << 63; }
INL u64 cvtt_f2i64(float v) { return (v >= -9223372036854775808.0f && v < 9223372036854775808.0f) ? (u64)(i64)v : 1ull << 63; }

INL float rnd_f(float v, int m) {
    switch (m & 7) {
    case 0: return __builtin_roundevenf(v);
    case 1: return __builtin_floorf(v);
    case 2: return __builtin_ceilf(v);
    case 3: return __builtin_truncf(v);
    default: return __builtin_nearbyintf(v);
    }
}
INL double rnd_d(double v, int m) {
    switch (m & 7) {
    case 0: return __builtin_roundeven(v);
    case 1: return __builtin_floor(v);
    case 2: return __builtin_ceil(v);
    case 3: return __builtin_trunc(v);
    default: return __builtin_nearbyint(v);
    }
}

/* ---- vector operations, named after the instruction without its 'v' ------- */
#define VBIN(name, expr) INL V o_##name(V a, V b) { V r; expr; return r; }
#define LANES(n) for (int i = 0; i < (n); i++)

VBIN(addps, r.ps = a.ps + b.ps) VBIN(subps, r.ps = a.ps - b.ps)
VBIN(mulps, r.ps = a.ps * b.ps) VBIN(divps, r.ps = a.ps / b.ps)
VBIN(addpd, r.pd = a.pd + b.pd) VBIN(subpd, r.pd = a.pd - b.pd)
VBIN(mulpd, r.pd = a.pd * b.pd) VBIN(divpd, r.pd = a.pd / b.pd)
VBIN(addss, r = a; r.ps[0] = a.ps[0] + b.ps[0]) VBIN(subss, r = a; r.ps[0] = a.ps[0] - b.ps[0])
VBIN(mulss, r = a; r.ps[0] = a.ps[0] * b.ps[0]) VBIN(divss, r = a; r.ps[0] = a.ps[0] / b.ps[0])
VBIN(addsd, r = a; r.pd[0] = a.pd[0] + b.pd[0]) VBIN(subsd, r = a; r.pd[0] = a.pd[0] - b.pd[0])
VBIN(mulsd, r = a; r.pd[0] = a.pd[0] * b.pd[0]) VBIN(divsd, r = a; r.pd[0] = a.pd[0] / b.pd[0])
/* min/max return the second operand for NaN and for equal zeros. */
VBIN(minss, r = a; r.ps[0] = a.ps[0] < b.ps[0] ? a.ps[0] : b.ps[0])
VBIN(maxss, r = a; r.ps[0] = a.ps[0] > b.ps[0] ? a.ps[0] : b.ps[0])
VBIN(minsd, r = a; r.pd[0] = a.pd[0] < b.pd[0] ? a.pd[0] : b.pd[0])
VBIN(maxsd, r = a; r.pd[0] = a.pd[0] > b.pd[0] ? a.pd[0] : b.pd[0])
INL V sel(V m, V a, V b) { V r; r.q = (a.q & m.q) | (b.q & ~m.q); return r; }
VBIN(minps, V m; m.sd = a.ps < b.ps; r = sel(m, a, b)) VBIN(maxps, V m; m.sd = a.ps > b.ps; r = sel(m, a, b))
VBIN(minpd, V m; m.sq = a.pd < b.pd; r = sel(m, a, b)) VBIN(maxpd, V m; m.sq = a.pd > b.pd; r = sel(m, a, b))
VBIN(sqrtss, r = a; r.ps[0] = __builtin_sqrtf(b.ps[0])) VBIN(sqrtsd, r = a; r.pd[0] = __builtin_sqrt(b.pd[0]))
#if defined(__SSE__) && !defined(WD2_LIFT_CHECKED)
/* A PC build is compared with the original code: use the same estimates. */
#define EST_RSQRTPS(a) __builtin_ia32_rsqrtps((a).ps)
#define EST_RCPPS(a) __builtin_ia32_rcpps((a).ps)
#else
/* The hardware estimates are only 12 bits accurate and differ between CPUs. */
INL WD2_VEC(float) est_rsqrt(V a) { V r; LANES(4) r.ps[i] = 1.0f / __builtin_sqrtf(a.ps[i]); return r.ps; }
INL WD2_VEC(float) est_rcp(V a) { V r; LANES(4) r.ps[i] = 1.0f / a.ps[i]; return r.ps; }
#define EST_RSQRTPS(a) est_rsqrt(a)
#define EST_RCPPS(a) est_rcp(a)
#endif
VBIN(rsqrtss, V e; e.ps = EST_RSQRTPS(b); r = a; r.d[0] = e.d[0]) VBIN(rcpss, V e; e.ps = EST_RCPPS(b); r = a; r.d[0] = e.d[0])
VBIN(cvtss2sd, r = a; r.pd[0] = (double)b.ps[0]) VBIN(cvtsd2ss, r = a; r.ps[0] = (float)b.pd[0])
VBIN(addsubps, r.ps = a.ps + b.ps; r.ps[0] = a.ps[0] - b.ps[0]; r.ps[2] = a.ps[2] - b.ps[2])
VBIN(haddps, r.ps[0] = a.ps[0] + a.ps[1]; r.ps[1] = a.ps[2] + a.ps[3];
             r.ps[2] = b.ps[0] + b.ps[1]; r.ps[3] = b.ps[2] + b.ps[3])
VBIN(haddpd, r.pd[0] = a.pd[0] + a.pd[1]; r.pd[1] = b.pd[0] + b.pd[1])

VBIN(and, r.q = a.q & b.q) VBIN(or, r.q = a.q | b.q) VBIN(xor, r.q = a.q ^ b.q) VBIN(andn, r.q = ~a.q & b.q)

VBIN(unpcklps, r.d[0] = a.d[0]; r.d[1] = b.d[0]; r.d[2] = a.d[1]; r.d[3] = b.d[1])
VBIN(unpckhps, r.d[0] = a.d[2]; r.d[1] = b.d[2]; r.d[2] = a.d[3]; r.d[3] = b.d[3])
VBIN(unpcklpd, r = vqq(a.q[0], b.q[0])) VBIN(unpckhpd, r = vqq(a.q[1], b.q[1]))
VBIN(punpcklbw, LANES(8) { r.b[2*i] = a.b[i]; r.b[2*i+1] = b.b[i]; })
VBIN(punpckhbw, LANES(8) { r.b[2*i] = a.b[i+8]; r.b[2*i+1] = b.b[i+8]; })
VBIN(punpcklwd, LANES(4) { r.w[2*i] = a.w[i]; r.w[2*i+1] = b.w[i]; })
VBIN(punpckhwd, LANES(4) { r.w[2*i] = a.w[i+4]; r.w[2*i+1] = b.w[i+4]; })
VBIN(movhlps, r = vqq(b.q[1], a.q[1])) VBIN(movlhps, r = vqq(a.q[0], b.q[0]))
VBIN(movss, r = a; r.d[0] = b.d[0]) VBIN(movsd, r = vqq(b.q[0], a.q[1]))

VBIN(paddb, r.b = a.b + b.b) VBIN(paddw, r.w = a.w + b.w) VBIN(paddd, r.d = a.d + b.d) VBIN(paddq, r.q = a.q + b.q)
VBIN(psubb, r.b = a.b - b.b) VBIN(psubw, r.w = a.w - b.w) VBIN(psubd, r.d = a.d - b.d) VBIN(psubq, r.q = a.q - b.q)
VBIN(pmulld, r.d = a.d * b.d) VBIN(pmullw, r.w = a.w * b.w)
VBIN(pmulhw, LANES(8) r.w[i] = (u16)(((i32)a.sw[i] * b.sw[i]) >> 16))
VBIN(pmuludq, r = vqq((u64)a.d[0] * b.d[0], (u64)a.d[2] * b.d[2]))
VBIN(pcmpeqb, r.sb = a.b == b.b) VBIN(pcmpeqw, r.sw = a.w == b.w)
VBIN(pcmpeqd, r.sd = a.d == b.d) VBIN(pcmpeqq, r.sq = a.q == b.q)
VBIN(pcmpgtb, r.sb = a.sb > b.sb) VBIN(pcmpgtw, r.sw = a.sw > b.sw)
VBIN(pcmpgtd, r.sd = a.sd > b.sd) VBIN(pcmpgtq, r.sq = a.sq > b.sq)
#define VMM(name, f, n, op) VBIN(name, LANES(n) r.f[i] = a.f[i] op b.f[i] ? a.f[i] : b.f[i])
VMM(pmaxsw, sw, 8, >) VMM(pminsw, sw, 8, <) VMM(pmaxuw, w, 8, >) VMM(pminuw, w, 8, <)
VMM(pmaxsd, sd, 4, >) VMM(pminsd, sd, 4, <) VMM(pmaxud, d, 4, >) VMM(pminud, d, 4, <)
VMM(pmaxub, b, 16, >) VMM(pminub, b, 16, <)
VBIN(pavgb, LANES(16) r.b[i] = (u8)((a.b[i] + b.b[i] + 1) >> 1))
VBIN(pavgw, LANES(8) r.w[i] = (u16)((a.w[i] + b.w[i] + 1) >> 1))
INL i32 clampi(i32 v, i32 lo, i32 hi) { return v < lo ? lo : v > hi ? hi : v; }
VBIN(paddusw, LANES(8) r.w[i] = (u16)clampi((i32)a.w[i] + b.w[i], 0, 65535))
VBIN(packuswb, LANES(8) { r.b[i] = (u8)clampi(a.sw[i], 0, 255); r.b[i+8] = (u8)clampi(b.sw[i], 0, 255); })
VBIN(packsswb, LANES(8) { r.b[i] = (u8)clampi(a.sw[i], -128, 127); r.b[i+8] = (u8)clampi(b.sw[i], -128, 127); })
VBIN(packssdw, LANES(4) { r.w[i] = (u16)clampi(a.sd[i], -32768, 32767); r.w[i+4] = (u16)clampi(b.sd[i], -32768, 32767); })
VBIN(pmaddubsw, LANES(8) r.w[i] = (u16)clampi((i32)a.b[2*i] * b.sb[2*i] + (i32)a.b[2*i+1] * b.sb[2*i+1], -32768, 32767))
VBIN(phaddd, r.d[0] = a.d[0] + a.d[1]; r.d[1] = a.d[2] + a.d[3]; r.d[2] = b.d[0] + b.d[1]; r.d[3] = b.d[2] + b.d[3])
VBIN(phaddw, LANES(4) { r.w[i] = a.w[2*i] + a.w[2*i+1]; r.w[i+4] = b.w[2*i] + b.w[2*i+1]; })
VBIN(pshufb, LANES(16) r.b[i] = (b.b[i] & 0x80) ? 0 : a.b[b.b[i] & 15])
VBIN(permilpsv, LANES(4) r.d[i] = a.d[b.d[i] & 3])

/* Shifts: the count is the low 64 bits of the second operand. */
#define VSH(name, f, w_, expr_big, op) VBIN(name, const u64 n = b.q[0]; if (n >= w_) { expr_big; } else r.f = a.f op (int)n)
VSH(psllw, w, 16, r = VZ, <<) VSH(pslld, d, 32, r = VZ, <<) VSH(psllq, q, 64, r = VZ, <<)
VSH(psrlw, w, 16, r = VZ, >>) VSH(psrld, d, 32, r = VZ, >>) VSH(psrlq, q, 64, r = VZ, >>)
VSH(psraw, sw, 16, r.sw = a.sw >> 15, >>) VSH(psrad, sd, 32, r.sd = a.sd >> 31, >>)

#define VUN(name, expr) INL V o_##name(V a) { V r; expr; return r; }
VUN(mov, r = a)
VUN(sqrtps, LANES(4) r.ps[i] = __builtin_sqrtf(a.ps[i]))
VUN(rsqrtps, r.ps = EST_RSQRTPS(a))
VUN(rcpps, r.ps = EST_RCPPS(a))
VUN(cvtdq2ps, LANES(4) r.ps[i] = (float)a.sd[i])
VUN(cvttps2dq, LANES(4) r.d[i] = cvtt_f2i32(a.ps[i]))
VUN(cvtps2dq, LANES(4) r.d[i] = cvtt_f2i32(__builtin_nearbyintf(a.ps[i])))
VUN(movshdup, r.d[0] = r.d[1] = a.d[1]; r.d[2] = r.d[3] = a.d[3])
VUN(movsldup, r.d[0] = r.d[1] = a.d[0]; r.d[2] = r.d[3] = a.d[2])
VUN(movddup, r = vqq(a.q[0], a.q[0]))
VUN(broadcastss, r.d[0] = r.d[1] = r.d[2] = r.d[3] = a.d[0])
VUN(pabsd, LANES(4) r.d[i] = a.sd[i] < 0 ? 0u - a.d[i] : a.d[i])
/* 128-bit forms only. */
VUN(cvtps2pd, r.pd[0] = a.ps[0]; r.pd[1] = a.ps[1])
VUN(cvtpd2ps, r = VZ; r.ps[0] = (float)a.pd[0]; r.ps[1] = (float)a.pd[1])
VUN(cvttpd2dq, r = VZ; r.d[0] = cvtt_d2i32(a.pd[0]); r.d[1] = cvtt_d2i32(a.pd[1]))
VUN(cvtdq2pd, r.pd[0] = a.sd[0]; r.pd[1] = a.sd[1])
VUN(pmovzxbw, LANES(8) r.w[i] = a.b[i]) VUN(pmovsxbw, LANES(8) r.sw[i] = a.sb[i])
VUN(pmovzxbd, LANES(4) r.d[i] = a.b[i]) VUN(pmovsxbd, LANES(4) r.sd[i] = a.sb[i])
VUN(pmovzxbq, LANES(2) r.q[i] = a.b[i]) VUN(pmovzxwq, LANES(2) r.q[i] = a.w[i])
VUN(pmovzxwd, LANES(4) r.d[i] = a.w[i]) VUN(pmovsxwd, LANES(4) r.sd[i] = a.sw[i])
VUN(pmovzxdq, LANES(2) r.q[i] = a.d[i]) VUN(pmovsxdq, LANES(2) r.sq[i] = a.sd[i])
VUN(cvtph2ps, LANES(4) { _Float16 h; u16 t = a.w[i]; memcpy(&h, &t, 2); r.ps[i] = (float)h; })
VUN(cvtps2ph, r = VZ; LANES(4) { _Float16 h = (_Float16)a.ps[i]; u16 t; memcpy(&t, &h, 2); r.w[i] = t; })

#define VUI(name, expr) INL V o_##name(V a, int m) { V r; expr; return r; }
VUI(pshufd, LANES(4) r.d[i] = a.d[(m >> (2*i)) & 3])
VUI(pshuflw, r = a; LANES(4) r.w[i] = a.w[(m >> (2*i)) & 3])
VUI(pshufhw, r = a; LANES(4) r.w[i+4] = a.w[4 + ((m >> (2*i)) & 3)])
VUI(permilpd, r = vqq(a.q[m & 1], a.q[(m >> 1) & 1]))
VUI(roundps, LANES(4) r.ps[i] = rnd_f(a.ps[i], m)) VUI(roundpd, LANES(2) r.pd[i] = rnd_d(a.pd[i], m))
VUI(pslldq, LANES(16) r.b[i] = i >= m ? a.b[(i - m) & 15] : 0)
VUI(psrldq, LANES(16) r.b[i] = i + m < 16 ? a.b[(i + m) & 15] : 0)

#define VBI(name, expr) INL V o_##name(V a, V b, int m) { V r; expr; return r; }
VBI(shufps, r.d[0] = a.d[m & 3]; r.d[1] = a.d[(m >> 2) & 3]; r.d[2] = b.d[(m >> 4) & 3]; r.d[3] = b.d[(m >> 6) & 3])
VBI(shufpd, r = vqq(a.q[m & 1], b.q[(m >> 1) & 1]))
VBI(blendps, LANES(4) r.d[i] = (m >> i) & 1 ? b.d[i] : a.d[i])
VBI(blendpd, LANES(2) r.q[i] = (m >> i) & 1 ? b.q[i] : a.q[i])
VBI(pblendw, LANES(8) r.w[i] = (m >> i) & 1 ? b.w[i] : a.w[i])
VBI(insertps, r = a; r.d[(m >> 4) & 3] = b.d[(m >> 6) & 3]; LANES(4) if ((m >> i) & 1) r.d[i] = 0)
VBI(palignr, LANES(16) { const int k = i + m; r.b[i] = k < 16 ? b.b[k & 15] : k < 32 ? a.b[k & 15] : 0; })
VBI(roundss, r = a; r.ps[0] = rnd_f(b.ps[0], m)) VBI(roundsd, r = a; r.pd[0] = rnd_d(b.pd[0], m))
VBI(dpps, float t[4]; LANES(4) t[i] = (m >> (4 + i)) & 1 ? a.ps[i] * b.ps[i] : 0.0f;
          const float s = (t[0] + t[1]) + (t[2] + t[3]); LANES(4) r.ps[i] = (m >> i) & 1 ? s : 0.0f)

#define CMP_BODY(f, s) \
    switch (m) { \
    case 0: r.s = a.f == b.f; break; \
    case 1: r.s = a.f < b.f; break; \
    case 2: r.s = a.f <= b.f; break; \
    case 3: r.s = (a.f != a.f) | (b.f != b.f); break; \
    case 4: r.s = a.f != b.f; break; \
    case 5: r.s = ~(a.f < b.f); break; \
    case 6: r.s = ~(a.f <= b.f); break; \
    default: r.s = (a.f == a.f) & (b.f == b.f); break; \
    }
VBI(cmpps, CMP_BODY(ps, sd)) VBI(cmppd, CMP_BODY(pd, sq))
VBI(cmpss, V t = o_cmpps(a, b, m); r = a; r.d[0] = t.d[0])
VBI(cmpsd, V t = o_cmppd(a, b, m); r = vqq(t.q[0], a.q[1]))

INL V o_blendvps(V a, V b, V m) { V t; t.sd = m.sd >> 31; return sel(t, b, a); }
INL V o_blendvpd(V a, V b, V m) { V t; t.sq = m.sq >> 63; return sel(t, b, a); }
INL V o_pblendvb(V a, V b, V m) { V t; t.sb = m.sb >> 7; return sel(t, b, a); }
INL u32 o_movmskps(V a) { return (a.d[0] >> 31) | (a.d[1] >> 31) << 1 | (a.d[2] >> 31) << 2 | (a.d[3] >> 31) << 3; }
INL u32 o_movmskpd(V a) { return (u32)(a.q[0] >> 63) | (u32)(a.q[1] >> 63) << 1; }
INL u32 o_pmovmskb(V a) { u32 r = 0; LANES(16) r |= (u32)(a.b[i] >> 7) << i; return r; }

/* ---- scalar helpers ------------------------------------------------------- */
INL u64 bextr64(u64 v, u64 ctl) {
    const u32 s = ctl & 0xff, n = (ctl >> 8) & 0xff;
    v = s < 64 ? v >> s : 0;
    return n < 64 ? v & ((1ull << n) - 1) : v;
}
