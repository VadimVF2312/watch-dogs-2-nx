/*
 * Test of the system layer (wd2_vmem, host_threads, host_fibers, wd2_os). The
 * same file runs on the PC (wd2_layer_smoke) and on the Switch (wd2_switch_layer).
 * "Guest" code here is C code entered through the lifted-code hook.
 */
#include "layer_test.h"

#include <stdlib.h>
#include <string.h>
#include "host_fibers.h"
#include "host_threads.h"
#include "import_dispatch.h"
#include "native_bridge.h"
#include "wd2_os.h"
#include "wd2_vmem.h"

static FILE* g_out;
static int g_checks, g_failed;
#define CHECK(c, what) do { g_checks++; int ok_ = !!(c); if (!ok_) g_failed++; \
    fprintf(g_out, "  %s  %s\n", ok_ ? "PASS" : "FAIL", what); fflush(g_out); } while (0)

static Wd2ImportDispatcher g_d;
static const char* const k_names[] = {
    "scePthreadCreate", "scePthreadJoin", "scePthreadExit", "scePthreadSelf", "scePthreadMutexInit",
    "scePthreadMutexLock", "scePthreadMutexUnlock", "scePthreadMutexTrylock", "scePthreadCondInit",
    "scePthreadCondWait", "scePthreadCondTimedwait", "scePthreadCondSignal", "scePthreadCondBroadcast",
    "sceKernelCreateSema", "sceKernelWaitSema", "sceKernelSignalSema", "sceKernelCreateEventFlag",
    "sceKernelSetEventFlag", "sceKernelWaitEventFlag", "sceKernelUsleep", "scePthreadRwlockInit",
    "scePthreadRwlockRdlock", "scePthreadRwlockWrlock", "scePthreadRwlockUnlock", "scePthreadAttrInit",
    "scePthreadAttrSetdetachstate",
};
static const char* const k_fiber_nids[] = { "hVYD7Ou2pCQ", "JeNX5F-NzQU", "a0LLrZWac0M", "PFT2S-tJ7Uk", "B0ZX2hx9DMw", "p+zLIOg27zU" };
enum { F_INIT, F_FINALIZE, F_RUN, F_SWITCH, F_RETURN, F_SELF };
#define NAMES (sizeof k_names / sizeof *k_names)
#define FIBERS (sizeof k_fiber_nids / sizeof *k_fiber_nids)

static int64_t call_index(uint32_t i, const uint64_t a[6]) {
    Wd2ImportCall c = { .symbol = &g_d.image->symbols[i], .args = a, .argc = 6 };
    return g_d.bindings[i].handler(&c, g_d.bindings[i].user_data);
}
static int64_t call_name(const char* n, const uint64_t a[6]) {
    for (uint32_t i = 0; i < NAMES; i++) if (!strcmp(k_names[i], n)) return call_index(i, a);
    return -1;
}
#define U(x) ((uint64_t)(uintptr_t)(x))
#define ARGS(...) ((const uint64_t[6]){ __VA_ARGS__ })
#define CALL(n, ...) call_name(n, ARGS(__VA_ARGS__))
#define FIBER(n, ...) call_index((uint32_t)NAMES + (n), ARGS(__VA_ARGS__))

static int64_t enter(uint64_t entry, uint64_t a, uint64_t b, uint64_t top) {
    (void)top;
    return (int64_t)((uint64_t (*)(uint64_t, uint64_t))(uintptr_t)entry)(a, b);
}

/* ---- memory ---- */

static uint32_t g_rng = 12345;
static uint32_t rnd(uint32_t n) { g_rng = g_rng * 1664525u + 1013904223u; return (g_rng >> 8) % n; }
static int filled(uint64_t a, uint64_t len, uint64_t v) {
    const uint64_t* p = (const uint64_t*)(uintptr_t)a;
    for (uint64_t i = 0; i < len / 8; i += 64) if (p[i] != v) return 0;
    return p[len / 8 - 1] == v;
}
static void fill(uint64_t a, uint64_t len, uint64_t v) {
    uint64_t* p = (uint64_t*)(uintptr_t)a;
    for (uint64_t i = 0; i < len / 8; i++) p[i] = v;
}

