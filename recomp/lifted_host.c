/*
 * Runs lifted code inside the PC host runner and in the Switch build (both made by
 * tools/build_lifted_boot.py).
 *
 * Lifted C frames live on the host stack; the guest stack is ordinary memory.
 * On the PC a function that was not lifted still runs, as original x86-64 code,
 * and is reported: a boot "from lifted code" must show none of those. The Switch
 * cannot run it and stops there.
 */
#include "wd2_os.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native_bridge.h"
#include "lifted_host.h"
#include "wd2_vmem.h"
#include "orbis_kernel.h"

/* The guest image, then room for the import stubs: both within reach of the code. */
u8 wd2_image_space[WD2_IMAGE_SIZE + WD2_STUB_SPACE] __attribute__((aligned(4096)));
u64 wd2_arena_base;

#define ADDRESS_LIMIT (1ull << 39)          /* what Horizon gives a process */
#define TEXT_LIMIT 0x50C6000u              /* code and PLT */
#define RETURN_MARK 0x1F7ED0000ull      /* outside every mapping */

static void (**g_table)(Wd2Cpu*);
static volatile LONG* g_native_count;    /* per function start, va / 16 */
static volatile LONG64 g_native_calls, g_enters;
static u8* g_far;                        /* per import: returned an address above ADDRESS_LIMIT */
static u32 g_symbols, g_sym_setjmp = ~0u, g_sym_longjmp = ~0u;

static const Wd2Image* g_img;

void wd2_call_original(Wd2Cpu* c, u64 fn);   /* lifted_native_call.S */

static __attribute__((noreturn)) void die(const Wd2Cpu* c, const char* what, u64 at) {
    fprintf(stderr, "\n*** LIFTED CODE: %s at guest 0x%llx\n", what, (unsigned long long)at);
    for (int i = 0; i < 16; i++) fprintf(stderr, "    r%-2d %016llx%s", i, (unsigned long long)c->r[i], i % 4 == 3 ? "\n" : "");
    const u64* sp = (const u64*)(uintptr_t)c->r[4];
    for (int i = 0; i < 16; i++)
        if (sp[i] - WD2_IMAGE_BASE < TEXT_LIMIT) fprintf(stderr, "    stack[%d] guest 0x%llx\n", i, (unsigned long long)(sp[i] - WD2_IMAGE_BASE));
    fflush(stderr);
    wd2_os_exit(4);
}

void wd2_trap(Wd2Cpu* c, u64 va) { die(c, "trap", va); }
/* The counter sceKernelReadTsc() returns, at the rate sceKernelGetTscFrequency() reports. */
u64 wd2_rdtsc(void) { return wd2_kernel_read_tsc(); }
/* The PS4 processor (AMD Jaguar): the instruction sets the game was built for. */
void wd2_cpuid(u32 leaf, u32 sub, u32 q[4]) {
    static const struct { u32 leaf, q[4]; } k[] = {
        { 0, { 0xD, 0x68747541, 0x444D4163, 0x69746E65 } },                    /* AuthenticAMD */
        { 1, { 0x00710F31, 0x00080800, 0x3ED8220B, 0x178BFBFF } },             /* SSE4.2, AVX, F16C, AES, MOVBE, POPCNT */
        { 7, { 0, 0x00000008, 0, 0 } },                                        /* BMI1 */
        { 0x80000000, { 0x80000008, 0x68747541, 0x444D4163, 0x69746E65 } },
        { 0x80000001, { 0x00710F31, 0, 0x154037FF & ~0x800u, 0x2FD3FBFF } },   /* LZCNT, SSE4A; no XOP, FMA4 */
        { 0x80000007, { 0, 0, 0, 0x100 } },                                    /* invariant TSC */
    };
    memset(q, 0, 4 * sizeof *q);
    for (u32 i = 0; i < sizeof k / sizeof *k; i++)
        if (k[i].leaf == leaf && !(leaf == 7 && sub)) memcpy(q, k[i].q, 4 * sizeof *q);
    static volatile LONG logged;
    if (InterlockedIncrement(&logged) <= 8) fprintf(stderr, "[lifted] cpuid %#x.%u\n", leaf, sub);
}

