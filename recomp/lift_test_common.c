/* Shared by the PC and AArch64 sides, so both make identical decisions. */
#include "lift_test.h"
#include <setjmp.h>

#define COV_MAX 1000000
#define LOOP_LIMIT 100000

UndoRec wd2_undo[UNDO_MAX];
u32 wd2_undo_count;
u8 wd2_cov_total[COV_MAX];
u64 wd2_image_size;
u8* wd2_host_image = (u8*)(uintptr_t)WD2_IMAGE_BASE;
u8* wd2_host_arena = (u8*)(uintptr_t)ARENA;
u8* wd2_host_stubs = (u8*)(uintptr_t)STUBS;
static u8 cov_cur[COV_MAX];
static u32 cov_list[COV_MAX], cov_n;
static u32 loop_ticks;
static jmp_buf escape;

static __attribute__((noreturn)) void leave(int why) { longjmp(escape, why); }

void* wd2_host_ptr(u64 a) {
    if (a >= STUBS) return wd2_host_stubs + (a - STUBS);
    if (a >= ARENA) return wd2_host_arena + (a - ARENA);
    return wd2_host_image + (a - WD2_IMAGE_BASE);
}

void* wd2_checked_ptr(u64 a, unsigned n, int write) {
    if (a >= ARENA && a <= ARENA + DATA_SIZE - n) return wd2_host_ptr(a);
    if (a >= STACK_TOP - STACK_SIZE && a <= STACK_TOP - n) return wd2_host_ptr(a);
    if (a >= WD2_IMAGE_BASE && a <= WD2_IMAGE_BASE + wd2_image_size - n) {
        if (write) {
            if (a < IMG(IMAGE_RW)) leave(CASE_FAULT);
            if (wd2_undo_count == UNDO_MAX) leave(CASE_LOG);
            UndoRec* u = &wd2_undo[wd2_undo_count++];
            u->addr = a; u->size = n;
            memcpy(u->old, wd2_host_ptr(a), n);
        }
        return wd2_host_ptr(a);
    }
    if (!write && a >= STUBS && a <= STUBS + STUBS_SIZE - n) return wd2_host_ptr(a);
    leave(CASE_FAULT);
}
u64 wd2_aligned16(u64 a) { if (a & 15) leave(CASE_FAULT); return a; }
void* wd2_atomic_ptr(u64 a, unsigned n) { if (a & (n - 1)) leave(CASE_FAULT); return wd2_checked_ptr(a, n, 1); }
void wd2_check_return(u64 rsp, u64 expected) { if (*(u64*)wd2_checked_ptr(rsp, 8, 0) != expected) leave(CASE_FAULT); }
void wd2_loop_tick(void) { if (++loop_ticks > LOOP_LIMIT) leave(CASE_LOOP); }
void wd2_cov_hit(u32 i) { if (!cov_cur[i]) { cov_cur[i] = 1; cov_list[cov_n++] = i; } }
void wd2_cov_commit(void) { for (u32 i = 0; i < cov_n; i++) wd2_cov_total[cov_list[i]] = 1; }
void wd2_call_indirect(Wd2Cpu* c, u64 t) { (void)c; (void)t; leave(CASE_CALL); }
void wd2_call_import(Wd2Cpu* c, u32 s) { (void)c; (void)s; leave(CASE_CALL); }
void wd2_trap(Wd2Cpu* c, u64 va) { (void)c; (void)va; leave(CASE_TRAP); }
u64 wd2_rdtsc(void) { return 0; }
void wd2_cpuid(u32 a, u32 b, u32 q[4]) { (void)a; (void)b; (void)q; leave(CASE_TRAP); }
void wd2_setjmp_save(Wd2Cpu* c, void* jb) { (void)c; (void)jb; leave(CASE_CALL); }