static void test_memory(void) {
    enum { SLOTS = 64 };
    const uint64_t slot = 4u << 20;
    uint64_t base = 0;
    CHECK(!wd2_vmem_reserve(&base, SLOTS * slot, 0, 1u << 21) && !(base & 0x1FFFFF), "reserve 256 MB of addresses");
    uint64_t len[SLOTS] = {0}, tag[SLOTS] = {0};
    int bad = 0, maps = 0;
    for (int i = 0; i < 2000 && !bad; i++) {
        const uint32_t s = rnd(SLOTS);
        const uint64_t a = base + s * slot;
        if (len[s]) {
            bad |= !filled(a, len[s], tag[s]);
            if (rnd(2) && len[s] > WD2_VMEM_PAGE) { /* give back the tail only */
                const uint64_t keep = len[s] / 2 & ~(WD2_VMEM_PAGE - 1);
                bad |= wd2_vmem_unmap(a + keep, len[s] - keep) != 0;
                len[s] = keep;
                bad |= !keep || !filled(a, keep, tag[s]);
            } else {
                bad |= wd2_vmem_unmap(a, len[s]) != 0;
                len[s] = 0;
            }
        } else {
            uint64_t at = a;
            len[s] = (1 + rnd(rnd(4) ? 8 : 100)) * WD2_VMEM_PAGE;
            tag[s] = 0x0101010101010101ull * (1 + rnd(250));
            bad |= wd2_vmem_map_flexible(&at, len[s], 3, WD2_VMEM_FIXED) != 0 || at != a;
            if (!bad) { bad |= !filled(a, len[s], 0); fill(a, len[s], tag[s]); maps++; }
        }
    }
    CHECK(!bad && maps > 500, "2000 random maps, partial and full unmaps keep their data and start zeroed");
    int64_t phys = 0;
    uint64_t d = 0;
    CHECK(!wd2_vmem_alloc_phys(32u << 20, 1u << 21, 0, &phys) && !wd2_vmem_map_direct(&d, 32u << 20, 0x33, 0, phys, 1u << 21) &&
          !(d & 0x1FFFFF) && filled(d, 32u << 20, 0), "map 32 MB of direct memory");
    fill(d, 32u << 20, 7);
    Wd2VmemInfo info;
    CHECK(!wd2_vmem_query(d + 0x5000, 0, &info) && info.start == d && info.end == d + (32u << 20) && info.offset == phys, "query it");
    CHECK(!wd2_vmem_release_phys(phys, 32u << 20) && wd2_vmem_query(d, 0, &info) != 0, "release it");
    CHECK(!wd2_vmem_unmap(base, SLOTS * slot), "release the reservation");
}

/* ---- threads ---- */

#define WORKERS 6
static uint64_t g_mutex, g_cond, g_rw, g_counter, g_turn, g_guest_fs[WORKERS];
static uint64_t g_sema, g_flag;
static volatile uint32_t g_ready;

static uint64_t w_count(uint64_t n, uint64_t b) {
    (void)b;
    g_guest_fs[n] = wd2_native_bridge_current_guest_fs();
    for (int i = 0; i < 20000; i++) {
        CALL("scePthreadMutexLock", U(&g_mutex));
        CALL("scePthreadMutexLock", U(&g_mutex)); /* recursive */
        g_counter++;
        CALL("scePthreadMutexUnlock", U(&g_mutex));
        CALL("scePthreadMutexUnlock", U(&g_mutex));
    }
    return 100 + n;
}
static uint64_t w_turns(uint64_t n, uint64_t b) {
    (void)b;
    for (uint64_t i = n; i < 3000; i += WORKERS) {
        CALL("scePthreadMutexLock", U(&g_mutex));
        while (g_turn != i) CALL("scePthreadCondWait", U(&g_cond), U(&g_mutex));
        g_turn++;
        CALL("scePthreadCondBroadcast", U(&g_cond));
        CALL("scePthreadMutexUnlock", U(&g_mutex));
    }
    return 0;
}
static uint64_t w_sema(uint64_t n, uint64_t b) {
    (void)n; (void)b;
    CALL("sceKernelWaitEventFlag", g_flag, 2, 1, 0, 0);
    for (int i = 0; i < 2000; i++) {
        CALL("sceKernelWaitSema", g_sema, 1, 0);
        __atomic_add_fetch(&g_counter, 1, __ATOMIC_RELAXED);
        CALL("sceKernelSignalSema", g_sema, 1);
    }
    return 0;
}
static uint64_t w_rw(uint64_t n, uint64_t b) {
    (void)b;
    static uint64_t pair[2];
    uint64_t torn = 0;
    for (int i = 0; i < 5000; i++) {
        if (n < 2) {
            CALL("scePthreadRwlockWrlock", U(&g_rw));
            pair[0]++;
            pair[1]++;
        } else {
            CALL("scePthreadRwlockRdlock", U(&g_rw));
            torn += pair[0] != pair[1];
        }
        CALL("scePthreadRwlockUnlock", U(&g_rw));
    }
    return torn;
}
static uint64_t w_exit(uint64_t n, uint64_t b) {
    (void)b;
    CALL("scePthreadExit", n * 3);
    return 0;
}
static uint64_t w_short(uint64_t n, uint64_t b) {
    (void)n; (void)b;
    __atomic_add_fetch(&g_ready, 1, __ATOMIC_RELEASE);
    return 0;
}