/* Guest jmp_buf (FreeBSD amd64, 12 qwords): same fields as wd2_native_guest_setjmp, plus [9]. */
void wd2_setjmp_save(Wd2Cpu* c, void* host) {
    u64* b = (u64*)(uintptr_t)c->r[7];
    static const u8 saved[] = {3, 4, 5, 12, 13, 14, 15};
    b[0] = *(u64*)(uintptr_t)c->r[4];
    for (int i = 0; i < 7; i++) b[1 + i] = c->r[saved[i]];
    b[9] = (u64)(uintptr_t)host;
    c->r[4] += 8;
}
static __attribute__((noreturn)) void guest_longjmp(Wd2Cpu* c) {
    const u64* b = (const u64*)(uintptr_t)c->r[7];
    static const u8 saved[] = {3, 4, 5, 12, 13, 14, 15};
    const int v = (int)c->r[6];
    for (int i = 0; i < 7; i++) c->r[saved[i]] = b[1 + i];
    c->r[4] += 8;
    longjmp(*(jmp_buf*)(uintptr_t)b[9], v ? v : 1);
}

void wd2_call_import(Wd2Cpu* c, u32 sym) {
    if (sym == g_sym_longjmp) guest_longjmp(c);
    if (sym == g_sym_setjmp) die(c, "indirect setjmp", *(u64*)(uintptr_t)c->r[4] - WD2_IMAGE_BASE);
    Wd2NativeRegs r;
    const u64* sp = (const u64*)(uintptr_t)c->r[4];
    r.rdi = c->r[7]; r.rsi = c->r[6]; r.rdx = c->r[2]; r.rcx = c->r[1]; r.r8 = c->r[8]; r.r9 = c->r[9];
    r.rax = c->r[0]; r.retaddr = sp[0]; r.rbp = c->r[5]; r.rsp = c->r[4];
    r.sym_index = sym; r.reserved = 0;
    memcpy(r.stack_args, sp + 1, sizeof(r.stack_args));
    for (int i = 0; i < 8; i++) memcpy(r.xmm[i], &c->v[i].lo, 16);
    c->r[0] = (u64)wd2_native_dispatch(sym, &r);
    memcpy(&c->v[0].lo, r.xmm[0], 16);
    if (__builtin_expect(c->r[0] >= ADDRESS_LIMIT && c->r[0] < 1ull << 47, 0)) g_far[sym] = 1;
    c->fs_base = wd2_native_bridge_current_guest_fs();   /* a fiber may have changed threads */
    c->r[4] += 8;
}

void wd2_call_missing(Wd2Cpu* c, u64 target) {
    const u64 va = target - WD2_IMAGE_BASE;
    if (va >= TEXT_LIMIT) die(c, "call outside the program", va);
    InterlockedIncrement64(&g_native_calls);
    InterlockedIncrement(&g_native_count[va >> 4]);
#ifdef WD2_OS_WINDOWS
    wd2_call_original(c, target);
    c->fs_base = wd2_native_bridge_current_guest_fs();
#else
    die(c, "function was not lifted", va);
#endif
}

void wd2_call_indirect(Wd2Cpu* c, u64 t) {
    const u64 va = t - WD2_IMAGE_BASE;
    if (va < TEXT_LIMIT && !(va & 15) && g_table[va >> 4]) { g_table[va >> 4](c); return; }
    const u64 stub = t - WD2_IMPORT_STUB_BASE;
    if (stub < (u64)g_symbols * WD2_IMPORT_STUB_STRIDE) { wd2_call_import(c, (u32)(stub / WD2_IMPORT_STUB_STRIDE)); return; }
    wd2_call_missing(c, t);
}

static int64_t enter(uint64_t entry, uint64_t a0, uint64_t a1, uint64_t top) {
    Wd2Cpu c;
    memset(&c, 0, sizeof(c));
    InterlockedIncrement64(&g_enters);
    c.r[7] = a0;
    c.r[6] = a1;
    if (entry == (u64)(uintptr_t)wd2_native_call4_thunk) {
        const u64* p = (const u64*)(uintptr_t)a0;
        entry = p[0]; c.r[7] = p[1]; c.r[6] = p[2]; c.r[2] = p[3]; c.r[1] = p[4];
    }
    c.r[4] = (top & ~15ull) - 8;
    *(u64*)(uintptr_t)c.r[4] = RETURN_MARK;
    c.fs_base = wd2_native_bridge_current_guest_fs();
    GET_MXCSR(&c);
    wd2_call_indirect(&c, entry);
    return (int64_t)c.r[0];
}