static u64 rng;
static u64 rnd(void) {
    u64 z = (rng += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
static u64 rnd_ptr(void) { return ARENA + DATA_SIZE / 4 + (rnd() % (DATA_SIZE / 2) & ~15ull); }
static u32 rnd_float(void) {
    const float f = (float)((i32)(rnd() % 4096) - 2048) / 256.0f;
    u32 u; memcpy(&u, &f, 4); return u;
}
static u64 rnd_double(void) {
    const double d = (double)((i32)(rnd() % 4096) - 2048) / 256.0;
    u64 u; memcpy(&u, &d, 8); return u;
}

static const u32 edge32[] = {
    0, 0x80000000u, 1, 0xffffffffu, 0x7fffffffu, 0x3f800000u, 0xbf800000u, 0x3f000000u, 0x3fc00000u, 0x40200000u,
    0x501502f9u, 0xcf32d05eu, 0x4f000000u, 0xcf000000u, 0x4effffffu, 0x7fc00000u, 0xffc00001u, 0x7f800001u, 0x7f800000u,
    0xff800000u, 0x7f7fffffu, 0x00000123u, 0x477fe000u, 0x42f6e979u, 0xc2f6e979u, 0x00ff00ffu, 0x80018001u, 0x00200010u,
    0x7fff8000u, 31, 32, 63, 0x33333333u, 0x387fc000u,
};
static const u64 edge64[] = {
    0, 1ull << 63, 1, ~0ull, ~0ull >> 1, 0x3ff0000000000000ull, 0xbff8000000000000ull, 0x4004000000000000ull,
    0x41e0000000000000ull, 0xc1e0000000000000ull, 0x41dfffffffe00000ull, 0xc1e0000000180000ull, 0x43e0000000000000ull,
    0xc3e0000000000000ull, 0x7ff8000000000000ull, 0xfff8000000000001ull, 0x7ff0000000000000ull, 0xfff0000000000000ull,
    0x7fefffffffffffffull, 0x0000000000000123ull, 0x3ff3c0ca428c59fbull, 0x36a0000000000000ull, 0x47efffffe0000000ull,
    0x0123456789abcdefull, 5, 17, 64,
};
#define PICK(t) (t)[rnd() % (sizeof(t) / sizeof((t)[0]))]
static u64 rnd_edge(void) {
    switch (rnd() & 7) {
    case 0: case 1: case 2: return PICK(edge32) | (u64)PICK(edge32) << 32;
    case 3: case 4: return PICK(edge64);
    case 5: return rnd_float() | (u64)rnd_float() << 32;
    case 6: return rnd() & 0xff;
    default: return rnd();
    }
}

void wd2_case_window(u32 entry, u32* data, u32* stack) {
    const int fn = lift_entries[entry].mem_base == -2;
    *data = fn ? DATA_SIZE : 256;
    *stack = fn ? STACK_SIZE : 0x280;
}

static void init_instruction(Wd2Cpu* c, const LiftEntry* e) {
    u64* m = wd2_host_ptr(ARENA);
    for (int i = 0; i < 32; i++) m[i] = rnd_edge();
    memset(wd2_host_ptr(STACK_TOP - 0x280), 0xA5, 0x280);
    memset(c, 0, sizeof(*c));
    for (int i = 0; i < 16; i++) {
        c->r[i] = rnd_edge();
        for (int q = 0; q < 2; q++) { c->v[i].lo.q[q] = rnd_edge(); c->v[i].hi.q[q] = rnd_edge(); }
    }
    if (rnd() & 1) c->r[2] = 0;                   /* rdx = 0 keeps most divisions in range */
    if (e->mem_base >= 0) {
        u64 at = ARENA + 128 - (u64)(i64)e->mem_disp;
        if (e->mem_index >= 0) {
            c->r[e->mem_index] = rnd() & 0xff;
            at -= c->r[e->mem_index] * (u64)e->mem_scale;
        }
        c->r[e->mem_base] = at;
        if (rnd() & 1) c->r[0] = m[16], c->r[2] = m[17];   /* let compare-exchange succeed */
        if (e->mem_base == 0 || e->mem_index == 0 || e->mem_base == 2 || e->mem_index == 2) {
            if (e->mem_index >= 0) c->r[e->mem_index] = 3;
            c->r[e->mem_base] = ARENA + 128 - (u64)(i64)e->mem_disp - (e->mem_index >= 0 ? 3 * (u64)e->mem_scale : 0);
        }
    }
    c->mxcsr = 0x1F80;
    c->r[4] = STACK_TOP - 0x208;
    *(u64*)wd2_host_ptr(c->r[4]) = RET_MARK;
    wd2_undo_count = 0;
}

void wd2_case_init(Wd2Cpu* c, u32 entry, u32 seed) {
    rng = lift_entries[entry].va * 1000003ull + seed;
    if (lift_entries[entry].mem_base != -2) { init_instruction(c, &lift_entries[entry]); return; }
    const int doubles = seed & 1;
    u64* m = wd2_host_ptr(ARENA);
    for (u32 i = 0; i < DATA_SIZE / 8; i++) {
        const u32 k = rnd() & 15;
        if (k < 7) m[i] = rnd_ptr();
        else if (k < 10) m[i] = doubles ? rnd_double() : (rnd_float() | (u64)rnd_float() << 32);
        else if (k < 13) m[i] = (rnd() & 15) | (rnd() & 15) << 32;
        else if (k < 15) m[i] = 0;
        else m[i] = rnd();
    }
    memset(wd2_host_ptr(STACK_TOP - STACK_SIZE), 0xA5, STACK_SIZE);
    memset(c, 0, sizeof(*c));
    for (int i = 0; i < 16; i++) {
        const u32 k = rnd() & 7;
        const int first = i == 7 || i == 6;       /* rdi, rsi: nearly always pointers */
        c->r[i] = (first ? k < 7 : k < 4) ? rnd_ptr() : k < 6 ? rnd() & 15 : rnd();
        for (int h = 0; h < 2; h++) {
            V* v = h ? &c->v[i].hi : &c->v[i].lo;
            for (int q = 0; q < 2; q++) v->q[q] = doubles ? rnd_double() : (rnd_float() | (u64)rnd_float() << 32);
        }
    }
    c->mxcsr = 0x1F80;
    c->r[4] = STACK_TOP - 0x208;                  /* rsp % 16 == 8 at function entry */
    *(u64*)wd2_host_ptr(c->r[4]) = RET_MARK;
    wd2_undo_count = 0;
}

u32 wd2_case_run(Wd2Cpu* c, u32 entry) {
    loop_ticks = 0;
    for (u32 i = 0; i < cov_n; i++) cov_cur[cov_list[i]] = 0;
    cov_n = 0;
    const int why = setjmp(escape);
    if (why) return (u32)why;
    lift_entries[entry].fn(c);
    return CASE_OK;
}

void wd2_undo_capture(void) {
    for (u32 i = 0; i < wd2_undo_count; i++)
        memcpy(wd2_undo[i].val, wd2_host_ptr(wd2_undo[i].addr), wd2_undo[i].size);
}
void wd2_undo_rollback(void) {
    for (u32 i = wd2_undo_count; i--;)
        memcpy(wd2_host_ptr(wd2_undo[i].addr), wd2_undo[i].old, wd2_undo[i].size);
}

/* NaN sign and payload differ between the CPUs; `canon` treats all NaNs alike. */
static u32 canon32(u32 w) { return (w & 0x7fffffffu) > 0x7f800000u ? 0x7fc00000u : w; }
static u32 canon16(u32 w) {
    if ((w & 0x7fffu) > 0x7c00u) w = (w & 0xffff0000u) | 0x7e00u;
    if ((w >> 16 & 0x7fffu) > 0x7c00u) w = (w & 0xffffu) | 0x7e000000u;
    return w;
}
int wd2_case_same(u32 entry, const CaseResult* a, const CaseResult* b) {
    return a->status == b->status &&
           (a->canon == b->canon || (lift_entries[entry].half_floats && a->half == b->half));
}
static void mix(CaseResult* r, const void* p, u32 n) {
    const u8* b = p;
    for (u32 i = 0; i < n; i += 8) {
        u32 w[2] = {0, 0};
        memcpy(w, b + i, n - i < 8 ? n - i : 8);
        r->strict = (r->strict ^ (w[0] | (u64)w[1] << 32)) * 0x100000001B3ull;
        r->strict ^= r->strict >> 29;
        r->canon = (r->canon ^ (canon32(w[0]) | (u64)canon32(w[1]) << 32)) * 0x100000001B3ull;
        r->canon ^= r->canon >> 29;
        r->half = (r->half ^ (canon16(canon32(w[0])) | (u64)canon16(canon32(w[1])) << 32)) * 0x100000001B3ull;
        r->half ^= r->half >> 29;
    }
}
void wd2_case_digest(u32 entry, const Wd2Cpu* c, CaseResult* r) {
    u32 data, stack;
    wd2_case_window(entry, &data, &stack);
    r->strict = r->canon = r->half = 0xCBF29CE484222325ull;
    mix(r, c->r, sizeof(c->r));
    mix(r, c->v, sizeof(c->v));
    mix(r, wd2_host_ptr(ARENA), data);
    mix(r, wd2_host_ptr(STACK_TOP - stack), stack);
    for (u32 i = 0; i < wd2_undo_count; i++) mix(r, wd2_undo[i].val, wd2_undo[i].size);
}

void wd2_run_cases(u32 first, u32 count, u32 seeds, CaseResult* out) {
    static Wd2Cpu c;
    for (u32 e = first; e < first + count; e++) {
        for (u32 s = 0; s < seeds; s++, out++) {
            memset(out, 0, sizeof(*out));
            wd2_case_init(&c, e, s);
            out->status = wd2_case_run(&c, e);
            wd2_undo_capture();
            wd2_undo_rollback();
            if (out->status == CASE_OK) wd2_case_digest(e, &c, out);
        }
    }
}

u32 wd2_guest_guard(u8* image, u64 size, const void* host_guard) {
    const u64 from = (u64)(uintptr_t)host_guard, to = STUBS + 0x100;
    u32 n = 0;
    for (u64 i = 0; i + 8 <= size; i += 8)
        if (*(u64*)(image + i) == from) { *(u64*)(image + i) = to; n++; }
    return n;
}