static int run_workers(uint64_t (*fn)(uint64_t, uint64_t), uint64_t result[WORKERS]) {
    uint64_t h[WORKERS];
    int ok = 1;
    for (uint64_t i = 0; i < WORKERS; i++) ok &= CALL("scePthreadCreate", U(&h[i]), 0, U(fn), i, U("test")) == 0;
    for (int i = 0; i < WORKERS && ok; i++) ok &= CALL("scePthreadJoin", h[i], U(&result[i])) == 0;
    return ok;
}

static void test_threads(void) {
    uint64_t r[WORKERS];
    CALL("scePthreadMutexInit", U(&g_mutex));
    CALL("scePthreadCondInit", U(&g_cond));
    CALL("scePthreadRwlockInit", U(&g_rw));
    int ok = run_workers(w_count, r), own = 1;
    for (int i = 0; i < WORKERS; i++) {
        ok &= r[i] == 100u + (unsigned)i;
        for (int j = 0; j < i; j++) own &= g_guest_fs[i] && g_guest_fs[i] != g_guest_fs[j];
    }
    CHECK(ok && g_counter == WORKERS * 20000, "recursive mutex: 6 threads count to 120000");
    CHECK(own, "each thread has its own guest TLS");
    CHECK(run_workers(w_turns, r) && g_turn == 3000, "condition variable: 6 threads take 3000 turns in order");
    CHECK(run_workers(w_rw, r) && !(r[2] | r[3] | r[4] | r[5]), "reader-writer lock: no torn reads");
    CHECK(run_workers(w_exit, r) && r[1] == 3 && r[5] == 15, "scePthreadExit returns its value to the joiner");
    g_counter = 0;
    CALL("sceKernelCreateSema", U(&g_sema), U("s"), 0, 2, 2, 0);
    CALL("sceKernelCreateEventFlag", U(&g_flag), U("f"), 0, 0, 0);
    uint64_t h[4];
    ok = 1;
    for (uint64_t i = 0; i < 4; i++) ok &= CALL("scePthreadCreate", U(&h[i]), 0, U(w_sema), i, U("sema")) == 0;
    CALL("sceKernelUsleep", 20000);
    ok &= g_counter == 0; /* everyone waits for the flag */
    CALL("sceKernelSetEventFlag", g_flag, 2);
    for (int i = 0; i < 4; i++) ok &= CALL("scePthreadJoin", h[i], 0) == 0;
    CHECK(ok && g_counter == 8000, "event flag starts 4 threads, semaphore passes 8000 times");

    uint64_t t = wd2_os_monotonic_ns();
    CALL("scePthreadMutexLock", U(&g_mutex));
    CALL("scePthreadMutexLock", U(&g_mutex));
    CALL("scePthreadMutexUnlock", U(&g_mutex));
    const int64_t w = CALL("scePthreadCondTimedwait", U(&g_cond), U(&g_mutex), 50000);
    CALL("scePthreadMutexUnlock", U(&g_mutex));
    t = (wd2_os_monotonic_ns() - t) / 1000000;
    CHECK((uint32_t)w == 0x8002003Cu && t >= 45 && t < 500, "timed wait ends after 50 ms with ETIMEDOUT");
    t = wd2_os_monotonic_ns();
    CALL("sceKernelUsleep", 30000);
    t = (wd2_os_monotonic_ns() - t) / 1000000;
    CHECK(t >= 28 && t < 300, "sleep 30 ms");

    uint64_t attr = 0;
    CALL("scePthreadAttrInit", U(&attr));
    CALL("scePthreadAttrSetdetachstate", U(&attr), 1);
    ok = 1;
    for (uint32_t i = 0; i < 100; i++) {
        uint64_t one;
        ok &= CALL("scePthreadCreate", U(&one), U(&attr), U(w_short), 0, U("short")) == 0;
        for (int k = 0; k < 2000 && __atomic_load_n(&g_ready, __ATOMIC_ACQUIRE) <= i; k++) CALL("sceKernelUsleep", 1000);
    }
    CHECK(ok && g_ready == 100, "100 detached threads in a row");
}

/* ---- fibers ---- */

#define FIBER_COUNT 8
#define STACK 0x10000
static uint64_t g_fiber[FIBER_COUNT][32] __attribute__((aligned(16)));
static uint8_t g_stacks[FIBER_COUNT][STACK] __attribute__((aligned(16)));
static double g_sum;