/*
 * Image memory for the loader. Also places the arena: at WD2_ARENA if set, else
 * at a random 2 MiB boundary below 2^39, as Horizon would.
 */
void* wd2_lifted_memory(size_t* size) {
#ifdef WD2_OS_WINDOWS
    const char* fixed = getenv("WD2_ARENA");
    u64 seed = wd2_rdtsc() ^ GetCurrentProcessId();
    for (int i = 0; i < 64 && !wd2_arena_base; i++) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        const u64 slots = (ADDRESS_LIMIT - WD2_ARENA_SIZE - (16ull << 30)) >> 21;
        const u64 at = fixed ? strtoull(fixed, NULL, 0) : (16ull << 30) + ((seed >> 24) % slots << 21);
        if (wd2_vmem_set_arena(at, WD2_ARENA_SIZE)) wd2_arena_base = at;
        else if (fixed) break;
    }
#else
    wd2_arena_base = wd2_vmem_place_arena(WD2_ARENA_SIZE);
#endif
    if (!wd2_arena_base) { fprintf(stderr, "[lifted] no room for the guest arena\n"); return NULL; }
#ifdef WD2_OS_WINDOWS
    DWORD old;
    /* Executable only for functions that were not lifted. */
    VirtualProtect(wd2_image_space, WD2_IMAGE_SIZE, PAGE_EXECUTE_READWRITE, &old);
#endif
    wd2_import_stub_base = WD2_IMAGE_BASE + WD2_IMAGE_SIZE;
    fprintf(stderr, "[lifted] image 0x%llx, arena 0x%llx-0x%llx\n", (unsigned long long)WD2_IMAGE_BASE,
            (unsigned long long)wd2_arena_base, (unsigned long long)(wd2_arena_base + WD2_ARENA_SIZE));
    fflush(stderr);
    *size = WD2_IMAGE_SIZE;
    return wd2_image_space;
}

bool wd2_lifted_init(uint64_t base, const Wd2Image* img) {
    if (base != WD2_IMAGE_BASE) return false;
    g_table = calloc(TEXT_LIMIT >> 4, sizeof(*g_table));
    g_native_count = calloc(TEXT_LIMIT >> 4, sizeof(*g_native_count));
    g_far = calloc(img->symbol_count + 1, 1);
    if (!g_table || !g_native_count || !g_far) return false;
    for (u32 i = 0; i < wd2_lifted_count; i++) g_table[wd2_lifted_functions[i].va >> 4] = wd2_lifted_functions[i].fn;
    g_symbols = img->symbol_count;
    g_img = img;
    for (u32 i = 0; i < g_symbols; i++) {
        const char* n = img->symbols[i].resolved_name;
        if (n && !strcmp(n, "setjmp")) g_sym_setjmp = i;
        if (n && !strcmp(n, "longjmp")) g_sym_longjmp = i;
    }
    wd2_guest_set_enter_hook(enter);
    fprintf(stderr, "[lifted] %u lifted functions installed\n", wd2_lifted_count);
    return true;
}

/* wd2_lifted_missing.txt feeds the next tools/build_lifted_boot.py run. */
void wd2_lifted_report(void) {
    u32 n = 0;
    FILE* f = fopen("wd2_lifted_missing.txt", "w");
    for (u32 i = 0; i < TEXT_LIMIT >> 4; i++) {
        if (!g_native_count[i]) continue;
        n++;
        if (f) fprintf(f, "%x\n", i << 4);
        if (n <= 20) printf("  not lifted: 0x%x called %ld times\n", i << 4, (long)g_native_count[i]);
    }
    if (f) fclose(f);
    for (u32 i = 0; i < g_symbols; i++)
        if (g_far[i]) printf("  returned an address above 2^39: %s\n", g_img->symbols[i].resolved_name ? g_img->symbols[i].resolved_name : "?");
    printf("[lifted] %lld host entries; fallbacks to original code: %lld calls, %u functions\n",
           (long long)g_enters, (long long)g_native_calls, n);
}