static uint64_t f_ring(uint64_t n, uint64_t arg) {
    volatile double keep = 1.5 + (double)n; /* d8-d15 and the stack survive the switches */
    uint64_t self = 0;
    for (int i = 0; i < 1000; i++) {
        if (n + 1 < FIBER_COUNT || i < 999) {
            g_sum += keep;
            FIBER(F_SWITCH, U(g_fiber[(n + 1) % FIBER_COUNT]), arg + 1, U(&arg));
        }
    }
    FIBER(F_SELF, U(&self));
    FIBER(F_RETURN, self == U(g_fiber[n]) ? arg : 0, U(&arg));
    for (;;) FIBER(F_RETURN, 0, 0);
    return 0;
}
static uint64_t f_hop(uint64_t n, uint64_t arg) {
    for (;;) {
        /* The fiber resumes on whichever thread runs it: guest TLS must follow. */
        uint64_t* seen = (uint64_t*)(uintptr_t)arg;
        *seen = wd2_native_bridge_current_guest_fs();
        FIBER(F_RETURN, n, U(&arg));
    }
    return 0;
}
static uint64_t w_hop(uint64_t n, uint64_t b) {
    (void)b;
    uint64_t bad = 0;
    for (int i = 0; i < 2000; i++) {
        uint64_t seen = 0, back = 0;
        const int k = (int)((n + (unsigned)i) % 4);
        /* Another thread may be running it; that is an error code, not a wait. */
        if (FIBER(F_RUN, U(g_fiber[k]), U(&seen), U(&back))) { SwitchToThread(); continue; }
        bad += seen != wd2_native_bridge_current_guest_fs() || back != (uint64_t)k;
    }
    return bad;
}

static uint64_t w_fibers(uint64_t a, uint64_t b) {
    (void)a; (void)b;
    uint64_t back = 0;
    for (uint64_t i = 0; i < FIBER_COUNT; i++)
        FIBER(F_INIT, U(g_fiber[i]), U("ring"), U(f_ring), i, U(g_stacks[i]), STACK);
    FIBER(F_RUN, U(g_fiber[0]), 1, U(&back));
    for (int i = 0; i < FIBER_COUNT; i++) FIBER(F_FINALIZE, U(g_fiber[i]));
    return back;
}

static void test_fibers(void) {
    uint64_t h, v = 0, r[WORKERS];
    CALL("scePthreadCreate", U(&h), 0, U(w_fibers), 0, U("fibers"));
    CALL("scePthreadJoin", h, U(&v));
    CHECK(v == 8000 && g_sum == 1000 * (1.5 * 8 + 28) - 8.5, "8 fibers switch 7999 times and keep their registers");
    for (uint64_t i = 0; i < 4; i++) FIBER(F_INIT, U(g_fiber[i]), U("hop"), U(f_hop), i, U(g_stacks[i]), STACK);
    int ok = run_workers(w_hop, r);
    for (int i = 0; i < WORKERS; i++) ok &= r[i] == 0;
    CHECK(ok, "fibers move between 6 threads");
}

static uint64_t test_main(uint64_t a, uint64_t b) {
    (void)a; (void)b;
    test_threads();
    test_fibers();
    return 0;
}
static void* test_thread(void* p) {
    (void)p;
    const uint64_t tls = wd2_host_threads_alloc_tls();
    wd2_native_bridge_set_guest_fs_base(tls);
    wd2_host_threads_set_main(0, 0, tls);
    test_main(0, 0);
    return NULL;
}

int wd2_layer_test(FILE* out) {
    static Wd2ImportSymbol sym[NAMES + FIBERS];
    static Wd2Image img;
    g_out = out;
    for (size_t i = 0; i < NAMES; i++) sym[i].resolved_name = k_names[i];
    for (size_t i = 0; i < FIBERS; i++) strcpy(sym[NAMES + i].nid, k_fiber_nids[i]);
    img.symbols = sym;
    img.symbol_count = NAMES + FIBERS;
    wd2_dispatcher_init(&g_d, &img);
    wd2_host_threads_init();
    wd2_native_bridge_init(&g_d);
    wd2_guest_set_enter_hook(enter);
    const unsigned n = wd2_host_register_thread_shims(&g_d) + wd2_host_register_fiber_shims(&g_d);
    unsigned missing = 0;
    for (uint32_t i = 0; i < img.symbol_count; i++) missing += !g_d.bindings[i].handler;
    CHECK(n && !missing, "all handlers are registered");
    if (missing) return g_failed;
    test_memory();
    Wd2ThreadHandle t;
    const int rc = wd2_os_thread_start(&t, 1u << 20, false, test_thread, NULL);
    CHECK(rc == 0, "start the test's main thread");
    if (!rc) wd2_os_thread_join(t);
    fprintf(out, "%s: %d checks, %d failed\n", g_failed ? "FAILED" : "PASSED", g_checks, g_failed);
    fflush(out);
    return g_failed;
}
