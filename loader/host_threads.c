#include "host_threads.h"
#include "orbis_fios2.h"
#include "native_bridge.h"
#include "shim_registry.h"
#include "wd2_runtime.h"

#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wd2_os.h"

/*
 * Guest thread and synchronization runtime.
 *
 * Guest threads are real host threads with a guest stack and a per-thread
 * variant-II TLS block. Guest sync objects live at guest addresses; the shims
 * keep a side table keyed by that address and back each object with a
 * CRITICAL_SECTION/CONDITION_VARIABLE (or a small table + condition variable for
 * libkernel semas/event flags). wd2_os.h maps those to libnx on the Switch.
 */

#ifdef WD2_OS

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

static uint64_t ht_u64(const Wd2ImportCall* c, uint32_t i) {
    return (c && i < c->argc) ? c->args[i] : 0;
}
static int32_t ht_i32(const Wd2ImportCall* c, uint32_t i) {
    return (int32_t)(uint32_t)ht_u64(c, i);
}
static uint64_t ht_ptr(const Wd2ImportCall* c, uint32_t i) {
    return ht_u64(c, i);
}
static int64_t ht_err(uint32_t errno_val) {
    return (int64_t)(uint64_t)(0x80020000u | (errno_val & 0xffffu));
}

#define HT_EPERM    0x01u
#define HT_ESRCH    0x03u
#define HT_EDEADLK  0x0bu
#define HT_ENOMEM   0x0cu
#define HT_EBUSY    0x10u
#define HT_EINVAL   0x16u
#define HT_EAGAIN   0x23u
#define HT_EOPNOTSUP 0x2du
#define HT_ETIMEDOUT 0x3cu
#define HT_SEMA_ZERO 0x3au

static CRITICAL_SECTION g_lock;
static CONDITION_VARIABLE g_cv;
static DWORD g_tls_slot = TLS_OUT_OF_INDEXES;
static uint64_t g_host_fs_base = 0;
static int g_inited = 0;
static volatile LONG64 g_usleep_calls = 0;
static volatile LONG64 g_usleep_requested_us = 0;
static volatile LONG64 g_usleep_actual_ms = 0;
static volatile LONG64 g_cond_waits = 0;
static volatile LONG64 g_mutex_locks = 0;
static volatile LONG64 g_ctw_calls = 0;
static volatile LONG64 g_ctw_wakes = 0;
static volatile LONG64 g_ctw_timeouts = 0;
static volatile LONG64 g_ctw_noflag = 0;

#ifdef __x86_64__
static inline void ht_write_fs(uint64_t value) {
    __asm__ __volatile__("wrfsbase %0" :: "r"(value));
}
static inline uint64_t ht_read_fs(void) {
    uint64_t v = 0;
    __asm__ __volatile__("rdfsbase %0" : "=r"(v));
    return v;
}
#else /* lifted code reads the base from its Wd2Cpu */
static inline void ht_write_fs(uint64_t value) { (void)value; }
static inline uint64_t ht_read_fs(void) { return 0; }
#endif

/*
 * Converts a guest Orbis timespec (two int64: sec, nsec) into a relative
 * millisecond wait. Large seconds values are treated as absolute realtime;
 * small ones as absolute monotonic (uptime), matching what the driver obtained
 * from clock_gettime()/gettimeofday().
 */
static DWORD ht_timespec_wait_ms(const void* ts, int* expired) {
    if (expired) *expired = 0;
    if (!ts) return INFINITE;
    const int64_t* t = (const int64_t*)ts;
    uint64_t sec = (uint64_t)t[0];
    uint64_t nsec = (uint64_t)t[1];
    if (nsec >= 1000000000ULL) nsec = 999999999ULL;
    uint64_t abs_ns = sec * 1000000000ULL + nsec;
    uint64_t now_ns = (sec < 1000000000ULL) ? wd2_os_monotonic_ns() : wd2_os_realtime_ns();
    if (abs_ns <= now_ns) {
        if (expired) *expired = 1;
        return 0;
    }
    uint64_t ms = (abs_ns - now_ns) / 1000000ULL;
    if (ms > 0x7fffffffULL) ms = 0x7fffffffULL;
    return (DWORD)ms;
}

/* ------------------------------------------------------------------ */
/* TLS template / allocation                                           */
/* ------------------------------------------------------------------ */

static uint8_t g_tls_template[4096];
static uint64_t g_tls_filesz = 0;
static uint64_t g_tls_memsz = 0;
static uint64_t g_tls_align = 8;

void wd2_host_threads_set_tls_template(const void* data, uint64_t filesz,
                                       uint64_t memsz, uint64_t align) {
    if (!data || filesz == 0 || filesz > sizeof(g_tls_template)) {
        g_tls_filesz = 0;
        g_tls_memsz = 0;
        g_tls_align = 8;
        return;
    }
    memcpy(g_tls_template, data, (size_t)filesz);
    g_tls_filesz = filesz;
    g_tls_memsz = memsz;
    g_tls_align = align ? align : 8;
}

static uint64_t ht_alloc_tls(void) {
    void* p = wd2_os_alloc_pages(0x10000);
    if (!p) return 0;
    uint64_t tp = (uint64_t)(uintptr_t)p + 0x8000;
    *(uint64_t*)(uintptr_t)tp = tp;
    *(uint64_t*)(uintptr_t)(tp + 0x28) = 0x5A5A5A5A5A5A5A00ULL;
    if (g_tls_filesz && g_tls_filesz <= sizeof(g_tls_template)) {
        uint64_t align = g_tls_align < 8 ? 8 : g_tls_align;
        uint64_t off = (g_tls_memsz + align - 1) & ~(align - 1);
        if (off > 0 && off + 0x100 < 0x8000) {
            memcpy((void*)(uintptr_t)(tp - off), g_tls_template, (size_t)g_tls_filesz);
        }
    }
    return tp;
}

uint64_t wd2_host_threads_alloc_tls(void) { return ht_alloc_tls(); }

/* ------------------------------------------------------------------ */
/* thread records                                                      */
/* ------------------------------------------------------------------ */

#define HT_MAX_KEYS 256

typedef struct ThreadRec {
    struct ThreadRec* next;
    uint64_t handle;
    Wd2ThreadHandle host_thread;
    int started;
    int is_main;
    int detachstate;   /* 0 = joinable, 1 = detached */
    int cyg_detached;
    int finished;
    int joining;
    int joined;
    uint64_t stack_base;
    uint64_t stack_size;
    uint64_t stack_top;
    uint64_t tls_base;
    uint64_t entry;
    uint64_t arg;
    uint64_t exit_value;
    int32_t priority;
    int32_t policy;
    uint64_t affinity;
    char name[32];
    uint64_t keys[HT_MAX_KEYS];
    jmp_buf exit_jmp;
    int exit_jmp_valid;
    DWORD host_tid;
    /* Diagnostics updated by the per-dispatch hook and host wait shims. */
    volatile const char* wait_kind;
    uint64_t wait_obj;
    uint64_t wait_arg;
    DWORD wait_started_ms;
    volatile const char* last_name;
    int last_sym;
    uint64_t last_ret;
    uint64_t last_args[3];
} ThreadRec;

static ThreadRec* g_threads = NULL;
static uint32_t g_thread_total = 0;
static uint32_t g_thread_live = 0;
static volatile LONG g_create_logs = 0;
static volatile LONG g_start_logs = 0;
static volatile LONG g_exit_logs = 0;

static ThreadRec* ht_current_locked(void) {
    if (g_tls_slot == TLS_OUT_OF_INDEXES) return NULL;
    return (ThreadRec*)TlsGetValue(g_tls_slot);
}
static ThreadRec* ht_current(void) {
    if (g_tls_slot == TLS_OUT_OF_INDEXES) return NULL;
    return (ThreadRec*)TlsGetValue(g_tls_slot);
}

static volatile LONG g_bt_logs = 0;

static void ht_call_hook(uint32_t sym_index, const char* name,
                         uint64_t retaddr, const uint64_t args[4],
                         uint64_t rbp, uint64_t rsp) {
    ThreadRec* r = ht_current();
    if (!r) return;
    r->last_sym = (int)sym_index;
    r->last_name = name;
    r->last_ret = retaddr;
    r->last_args[0] = args[0];
    r->last_args[1] = args[1];
    r->last_args[2] = args[2];
    if (strcmp(name, "sceKernelOpen") == 0) {
        static volatile LONG open_logs = 0;
        LONG n = InterlockedIncrement(&open_logs);
        if (n <= 400) {
            char pbuf[120];
            size_t pi = 0;
            const uint8_t* p = (const uint8_t*)(uintptr_t)args[0];
            if (p) {
                for (; pi + 1 < sizeof(pbuf); pi++) {
                    uint8_t ch = p[pi];
                    if (ch == 0) break;
                    pbuf[pi] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '?';
                }
            }
            pbuf[pi] = 0;
            fprintf(stderr,
                    "[hopen] #%ld main=%d h=%#llx entry=%#llx ret=%#llx path=%s flags=%#llx\n",
                    (long)n, r->is_main, (unsigned long long)r->handle,
                    (unsigned long long)r->entry, (unsigned long long)retaddr,
                    pbuf, (unsigned long long)args[1]);
        }
    }
    /* Temporary diagnostics: walk the guest frame chain when the main
     * thread is spinning in the startup wait at image offset 0x972a0. */
    if (retaddr == 0x2000972caULL) {
        LONG n = InterlockedIncrement(&g_bt_logs);
        if (n <= 6) {
            fprintf(stderr, "[bt] %ld name=%s rbp=%#llx rsp=%#llx a0=%#llx\n",
                    (long)n, name, (unsigned long long)rbp,
                    (unsigned long long)rsp, (unsigned long long)args[0]);
            uint64_t fp = rbp;
            for (int i = 0; i < 32 && fp >= 0x10000; i++) {
                uint64_t next = *(uint64_t*)(uintptr_t)fp;
                uint64_t ret = *(uint64_t*)(uintptr_t)(fp + 8);
                uint64_t off = ret >= 0x200000000ULL ? ret - 0x200000000ULL : ret;
                fprintf(stderr, "[bt]   #%-2d fp=%#llx ret=%#llx img=%#llx\n",
                        i, (unsigned long long)fp, (unsigned long long)ret,
                        (unsigned long long)off);
                if (next <= fp || next - fp > 0x100000) break;
                fp = next;
                if (fp == 0) break;
            }
        }
    }
}

static void ht_wait_begin(const char* kind, uint64_t obj, uint64_t arg) {
    ThreadRec* r = ht_current();
    if (!r) return;
    r->wait_obj = obj;
    r->wait_arg = arg;
    r->wait_started_ms = GetTickCount();
    r->wait_kind = kind;
}
static void ht_wait_end(void) {
    ThreadRec* r = ht_current();
    if (r) r->wait_kind = NULL;
}

static ThreadRec* ht_find_rec_locked(uint64_t handle) {
    if (!handle) return NULL;
    for (ThreadRec* r = g_threads; r; r = r->next) {
        if (r->handle == handle) return r;
    }
    return NULL;
}

/*
 * Lifted code keeps its C frames on the host stack. They are of the order of the
 * guest frames; the shims need some room too. Console memory is short, so the
 * size follows the guest stack.
 */
static int ht_create_host_thread(ThreadRec* rec, bool detached, void* (*fn)(void*)) {
    size_t size = 0;
    if (wd2_guest_is_lifted()) {
        size = 2 * (size_t)rec->stack_size;
        if (size < (1u << 20)) size = 1u << 20;
        if (size > (16u << 20)) size = 16u << 20;
    }
    return wd2_os_thread_start(&rec->host_thread, size, detached, fn, rec);
}

static void* ht_worker_main(void* param) {
    ThreadRec* rec = (ThreadRec*)param;
    rec->host_tid = GetCurrentThreadId();
    TlsSetValue(g_tls_slot, rec);
    ht_write_fs(rec->tls_base);
    wd2_native_bridge_set_guest_fs_base(rec->tls_base);
    LONG sn = InterlockedIncrement(&g_start_logs);
    if (sn <= 64) {
        fprintf(stderr, "[threads] start #%ld handle=%#llx name=%s entry=%#llx arg=%#llx\n",
                (long)sn, (unsigned long long)rec->handle, rec->name,
                (unsigned long long)rec->entry, (unsigned long long)rec->arg);
    }
    if (setjmp(rec->exit_jmp) == 0) {
        rec->exit_jmp_valid = 1;
        int64_t r = wd2_guest_enter(rec->entry, rec->arg, 0, rec->stack_top);
        rec->exit_value = (uint64_t)r;
    }
    rec->exit_jmp_valid = 0;
    ht_write_fs(g_host_fs_base);
    /* Reset the bridge's per-thread expected FS; no more guest code. */
    wd2_native_bridge_set_guest_fs_base(0);
    EnterCriticalSection(&g_lock);
    rec->finished = 1;
    if (g_thread_live > 0) g_thread_live--;
    WakeAllConditionVariable(&g_cv);
    LeaveCriticalSection(&g_lock);
    LONG en = InterlockedIncrement(&g_exit_logs);
    if (en <= 64) {
        fprintf(stderr, "[threads] exit handle=%#llx name=%s value=%#llx\n",
                (unsigned long long)rec->handle, rec->name,
                (unsigned long long)rec->exit_value);
    }
    return (void*)(uintptr_t)rec->exit_value;
}

/* ------------------------------------------------------------------ */
/* libSceFios2 callback thread                                         */
/* ------------------------------------------------------------------ */

typedef struct FiosCallback {
    struct FiosCallback* next;
    uint64_t call[5]; /* wd2_native_call4_thunk layout */
} FiosCallback;

static CONDITION_VARIABLE g_fios_cv = CONDITION_VARIABLE_INIT;
static FiosCallback* g_fios_head;
static FiosCallback** g_fios_tail = &g_fios_head;
static int g_fios_thread_started;

/* Runs op callbacks one at a time, in completion order, as a guest thread. */
static void* ht_fios_main(void* param) {
    ThreadRec* rec = (ThreadRec*)param;
    rec->host_tid = GetCurrentThreadId();
    TlsSetValue(g_tls_slot, rec);
    wd2_native_bridge_set_guest_fs_base(rec->tls_base);
    for (;;) {
        EnterCriticalSection(&g_lock);
        while (!g_fios_head) SleepConditionVariableCS(&g_fios_cv, &g_lock, INFINITE);
        FiosCallback* cb = g_fios_head;
        g_fios_head = cb->next;
        if (!g_fios_head) g_fios_tail = &g_fios_head;
        LeaveCriticalSection(&g_lock);
        ht_write_fs(rec->tls_base);
        wd2_guest_enter((uint64_t)(uintptr_t)wd2_native_call4_thunk,
                              (uint64_t)(uintptr_t)cb->call, 0, rec->stack_top);
        ht_write_fs(g_host_fs_base);
        free(cb);
    }
    return NULL;
}

/* Called with g_lock held. */
static int ht_fios_start_locked(void) {
    const uint64_t stack = 0x100000;
    ThreadRec* rec = (ThreadRec*)calloc(1, sizeof(*rec));
    if (!rec) return 0;
    rec->handle = (uint64_t)(uintptr_t)rec;
    rec->stack_size = stack;
    rec->stack_base = (uint64_t)(uintptr_t)wd2_os_alloc_pages((size_t)stack);
    rec->tls_base = ht_alloc_tls();
    rec->priority = 0x2bc;
    rec->affinity = 0x3f;
    rec->detachstate = 1;
    strcpy(rec->name, "fios-callback");
    if (rec->stack_base && rec->tls_base) {
        rec->stack_top = (rec->stack_base + stack - 0x1000) & ~0xFULL;
        rec->started = 1;
        if (ht_create_host_thread(rec, true, ht_fios_main) == 0) {
            rec->cyg_detached = 1;
            rec->next = g_threads;
            g_threads = rec;
            g_thread_total++;
            g_thread_live++;
            return 1;
        }
    }
    wd2_os_free_pages((void*)(uintptr_t)rec->stack_base);
    free(rec);
    return 0;
}

static void ht_fios_post(void* callback, void* context, SceFiosOp op, int32_t event, int32_t err) {
    FiosCallback* cb = (FiosCallback*)calloc(1, sizeof(*cb));
    if (cb) {
        cb->call[0] = (uint64_t)(uintptr_t)callback;
        cb->call[1] = (uint64_t)(uintptr_t)context;
        cb->call[2] = (uint32_t)op;
        cb->call[3] = (uint32_t)event;
        cb->call[4] = (uint32_t)err;
        EnterCriticalSection(&g_lock);
        if (!g_fios_thread_started) g_fios_thread_started = ht_fios_start_locked();
        if (g_fios_thread_started) {
            *g_fios_tail = cb;
            g_fios_tail = &cb->next;
            cb = NULL;
            WakeConditionVariable(&g_fios_cv);
        }
        LeaveCriticalSection(&g_lock);
        if (!cb) return;
        free(cb);
    }
    fprintf(stderr, "[fios] cannot run op callback %p: out of resources\n", callback);
}

void wd2_host_threads_init(void) {
    if (g_inited) return;
    InitializeCriticalSection(&g_lock);
    InitializeConditionVariable(&g_cv);
    g_tls_slot = TlsAlloc();
    g_host_fs_base = ht_read_fs();
    wd2_native_bridge_set_call_hook(ht_call_hook);
#ifdef WD2_OS_WINDOWS
    /* Raise the Windows timer resolution to 1 ms so short Sleep() calls do
     * not round up to the default 15.6 ms tick. Loaded dynamically so the
     * build does not depend on winmm. */
    HMODULE winmm = LoadLibraryA("winmm.dll");
    if (winmm) {
        typedef UINT (WINAPI *TimePeriodFn)(UINT);
        TimePeriodFn begin = (TimePeriodFn)(void*)GetProcAddress(winmm, "timeBeginPeriod");
        if (begin) begin(1);
    }
#endif
    wd2_fios_set_callback_poster(ht_fios_post);
    g_inited = 1;
}

void wd2_host_threads_set_main(uint64_t stack_base, uint64_t stack_size,
                               uint64_t tls_base) {
    if (!g_inited) wd2_host_threads_init();
    ThreadRec* rec = (ThreadRec*)calloc(1, sizeof(*rec));
    if (!rec) return;
    rec->handle = (uint64_t)(uintptr_t)rec;
    rec->is_main = 1;
    rec->started = 1;
    rec->host_tid = GetCurrentThreadId();
    rec->stack_base = stack_base;
    rec->stack_size = stack_size;
    rec->stack_top = (stack_base + stack_size) & ~0xFULL;
    rec->tls_base = tls_base;
    rec->priority = 0x2bc;
    rec->policy = 0;
    rec->affinity = 0x3f;
    strcpy(rec->name, "main");
    EnterCriticalSection(&g_lock);
    rec->next = g_threads;
    g_threads = rec;
    g_thread_total++;
    g_thread_live++;
    LeaveCriticalSection(&g_lock);
    TlsSetValue(g_tls_slot, rec);
}

/* Guest image range used to recognise return addresses in stack dumps. */
static uint64_t g_code_lo, g_code_hi;
void wd2_host_threads_set_code_range(uint64_t lo, uint64_t hi) { g_code_lo = lo; g_code_hi = hi; }

static int ht_is_return_address(uint64_t v) {
    if (v < g_code_lo + 8 || v >= g_code_hi) return 0;
    const uint8_t* p = (const uint8_t*)(uintptr_t)v;
    if (p[-5] == 0xE8) return 1;
    return (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) || (p[-3] == 0xFF && (p[-2] & 0xF8) == 0x50) ||
           (p[-6] == 0xFF && ((p[-5] & 0xF8) == 0x90 || p[-5] == 0x15));
}

#ifdef WD2_OS_WINDOWS
/* Where a thread is now: rip plus return addresses found on its guest stack. */
static void ht_dump_position(const ThreadRec* r) {
    if (!g_code_hi || r->finished || r->host_tid == GetCurrentThreadId()) return;
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, r->host_tid);
    if (!h) return;
    static uint64_t stack[1024];
    CONTEXT ctx;
    SIZE_T got = 0;
    memset(&ctx, 0, sizeof(ctx));
    ctx.ContextFlags = CONTEXT_CONTROL;
    /* Nothing between suspend and resume may take a lock the thread could hold. */
    if (SuspendThread(h) == (DWORD)-1) { CloseHandle(h); return; }
    int ok = GetThreadContext(h, &ctx) != 0;
    if (ok) {
        SIZE_T want = sizeof(stack);
        uint64_t top = r->stack_base + r->stack_size;
        if (ctx.Rsp >= r->stack_base && ctx.Rsp < top && top - ctx.Rsp < want) want = top - ctx.Rsp;
        ReadProcessMemory(GetCurrentProcess(), (const void*)(uintptr_t)ctx.Rsp, stack, want, &got);
    }
    ResumeThread(h);
    CloseHandle(h);
    if (!ok) return;
    printf("           rip=%#llx stack:", (unsigned long long)ctx.Rip);
    int n = 0;
    for (size_t i = 0; i < got / 8 && n < 14; i++)
        if (ht_is_return_address(stack[i])) { printf(" %llx", (unsigned long long)(stack[i] - g_code_lo)); n++; }
    printf("\n");
}
#else
static void ht_dump_position(const ThreadRec* r) { (void)r; (void)ht_is_return_address; }
#endif

void wd2_host_threads_dump(void) {
    if (!g_inited) return;
    EnterCriticalSection(&g_lock);
    printf("[threads] dump: created=%u live=%u usleep_calls=%lld usleep_us=%lld "
           "sleep_ms=%lld mutex_locks=%lld cond_waits=%lld ctw_calls=%lld "
           "ctw_wakes=%lld ctw_timeouts=%lld ctw_noflag=%lld\n",
           g_thread_total, g_thread_live,
           (long long)g_usleep_calls, (long long)g_usleep_requested_us,
           (long long)g_usleep_actual_ms, (long long)g_mutex_locks,
           (long long)g_cond_waits, (long long)g_ctw_calls,
           (long long)g_ctw_wakes, (long long)g_ctw_timeouts,
           (long long)g_ctw_noflag);
    unsigned shown = 0;
    DWORD now = GetTickCount();
    for (ThreadRec* r = g_threads; r && shown < 96; r = r->next, shown++) {
        const char* state = r->finished ? (r->joined ? "joined" : "finished") :
                            (r->started ? "running" : "created");
        printf("  %-8s tid=%-5lu handle=%#llx name=%-16s entry=%#llx arg=%#llx exit=%#llx "
               "stack=%#llx/%#llx prio=%d aff=%#llx%s\n",
               state, (unsigned long)r->host_tid,
               (unsigned long long)r->handle, r->name,
               (unsigned long long)r->entry, (unsigned long long)r->arg,
               (unsigned long long)r->exit_value,
               (unsigned long long)r->stack_base, (unsigned long long)r->stack_size,
               (int)r->priority,
               (unsigned long long)r->affinity,
               r->detachstate ? " detached" : "");
        const char* wk = (const char*)r->wait_kind;
        if (wk) {
            printf("           waiting=%s obj=%#llx arg=%llu for_ms=%lu\n", wk,
                   (unsigned long long)r->wait_obj, (unsigned long long)r->wait_arg,
                   (unsigned long)(now - r->wait_started_ms));
        }
        const char* ln = (const char*)r->last_name;
        if (ln) {
            printf("           last=%s sym=%d ret=%#llx a0=%#llx a1=%#llx a2=%#llx\n",
                   ln, r->last_sym, (unsigned long long)r->last_ret,
                   (unsigned long long)r->last_args[0],
                   (unsigned long long)r->last_args[1],
                   (unsigned long long)r->last_args[2]);
        }
        ht_dump_position(r);
    }
    LeaveCriticalSection(&g_lock);
}

/* ------------------------------------------------------------------ */
/* attributes (8-byte guest token stored in side table)                */
/* ------------------------------------------------------------------ */

#define HT_MAX_ATTR 1024
typedef struct HtAttr {
    int used;
    uint64_t stacksize;
    uint64_t stack_base;
    int32_t detachstate;
    int32_t inheritsched;
    int32_t policy;
    int32_t priority;
    uint64_t affinity;
} HtAttr;
static HtAttr g_attrs[HT_MAX_ATTR];

static void ht_attr_defaults(HtAttr* a) {
    a->stacksize = 0x100000;
    a->stack_base = 0;
    a->detachstate = 0;
    a->inheritsched = 0;
    a->policy = 0;
    a->priority = 0x2bc;
    a->affinity = 0x3f;
}

static HtAttr* ht_attr_lookup_locked(uint64_t guest_addr) {
    if (!guest_addr) return NULL;
    uint64_t tok = *(volatile uint64_t*)(uintptr_t)guest_addr;
    if (tok >= 1 && tok <= HT_MAX_ATTR && g_attrs[tok - 1].used) return &g_attrs[tok - 1];
    return NULL;
}

static HtAttr* ht_attr_get_locked(uint64_t guest_addr, int create, int reset_defaults) {
    if (!guest_addr) return NULL;
    HtAttr* a = ht_attr_lookup_locked(guest_addr);
    if (a) {
        if (reset_defaults) ht_attr_defaults(a);
        return a;
    }
    if (!create) return NULL;
    for (uint32_t i = 0; i < HT_MAX_ATTR; i++) {
        if (!g_attrs[i].used) {
            a = &g_attrs[i];
            memset(a, 0, sizeof(*a));
            a->used = 1;
            ht_attr_defaults(a);
            *(uint64_t*)(uintptr_t)guest_addr = (uint64_t)(i + 1);
            return a;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* mutex / cond / rwlock tables                                        */
/* ------------------------------------------------------------------ */

#define HT_MUTEX_SLOTS 4096
#define HT_COND_SLOTS 1024
#define HT_RWLOCK_SLOTS 512
#define HT_POSSEM_SLOTS 512

static uint32_t ht_hash(uint64_t addr, uint32_t mask) {
    uint64_t x = addr >> 4;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return (uint32_t)x & mask;
}

typedef struct HtMutex {
    int used;
    uint64_t addr;
    CRITICAL_SECTION cs;
} HtMutex;
static HtMutex g_mutexes[HT_MUTEX_SLOTS];

static HtMutex* ht_mutex_lookup_locked(uint64_t addr) {
    if (!addr) return NULL;
    uint32_t idx = ht_hash(addr, HT_MUTEX_SLOTS - 1);
    for (uint32_t n = 0; n < HT_MUTEX_SLOTS; n++) {
        HtMutex* m = &g_mutexes[idx];
        if (!m->used) return NULL;
        if (m->addr == addr) return m;
        idx = (idx + 1) & (HT_MUTEX_SLOTS - 1);
    }
    return NULL;
}

static HtMutex* ht_mutex_get_locked(uint64_t addr) {
    if (!addr) return NULL;
    uint32_t idx = ht_hash(addr, HT_MUTEX_SLOTS - 1);
    for (uint32_t n = 0; n < HT_MUTEX_SLOTS; n++) {
        HtMutex* m = &g_mutexes[idx];
        if (!m->used) {
            m->used = 1;
            m->addr = addr;
            InitializeCriticalSection(&m->cs);
            return m;
        }
        if (m->addr == addr) return m;
        idx = (idx + 1) & (HT_MUTEX_SLOTS - 1);
    }
    return NULL;
}

typedef struct HtCond {
    int used;
    uint64_t addr;
    CONDITION_VARIABLE cv;
} HtCond;
static HtCond g_conds[HT_COND_SLOTS];

static HtCond* ht_cond_lookup_locked(uint64_t addr) {
    if (!addr) return NULL;
    uint32_t idx = ht_hash(addr ^ 0x9e3779b97f4a7c15ULL, HT_COND_SLOTS - 1);
    for (uint32_t n = 0; n < HT_COND_SLOTS; n++) {
        HtCond* c = &g_conds[idx];
        if (!c->used) return NULL;
        if (c->addr == addr) return c;
        idx = (idx + 1) & (HT_COND_SLOTS - 1);
    }
    return NULL;
}

static HtCond* ht_cond_get_locked(uint64_t addr) {
    if (!addr) return NULL;
    uint32_t idx = ht_hash(addr ^ 0x9e3779b97f4a7c15ULL, HT_COND_SLOTS - 1);
    for (uint32_t n = 0; n < HT_COND_SLOTS; n++) {
        HtCond* c = &g_conds[idx];
        if (!c->used) {
            c->used = 1;
            c->addr = addr;
            InitializeConditionVariable(&c->cv);
            return c;
        }
        if (c->addr == addr) return c;
        idx = (idx + 1) & (HT_COND_SLOTS - 1);
    }
    return NULL;
}

typedef struct HtRwlock {
    int used;
    uint64_t addr;
    CRITICAL_SECTION cs;
    CONDITION_VARIABLE cv;
    int readers;
    int writer;
    DWORD writer_tid;
    int waiting_writers;
} HtRwlock;
static HtRwlock g_rwlocks[HT_RWLOCK_SLOTS];

static HtRwlock* ht_rwlock_get_locked(uint64_t addr) {
    if (!addr) return NULL;
    uint32_t idx = ht_hash(addr ^ 0x517cc1b727220a95ULL, HT_RWLOCK_SLOTS - 1);
    for (uint32_t n = 0; n < HT_RWLOCK_SLOTS; n++) {
        HtRwlock* r = &g_rwlocks[idx];
        if (!r->used) {
            r->used = 1;
            r->addr = addr;
            InitializeCriticalSection(&r->cs);
            InitializeConditionVariable(&r->cv);
            r->readers = 0;
            r->writer = 0;
            r->writer_tid = 0;
            r->waiting_writers = 0;
            return r;
        }
        if (r->addr == addr) return r;
        idx = (idx + 1) & (HT_RWLOCK_SLOTS - 1);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* pthread attribute shims                                             */
/* ------------------------------------------------------------------ */

static int64_t t_attr_init(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    if (!addr) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    ht_attr_get_locked(addr, 1, 1);
    LeaveCriticalSection(&g_lock);
    return 0;
}
static int64_t t_attr_destroy(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    if (!addr) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    HtAttr* a = ht_attr_lookup_locked(addr);
    if (a) {
        a->used = 0;
        *(uint64_t*)(uintptr_t)addr = 0;
    }
    LeaveCriticalSection(&g_lock);
    return 0;
}
static int64_t t_attr_setstacksize(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    uint64_t size = ht_u64(c, 1);
    EnterCriticalSection(&g_lock);
    HtAttr* a = ht_attr_get_locked(addr, 1, 0);
    if (a) a->stacksize = size;
    LeaveCriticalSection(&g_lock);
    return a ? 0 : ht_err(HT_EINVAL);
}
static int64_t t_attr_getstacksize(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    uint64_t* out = (uint64_t*)(uintptr_t)ht_ptr(c, 1);
    EnterCriticalSection(&g_lock);
    HtAttr* a = ht_attr_lookup_locked(addr);
    uint64_t v = a ? a->stacksize : 0x100000;
    LeaveCriticalSection(&g_lock);
    if (out) *out = v;
    return 0;
}
static int64_t t_attr_setdetachstate(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    EnterCriticalSection(&g_lock);
    HtAttr* a = ht_attr_get_locked(addr, 1, 0);
    if (a) a->detachstate = ht_i32(c, 1);
    LeaveCriticalSection(&g_lock);
    return a ? 0 : ht_err(HT_EINVAL);
}
static int64_t t_attr_setinheritsched(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    EnterCriticalSection(&g_lock);
    HtAttr* a = ht_attr_get_locked(addr, 1, 0);
    if (a) a->inheritsched = ht_i32(c, 1);
    LeaveCriticalSection(&g_lock);
    return a ? 0 : ht_err(HT_EINVAL);
}
static int64_t t_attr_setschedparam(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    const int32_t* param = (const int32_t*)(uintptr_t)ht_ptr(c, 1);
    int32_t prio = param ? *param : 0;
    EnterCriticalSection(&g_lock);
    HtAttr* a = ht_attr_get_locked(addr, 1, 0);
    if (a) a->priority = prio;
    LeaveCriticalSection(&g_lock);
    return a ? 0 : ht_err(HT_EINVAL);
}
static int64_t t_attr_getschedparam(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    int32_t* out = (int32_t*)(uintptr_t)ht_ptr(c, 1);
    EnterCriticalSection(&g_lock);
    HtAttr* a = ht_attr_lookup_locked(addr);
    int32_t prio = a ? a->priority : 0x2bc;
    LeaveCriticalSection(&g_lock);
    if (out) *out = prio;
    return 0;
}
static int64_t t_attr_setschedpolicy(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    EnterCriticalSection(&g_lock);
    HtAttr* a = ht_attr_get_locked(addr, 1, 0);
    if (a) a->policy = ht_i32(c, 1);
    LeaveCriticalSection(&g_lock);
    return a ? 0 : ht_err(HT_EINVAL);
}
static int64_t t_attr_setaffinity(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    uint64_t mask = ht_u64(c, 1);
    EnterCriticalSection(&g_lock);
    HtAttr* a = ht_attr_get_locked(addr, 1, 0);
    if (a) a->affinity = mask;
    LeaveCriticalSection(&g_lock);
    return a ? 0 : ht_err(HT_EINVAL);
}
static int64_t t_attr_get(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t handle = ht_u64(c, 0);
    uint64_t addr = ht_ptr(c, 1);
    EnterCriticalSection(&g_lock);
    ThreadRec* r = ht_find_rec_locked(handle);
    HtAttr* a = ht_attr_get_locked(addr, 1, 0);
    if (a && r) {
        a->stacksize = r->stack_size;
        a->stack_base = r->stack_base;
        a->detachstate = r->detachstate;
        a->policy = r->policy;
        a->priority = r->priority;
        a->affinity = r->affinity;
    }
    LeaveCriticalSection(&g_lock);
    return (r && a) ? 0 : ht_err(HT_EINVAL);
}
static int64_t t_attr_getstack(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    uint64_t* out_addr = (uint64_t*)(uintptr_t)ht_ptr(c, 1);
    uint64_t* out_size = (uint64_t*)(uintptr_t)ht_ptr(c, 2);
    EnterCriticalSection(&g_lock);
    HtAttr* a = ht_attr_lookup_locked(addr);
    uint64_t base = a ? a->stack_base : 0;
    uint64_t size = a ? a->stacksize : 0;
    LeaveCriticalSection(&g_lock);
    if (out_addr) *out_addr = base;
    if (out_size) *out_size = size;
    return 0;
}

/* ------------------------------------------------------------------ */
/* thread shims                                                        */
/* ------------------------------------------------------------------ */

static int64_t t_pthread_create(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t out_addr = ht_ptr(c, 0);
    uint64_t attr_addr = ht_ptr(c, 1);
    uint64_t entry = ht_ptr(c, 2);
    uint64_t arg = ht_ptr(c, 3);
    uint64_t name_addr = ht_ptr(c, 4);
    if (!entry) return ht_err(HT_EINVAL);

    uint64_t stacksize = 0x100000;
    int32_t detachstate = 0, policy = 0, priority = 0x2bc;
    uint64_t affinity = 0x3f;
    char name[32];
    strcpy(name, "thread");
    if (name_addr) {
        const char* p = (const char*)(uintptr_t)name_addr;
        size_t n = 0;
        while (n < sizeof(name) - 1 && p[n]) { name[n] = p[n]; n++; }
        name[n] = 0;
    }

    EnterCriticalSection(&g_lock);
    if (attr_addr) {
        HtAttr* a = ht_attr_lookup_locked(attr_addr);
        if (a) {
            stacksize = a->stacksize;
            detachstate = a->detachstate;
            policy = a->policy;
            priority = a->priority;
            affinity = a->affinity;
        }
    }
    LeaveCriticalSection(&g_lock);

    if (stacksize == 0) stacksize = 0x100000;
    /* Host shims and the dispatcher run on the guest stack, so keep a
     * comfortable floor even when the engine asks for very small stacks. */
    if (stacksize < 0x40000) stacksize = 0x40000;
    if (stacksize > 0x2000000) stacksize = 0x2000000;
    stacksize = (stacksize + 0xffff) & ~0xffffULL;

    ThreadRec* rec = (ThreadRec*)calloc(1, sizeof(*rec));
    if (!rec) return ht_err(HT_ENOMEM);
    rec->handle = (uint64_t)(uintptr_t)rec;
    rec->entry = entry;
    rec->arg = arg;
    rec->stack_size = stacksize;
    rec->detachstate = detachstate ? 1 : 0;
    rec->policy = policy;
    rec->priority = priority;
    rec->affinity = affinity;
    strncpy(rec->name, name, sizeof(rec->name) - 1);

    rec->stack_base = (uint64_t)(uintptr_t)wd2_os_alloc_pages((size_t)stacksize);
    rec->tls_base = ht_alloc_tls();
    if (!rec->stack_base || !rec->tls_base) {
        wd2_os_free_pages((void*)(uintptr_t)rec->stack_base);
        free(rec);
        return ht_err(HT_ENOMEM);
    }
    rec->stack_top = (rec->stack_base + stacksize - 0x1000) & ~0xFULL;

    EnterCriticalSection(&g_lock);
    rec->next = g_threads;
    g_threads = rec;
    g_thread_total++;
    g_thread_live++;
    LeaveCriticalSection(&g_lock);

    rec->cyg_detached = rec->detachstate;
    if (ht_create_host_thread(rec, rec->detachstate, ht_worker_main) != 0) {
        EnterCriticalSection(&g_lock);
        rec->finished = 1;
        rec->joined = 1;
        if (g_thread_live > 0) g_thread_live--;
        WakeAllConditionVariable(&g_cv);
        LeaveCriticalSection(&g_lock);
        wd2_os_free_pages((void*)(uintptr_t)rec->stack_base);
        return ht_err(HT_EAGAIN);
    }
    EnterCriticalSection(&g_lock);
    rec->started = 1;
    LeaveCriticalSection(&g_lock);
    if (out_addr) *(uint64_t*)(uintptr_t)out_addr = rec->handle;

    LONG cn = InterlockedIncrement(&g_create_logs);
    if (cn <= 64) {
        fprintf(stderr,
                "[threads] create #%ld handle=%#llx name=%s entry=%#llx arg=%#llx "
                "stack=0x%llx tls=0x%llx detach=%d prio=%d aff=0x%llx\n",
                (long)cn, (unsigned long long)rec->handle, rec->name,
                (unsigned long long)entry, (unsigned long long)arg,
                (unsigned long long)stacksize, (unsigned long long)rec->tls_base,
                rec->detachstate, (int)priority, (unsigned long long)affinity);
    }
    return 0;
}

static int64_t t_pthread_join(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t handle = ht_u64(c, 0);
    uint64_t retval_addr = ht_ptr(c, 1);
    EnterCriticalSection(&g_lock);
    ThreadRec* rec = ht_find_rec_locked(handle);
    ThreadRec* self = ht_current_locked();
    if (!rec) {
        LeaveCriticalSection(&g_lock);
        return ht_err(HT_ESRCH);
    }
    if (rec == self) {
        LeaveCriticalSection(&g_lock);
        return ht_err(HT_EDEADLK);
    }
    if (rec->is_main || rec->detachstate || rec->joining || rec->joined) {
        LeaveCriticalSection(&g_lock);
        return ht_err(HT_EOPNOTSUP);
    }
    rec->joining = 1;
    if (!rec->finished) ht_wait_begin("join", handle, 0);
    while (!rec->finished) {
        InterlockedIncrement64(&g_cond_waits);
        SleepConditionVariableCS(&g_cv, &g_lock, INFINITE);
    }
    if (rec->finished) ht_wait_end();
    int need_join = !rec->cyg_detached;
    LeaveCriticalSection(&g_lock);

    if (need_join) wd2_os_thread_join(rec->host_thread);

    EnterCriticalSection(&g_lock);
    rec->joining = 0;
    rec->joined = 1;
    uint64_t value = rec->exit_value;
    LeaveCriticalSection(&g_lock);
    if (retval_addr) *(uint64_t*)(uintptr_t)retval_addr = value;
    return 0;
}

static int64_t t_pthread_detach(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t handle = ht_u64(c, 0);
    EnterCriticalSection(&g_lock);
    ThreadRec* rec = ht_find_rec_locked(handle);
    if (!rec) {
        LeaveCriticalSection(&g_lock);
        return ht_err(HT_ESRCH);
    }
    rec->detachstate = 1;
    int do_detach = !rec->cyg_detached && rec->started && !rec->joined;
    if (do_detach) rec->cyg_detached = 1;
    int is_main = rec->is_main;
    LeaveCriticalSection(&g_lock);
    if (do_detach && !is_main) wd2_os_thread_detach(rec->host_thread);
    return 0;
}

static int64_t t_pthread_exit(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t value = ht_u64(c, 0);
    ThreadRec* rec = ht_current();
    if (rec && !rec->is_main && rec->exit_jmp_valid) {
        rec->exit_value = value;
        longjmp(rec->exit_jmp, 1);
    }
    wd2_runtime_request_exit(0, 0);
    return 0;
}

static int64_t t_pthread_self(Wd2ImportCall* c, void* u) {
    (void)c; (void)u;
    ThreadRec* rec = ht_current();
    return (int64_t)(rec ? rec->handle : 0);
}

static int64_t t_pthread_rename(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t handle = ht_u64(c, 0);
    const char* name = (const char*)(uintptr_t)ht_ptr(c, 1);
    EnterCriticalSection(&g_lock);
    ThreadRec* rec = ht_find_rec_locked(handle);
    if (rec && name) {
        size_t n = 0;
        while (n < sizeof(rec->name) - 1 && name[n]) { rec->name[n] = name[n]; n++; }
        rec->name[n] = 0;
    }
    LeaveCriticalSection(&g_lock);
    return rec ? 0 : ht_err(HT_ESRCH);
}

static int64_t t_pthread_setprio(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t handle = ht_u64(c, 0);
    int32_t prio = ht_i32(c, 1);
    EnterCriticalSection(&g_lock);
    ThreadRec* rec = ht_find_rec_locked(handle);
    if (rec) rec->priority = prio;
    LeaveCriticalSection(&g_lock);
    return rec ? 0 : ht_err(HT_ESRCH);
}

static int64_t t_pthread_getprio(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t handle = ht_u64(c, 0);
    int32_t* out = (int32_t*)(uintptr_t)ht_ptr(c, 1);
    EnterCriticalSection(&g_lock);
    ThreadRec* rec = ht_find_rec_locked(handle);
    int32_t prio = rec ? rec->priority : 0;
    LeaveCriticalSection(&g_lock);
    if (!rec) return ht_err(HT_ESRCH);
    if (out) *out = prio;
    return 0;
}

static int64_t t_pthread_setaffinity(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t handle = ht_u64(c, 0);
    uint64_t mask = ht_u64(c, 1);
    EnterCriticalSection(&g_lock);
    ThreadRec* rec = ht_find_rec_locked(handle);
    if (rec) rec->affinity = mask;
    LeaveCriticalSection(&g_lock);
    return rec ? 0 : ht_err(HT_ESRCH);
}

static int64_t t_pthread_getaffinity(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t handle = ht_u64(c, 0);
    uint64_t* out = (uint64_t*)(uintptr_t)ht_ptr(c, 1);
    EnterCriticalSection(&g_lock);
    ThreadRec* rec = ht_find_rec_locked(handle);
    uint64_t mask = rec ? rec->affinity : 0;
    LeaveCriticalSection(&g_lock);
    if (!rec) return ht_err(HT_ESRCH);
    if (out) *out = mask;
    return 0;
}

static int64_t t_pthread_setschedparam(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t handle = ht_u64(c, 0);
    int32_t policy = ht_i32(c, 1);
    const int32_t* param = (const int32_t*)(uintptr_t)ht_ptr(c, 2);
    EnterCriticalSection(&g_lock);
    ThreadRec* rec = ht_find_rec_locked(handle);
    if (rec) {
        rec->policy = policy;
        if (param) rec->priority = *param;
    }
    LeaveCriticalSection(&g_lock);
    return rec ? 0 : ht_err(HT_ESRCH);
}

static int64_t t_pthread_getschedparam(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t handle = ht_u64(c, 0);
    int32_t* out_policy = (int32_t*)(uintptr_t)ht_ptr(c, 1);
    int32_t* out_param = (int32_t*)(uintptr_t)ht_ptr(c, 2);
    EnterCriticalSection(&g_lock);
    ThreadRec* rec = ht_find_rec_locked(handle);
    int32_t policy = rec ? rec->policy : 0;
    int32_t prio = rec ? rec->priority : 0;
    LeaveCriticalSection(&g_lock);
    if (!rec) return ht_err(HT_ESRCH);
    if (out_policy) *out_policy = policy;
    if (out_param) *out_param = prio;
    return 0;
}

static int64_t t_pthread_yield(Wd2ImportCall* c, void* u) {
    (void)c; (void)u;
    SwitchToThread();
    return 0;
}

/* ------------------------------------------------------------------ */
/* mutex / cond / rwlock shims                                         */
/* ------------------------------------------------------------------ */

static int64_t t_mutexattr_init(Wd2ImportCall* c, void* u) {
    (void)u;
    void* p = (void*)(uintptr_t)ht_ptr(c, 0);
    if (p) memset(p, 0, 8);
    return 0;
}
static int64_t t_mutexattr_destroy(Wd2ImportCall* c, void* u) {
    (void)c; (void)u;
    return 0;
}
static int64_t t_mutexattr_settype(Wd2ImportCall* c, void* u) {
    (void)u;
    void* p = (void*)(uintptr_t)ht_ptr(c, 0);
    int32_t type = ht_i32(c, 1);
    if (p) *(int32_t*)p = type;
    return 0;
}
static int64_t t_mutexattr_setprotocol(Wd2ImportCall* c, void* u) {
    (void)u;
    void* p = (void*)(uintptr_t)ht_ptr(c, 0);
    int32_t proto = ht_i32(c, 1);
    if (p) ((int32_t*)p)[1] = proto;
    return 0;
}

static int64_t t_mutex_init(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    if (!addr) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    HtMutex* m = ht_mutex_lookup_locked(addr);
    if (m) {
        DeleteCriticalSection(&m->cs);
        InitializeCriticalSection(&m->cs);
    } else {
        ht_mutex_get_locked(addr);
    }
    LeaveCriticalSection(&g_lock);
    memset((void*)(uintptr_t)addr, 0, 8);
    return 0;
}
static int64_t t_mutex_destroy(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    if (addr) memset((void*)(uintptr_t)addr, 0, 8);
    return 0;
}
static int64_t t_mutex_lock(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    if (!addr) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    HtMutex* m = ht_mutex_get_locked(addr);
    LeaveCriticalSection(&g_lock);
    if (!m) return ht_err(HT_ENOMEM);
    InterlockedIncrement64(&g_mutex_locks);
    ht_wait_begin("mutex", addr, 0);
    EnterCriticalSection(&m->cs);
    ht_wait_end();
    return 0;
}
static int64_t t_mutex_trylock(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    if (!addr) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    HtMutex* m = ht_mutex_get_locked(addr);
    LeaveCriticalSection(&g_lock);
    if (!m) return ht_err(HT_ENOMEM);
    return TryEnterCriticalSection(&m->cs) ? 0 : ht_err(HT_EBUSY);
}
static int64_t t_mutex_timedlock(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    /* Orbis scePthreadMutexTimedlock(mutex, SceKernelUseconds usec): relative
     * timeout by value, not a struct timespec pointer. */
    uint64_t usec = ht_u64(c, 1);
    if (!addr) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    HtMutex* m = ht_mutex_get_locked(addr);
    LeaveCriticalSection(&g_lock);
    if (!m) return ht_err(HT_ENOMEM);
    DWORD rel = (DWORD)((usec + 999ULL) / 1000ULL);
    if (rel == 0) return TryEnterCriticalSection(&m->cs) ? 0 : ht_err(HT_ETIMEDOUT);
    if (rel == INFINITE) rel = INFINITE - 1;
    uint64_t deadline = GetTickCount64() + rel;
    ht_wait_begin("mutex_timed", addr, usec);
    for (;;) {
        if (TryEnterCriticalSection(&m->cs)) { ht_wait_end(); return 0; }
        if (GetTickCount64() >= deadline) { ht_wait_end(); return ht_err(HT_ETIMEDOUT); }
        SwitchToThread();
    }
}
static int64_t t_mutex_unlock(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    if (!addr) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    HtMutex* m = ht_mutex_lookup_locked(addr);
    LeaveCriticalSection(&g_lock);
    if (!m) return 0;
    LeaveCriticalSection(&m->cs);
    return 0;
}

static int64_t t_cond_init(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    if (!addr) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    HtCond* cond = ht_cond_lookup_locked(addr);
    if (cond) {
        InitializeConditionVariable(&cond->cv);
    } else {
        ht_cond_get_locked(addr);
    }
    LeaveCriticalSection(&g_lock);
    memset((void*)(uintptr_t)addr, 0, 8);
    return 0;
}
static int64_t t_cond_destroy(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    if (addr) memset((void*)(uintptr_t)addr, 0, 8);
    return 0;
}
static int64_t ht_cond_wait_impl(uint64_t cond_addr, uint64_t mutex_addr,
                                 int timed, uint64_t usec) {
    if (!cond_addr || !mutex_addr) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    HtCond* cond = ht_cond_lookup_locked(cond_addr);
    if (!cond) cond = ht_cond_get_locked(cond_addr);
    HtMutex* m = ht_mutex_get_locked(mutex_addr);
    LeaveCriticalSection(&g_lock);
    if (!cond || !m) return ht_err(HT_ENOMEM);
    DWORD wait_ms = INFINITE;
    if (timed) {
        /* A zero timeout is a pure poll; return ETIMEDOUT without waiting. */
        if (usec == 0) return ht_err(HT_ETIMEDOUT);
        uint64_t ms = (usec + 999ULL) / 1000ULL;
        if (ms > 0x7fffffffULL) ms = 0x7fffffffULL;
        wait_ms = (DWORD)ms;
    }
    InterlockedIncrement64(&g_cond_waits);
    ht_wait_begin("cond", cond_addr, wait_ms);
    BOOL ok = SleepConditionVariableCS(&cond->cv, &m->cs, wait_ms);
    DWORD err = ok ? 0 : GetLastError(); /* ht_wait_end() clears the last error */
    ht_wait_end();
    if (!ok) {
        if (err == ERROR_TIMEOUT) return ht_err(HT_ETIMEDOUT);
        return ht_err(HT_EINVAL);
    }
    return 0;
}
static int64_t t_cond_wait(Wd2ImportCall* c, void* u) {
    (void)u;
    return ht_cond_wait_impl(ht_ptr(c, 0), ht_ptr(c, 1), 0, 0);
}
static int64_t t_cond_timedwait(Wd2ImportCall* c, void* u) {
    (void)u;
    /* Orbis scePthreadCondTimedwait(cond, mutex, SceKernelUseconds usec):
     * relative timeout by value, not a struct timespec pointer. */
    uint64_t cond_addr = ht_ptr(c, 0);
    uint64_t usec = ht_u64(c, 2);
    int64_t r = ht_cond_wait_impl(cond_addr, ht_ptr(c, 1), 1, usec);
    long long call_no = InterlockedIncrement64(&g_ctw_calls);
    if (r == ht_err(HT_ETIMEDOUT)) {
        InterlockedIncrement64(&g_ctw_timeouts);
    } else if (r == 0) {
        long long wake_no = InterlockedIncrement64(&g_ctw_wakes);
        uint8_t sig = cond_addr ? *(volatile uint8_t*)(uintptr_t)(cond_addr + 0x11) : 0;
        if (sig == 0) InterlockedIncrement64(&g_ctw_noflag);
        if (wake_no <= 16 || (sig == 0 && (call_no % 1000) == 0)) {
            fprintf(stderr,
                    "[ctw] wake#%lld call#%lld cond=%#llx usec=%llu sig=%u ret=%#llx\n",
                    wake_no, call_no, (unsigned long long)cond_addr,
                    (unsigned long long)usec, sig,
                    (unsigned long long)wd2_shim_last_retaddr());
        }
    } else if (call_no <= 8) {
        fprintf(stderr, "[ctw] err#%lld cond=%#llx usec=%llu r=%#llx\n",
                call_no, (unsigned long long)cond_addr,
                (unsigned long long)usec, (unsigned long long)r);
    }
    return r;
}
static int64_t t_cond_signal(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    EnterCriticalSection(&g_lock);
    HtCond* cond = ht_cond_lookup_locked(addr);
    LeaveCriticalSection(&g_lock);
    if (cond) WakeConditionVariable(&cond->cv);
    return 0;
}
static int64_t t_cond_broadcast(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    EnterCriticalSection(&g_lock);
    HtCond* cond = ht_cond_lookup_locked(addr);
    LeaveCriticalSection(&g_lock);
    if (cond) WakeAllConditionVariable(&cond->cv);
    return 0;
}

static int64_t t_rwlock_init(Wd2ImportCall* c, void* u) {
    (void)c; (void)u;
    uint64_t addr = ht_ptr(c, 0);
    if (!addr) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    HtRwlock* r = ht_rwlock_get_locked(addr);
    if (r) {
        r->readers = 0;
        r->writer = 0;
        r->writer_tid = 0;
        r->waiting_writers = 0;
        WakeAllConditionVariable(&r->cv);
    }
    LeaveCriticalSection(&g_lock);
    memset((void*)(uintptr_t)addr, 0, 8);
    return 0;
}
static int64_t t_rwlock_destroy(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    if (addr) memset((void*)(uintptr_t)addr, 0, 8);
    return 0;
}
static int64_t t_rwlock_rdlock(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    if (!addr) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    HtRwlock* r = ht_rwlock_get_locked(addr);
    LeaveCriticalSection(&g_lock);
    if (!r) return ht_err(HT_ENOMEM);
    EnterCriticalSection(&r->cs);
    if (r->writer || r->waiting_writers > 0) ht_wait_begin("rwlock_rd", addr, 0);
    while (r->writer || r->waiting_writers > 0) {
        InterlockedIncrement64(&g_cond_waits);
        SleepConditionVariableCS(&r->cv, &r->cs, INFINITE);
    }
    ht_wait_end();
    r->readers++;
    LeaveCriticalSection(&r->cs);
    return 0;
}
static int64_t t_rwlock_wrlock(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    if (!addr) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    HtRwlock* r = ht_rwlock_get_locked(addr);
    LeaveCriticalSection(&g_lock);
    if (!r) return ht_err(HT_ENOMEM);
    EnterCriticalSection(&r->cs);
    r->waiting_writers++;
    if (r->writer || r->readers > 0) ht_wait_begin("rwlock_wr", addr, 0);
    while (r->writer || r->readers > 0) {
        InterlockedIncrement64(&g_cond_waits);
        SleepConditionVariableCS(&r->cv, &r->cs, INFINITE);
    }
    ht_wait_end();
    r->waiting_writers--;
    r->writer = 1;
    r->writer_tid = GetCurrentThreadId();
    LeaveCriticalSection(&r->cs);
    return 0;
}
static int64_t t_rwlock_trywrlock(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    if (!addr) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    HtRwlock* r = ht_rwlock_get_locked(addr);
    LeaveCriticalSection(&g_lock);
    if (!r) return ht_err(HT_ENOMEM);
    EnterCriticalSection(&r->cs);
    if (!r->writer && r->readers == 0) {
        r->writer = 1;
        r->writer_tid = GetCurrentThreadId();
        LeaveCriticalSection(&r->cs);
        return 0;
    }
    LeaveCriticalSection(&r->cs);
    return ht_err(HT_EBUSY);
}
static int64_t t_rwlock_unlock(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    if (!addr) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    HtRwlock* r = NULL;
    {
        uint32_t idx = ht_hash(addr ^ 0x517cc1b727220a95ULL, HT_RWLOCK_SLOTS - 1);
        for (uint32_t n = 0; n < HT_RWLOCK_SLOTS; n++) {
            HtRwlock* cand = &g_rwlocks[idx];
            if (!cand->used) break;
            if (cand->addr == addr) { r = cand; break; }
            idx = (idx + 1) & (HT_RWLOCK_SLOTS - 1);
        }
    }
    LeaveCriticalSection(&g_lock);
    if (!r) return 0;
    EnterCriticalSection(&r->cs);
    DWORD tid = GetCurrentThreadId();
    if (r->writer && r->writer_tid == tid) {
        r->writer = 0;
        r->writer_tid = 0;
    } else if (r->readers > 0) {
        r->readers--;
    }
    WakeAllConditionVariable(&r->cv);
    LeaveCriticalSection(&r->cs);
    return 0;
}

/* ------------------------------------------------------------------ */
/* pthread keys                                                        */
/* ------------------------------------------------------------------ */

static uint8_t g_key_used[HT_MAX_KEYS];

static int64_t t_key_create(Wd2ImportCall* c, void* u) {
    (void)u;
    uint32_t* out = (uint32_t*)(uintptr_t)ht_ptr(c, 0);
    EnterCriticalSection(&g_lock);
    int found = -1;
    for (int i = 0; i < HT_MAX_KEYS; i++) {
        if (!g_key_used[i]) { g_key_used[i] = 1; found = i; break; }
    }
    LeaveCriticalSection(&g_lock);
    if (found < 0) return ht_err(HT_EAGAIN);
    if (out) *out = (uint32_t)found;
    return 0;
}
static int64_t t_key_delete(Wd2ImportCall* c, void* u) {
    (void)u;
    uint32_t key = (uint32_t)ht_u64(c, 0);
    if (key >= HT_MAX_KEYS) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    g_key_used[key] = 0;
    for (ThreadRec* r = g_threads; r; r = r->next) r->keys[key] = 0;
    LeaveCriticalSection(&g_lock);
    return 0;
}
static int64_t t_getspecific(Wd2ImportCall* c, void* u) {
    (void)u;
    uint32_t key = (uint32_t)ht_u64(c, 0);
    if (key >= HT_MAX_KEYS) return 0;
    ThreadRec* rec = ht_current();
    return rec ? (int64_t)rec->keys[key] : 0;
}
static int64_t t_setspecific(Wd2ImportCall* c, void* u) {
    (void)u;
    uint32_t key = (uint32_t)ht_u64(c, 0);
    uint64_t value = ht_u64(c, 1);
    if (key >= HT_MAX_KEYS) return ht_err(HT_EINVAL);
    ThreadRec* rec = ht_current();
    if (!rec) return ht_err(HT_ESRCH);
    rec->keys[key] = value;
    return 0;
}

/* ------------------------------------------------------------------ */
/* libkernel sema / event flag / POSIX sem                             */
/* ------------------------------------------------------------------ */

#define HT_MAX_SEMA 256
#define HT_MAX_EF 256
typedef struct HtSema { int used; int count; int max; } HtSema;
typedef struct HtEf { int used; uint64_t bits; } HtEf;
static HtSema g_semas[HT_MAX_SEMA];
static HtEf g_efs[HT_MAX_EF];

typedef struct HtPosSem {
    int used;
    uint64_t addr;
    unsigned count;
} HtPosSem;
static HtPosSem g_possems[HT_POSSEM_SLOTS];

static HtPosSem* ht_possem_get_locked(uint64_t addr) {
    if (!addr) return NULL;
    uint32_t idx = ht_hash(addr ^ 0xa0761d6478bd642fULL, HT_POSSEM_SLOTS - 1);
    for (uint32_t n = 0; n < HT_POSSEM_SLOTS; n++) {
        HtPosSem* s = &g_possems[idx];
        if (!s->used) {
            s->used = 1;
            s->addr = addr;
            s->count = 0;
            return s;
        }
        if (s->addr == addr) return s;
        idx = (idx + 1) & (HT_POSSEM_SLOTS - 1);
    }
    return NULL;
}
static HtPosSem* ht_possem_lookup_locked(uint64_t addr) {
    if (!addr) return NULL;
    uint32_t idx = ht_hash(addr ^ 0xa0761d6478bd642fULL, HT_POSSEM_SLOTS - 1);
    for (uint32_t n = 0; n < HT_POSSEM_SLOTS; n++) {
        HtPosSem* s = &g_possems[idx];
        if (!s->used) return NULL;
        if (s->addr == addr) return s;
        idx = (idx + 1) & (HT_POSSEM_SLOTS - 1);
    }
    return NULL;
}

/* Kernel object handles are stored by the guest as 64-bit values; use id + 1
 * so a zeroed handle never aliases a live object. */
static int ht_obj_id(uint64_t handle) {
    if (handle == 0 || handle > 0x10000) return -1;
    return (int)(handle - 1);
}

static int64_t t_create_sema(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t out_addr = ht_ptr(c, 0);
    (void)ht_ptr(c, 1); /* name */
    (void)ht_i32(c, 2); /* attr */
    int init_count = ht_i32(c, 3);
    int max_count = ht_i32(c, 4);
    if (!out_addr) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    int id = -1;
    for (int i = 0; i < HT_MAX_SEMA; i++) {
        if (!g_semas[i].used) {
            g_semas[i].used = 1;
            g_semas[i].count = init_count;
            g_semas[i].max = max_count;
            id = i;
            break;
        }
    }
    if (id >= 0) *(uint64_t*)(uintptr_t)out_addr = (uint64_t)(id + 1);
    LeaveCriticalSection(&g_lock);
    return id >= 0 ? 0 : ht_err(HT_ENOMEM);
}
static int64_t t_delete_sema(Wd2ImportCall* c, void* u) {
    (void)u;
    int id = ht_obj_id(ht_u64(c, 0));
    if (id < 0 || id >= HT_MAX_SEMA) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    g_semas[id].used = 0;
    WakeAllConditionVariable(&g_cv);
    LeaveCriticalSection(&g_lock);
    return 0;
}
static int64_t t_signal_sema(Wd2ImportCall* c, void* u) {
    (void)u;
    int id = ht_obj_id(ht_u64(c, 0));
    int count = ht_i32(c, 1);
    if (id < 0 || id >= HT_MAX_SEMA) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    if (!g_semas[id].used) {
        LeaveCriticalSection(&g_lock);
        return ht_err(HT_ESRCH);
    }
    g_semas[id].count += count;
    if (g_semas[id].max > 0 && g_semas[id].count > g_semas[id].max)
        g_semas[id].count = g_semas[id].max;
    WakeAllConditionVariable(&g_cv);
    LeaveCriticalSection(&g_lock);
    return 0;
}
static int64_t t_poll_sema(Wd2ImportCall* c, void* u) {
    (void)u;
    int id = ht_obj_id(ht_u64(c, 0));
    int need = ht_i32(c, 1);
    if (id < 0 || id >= HT_MAX_SEMA) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    if (!g_semas[id].used) {
        LeaveCriticalSection(&g_lock);
        return ht_err(HT_ESRCH);
    }
    if (g_semas[id].count >= need) {
        g_semas[id].count -= need;
        LeaveCriticalSection(&g_lock);
        return 0;
    }
    LeaveCriticalSection(&g_lock);
    return ht_err(HT_SEMA_ZERO);
}
static int64_t t_wait_sema(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t handle = ht_u64(c, 0);
    int id = ht_obj_id(handle);
    int need = ht_i32(c, 1);
    const uint32_t* timeout = (const uint32_t*)(uintptr_t)ht_ptr(c, 2);
    if (id < 0 || id >= HT_MAX_SEMA) return ht_err(HT_EINVAL);
    if (timeout && *timeout == 0) {
        /* Zero timeout: poll once. */
        int64_t r = t_poll_sema(c, NULL);
        return r == ht_err(HT_SEMA_ZERO) ? ht_err(HT_ETIMEDOUT) : r;
    }
    uint64_t deadline = 0;
    if (timeout) {
        DWORD ms = (*timeout + 999u) / 1000u;
        deadline = GetTickCount64() + ms;
    }
    EnterCriticalSection(&g_lock);
    for (;;) {
        if (!g_semas[id].used) {
            LeaveCriticalSection(&g_lock);
            return ht_err(HT_ESRCH);
        }
        if (g_semas[id].count >= need) {
            g_semas[id].count -= need;
            LeaveCriticalSection(&g_lock);
            return 0;
        }
        DWORD wait_ms = INFINITE;
        if (timeout) {
            uint64_t now = GetTickCount64();
            if (now >= deadline) {
                LeaveCriticalSection(&g_lock);
                return ht_err(HT_ETIMEDOUT);
            }
            wait_ms = (DWORD)(deadline - now);
        }
        ht_wait_begin("sema", handle, need);
        SleepConditionVariableCS(&g_cv, &g_lock, wait_ms);
        ht_wait_end();
    }
}

static int64_t t_create_ef(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t out_addr = ht_ptr(c, 0);
    /* arg1 = name, arg2 = attr, arg3 = initial pattern, arg4 = opt */
    uint64_t init_bits = ht_u64(c, 3);
    if (!out_addr) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    int id = -1;
    for (int i = 0; i < HT_MAX_EF; i++) {
        if (!g_efs[i].used) {
            g_efs[i].used = 1;
            g_efs[i].bits = init_bits;
            id = i;
            break;
        }
    }
    if (id >= 0) *(uint64_t*)(uintptr_t)out_addr = (uint64_t)(id + 1);
    LeaveCriticalSection(&g_lock);
    return id >= 0 ? 0 : ht_err(HT_ENOMEM);
}
static int64_t t_delete_ef(Wd2ImportCall* c, void* u) {
    (void)u;
    int id = ht_obj_id(ht_u64(c, 0));
    if (id < 0 || id >= HT_MAX_EF) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    g_efs[id].used = 0;
    WakeAllConditionVariable(&g_cv);
    LeaveCriticalSection(&g_lock);
    return 0;
}
static int64_t t_set_ef(Wd2ImportCall* c, void* u) {
    (void)u;
    int id = ht_obj_id(ht_u64(c, 0));
    uint64_t bits = ht_u64(c, 1);
    if (id < 0 || id >= HT_MAX_EF) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    if (!g_efs[id].used) {
        LeaveCriticalSection(&g_lock);
        return ht_err(HT_ESRCH);
    }
    g_efs[id].bits |= bits;
    WakeAllConditionVariable(&g_cv);
    LeaveCriticalSection(&g_lock);
    return 0;
}
static int64_t t_clear_ef(Wd2ImportCall* c, void* u) {
    (void)u;
    int id = ht_obj_id(ht_u64(c, 0));
    uint64_t bits = ht_u64(c, 1);
    if (id < 0 || id >= HT_MAX_EF) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    if (!g_efs[id].used) {
        LeaveCriticalSection(&g_lock);
        return ht_err(HT_ESRCH);
    }
    g_efs[id].bits &= ~bits;
    WakeAllConditionVariable(&g_cv);
    LeaveCriticalSection(&g_lock);
    return 0;
}
static int ht_ef_match(uint64_t cur, uint64_t bits, int mode) {
    /* Orbis: WAITMODE_AND = 0x01, WAITMODE_OR = 0x02. */
    if (mode & 0x02) return (cur & bits) != 0;
    return (cur & bits) == bits;
}
static void ht_ef_consume(HtEf* ef, uint64_t bits, int mode) {
    /* Orbis: CLEAR_ALL = 0x10, CLEAR_PAT = 0x20. Job workers share one flag and
     * wait for a bit each, so clearing everything would lose other wake-ups. */
    if (mode & 0x10) ef->bits = 0;
    else if (mode & 0x20) ef->bits &= ~bits;
}
static int64_t t_wait_ef(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t handle = ht_u64(c, 0);
    int id = ht_obj_id(handle);
    uint64_t bits = ht_u64(c, 1);
    int mode = ht_i32(c, 2);
    uint64_t* out_bits = (uint64_t*)(uintptr_t)ht_ptr(c, 3);
    const uint32_t* timeout = (const uint32_t*)(uintptr_t)ht_ptr(c, 4);
    if (id < 0 || id >= HT_MAX_EF) return ht_err(HT_EINVAL);
    uint64_t deadline = 0;
    if (timeout) {
        if (*timeout == 0) {
            EnterCriticalSection(&g_lock);
            if (!g_efs[id].used) { LeaveCriticalSection(&g_lock); return ht_err(HT_ESRCH); }
            uint64_t cur = g_efs[id].bits;
            if (!ht_ef_match(cur, bits, mode)) {
                LeaveCriticalSection(&g_lock);
                return ht_err(HT_ETIMEDOUT);
            }
            if (out_bits) *out_bits = cur;
            ht_ef_consume(&g_efs[id], bits, mode);
            LeaveCriticalSection(&g_lock);
            return 0;
        }
        DWORD ms = (*timeout + 999u) / 1000u;
        deadline = GetTickCount64() + ms;
    }
    EnterCriticalSection(&g_lock);
    for (;;) {
        if (!g_efs[id].used) {
            LeaveCriticalSection(&g_lock);
            return ht_err(HT_ESRCH);
        }
        uint64_t cur = g_efs[id].bits;
        if (ht_ef_match(cur, bits, mode)) {
            if (out_bits) *out_bits = cur;
            ht_ef_consume(&g_efs[id], bits, mode);
            LeaveCriticalSection(&g_lock);
            return 0;
        }
        DWORD wait_ms = INFINITE;
        if (timeout) {
            uint64_t now = GetTickCount64();
            if (now >= deadline) {
                LeaveCriticalSection(&g_lock);
                return ht_err(HT_ETIMEDOUT);
            }
            wait_ms = (DWORD)(deadline - now);
        }
        InterlockedIncrement64(&g_cond_waits);
        ht_wait_begin("ef", handle, bits);
        SleepConditionVariableCS(&g_cv, &g_lock, wait_ms);
        ht_wait_end();
    }
}
static int64_t t_poll_ef(Wd2ImportCall* c, void* u) {
    (void)u;
    int id = ht_obj_id(ht_u64(c, 0));
    uint64_t bits = ht_u64(c, 1);
    int mode = ht_i32(c, 2);
    uint64_t* out_bits = (uint64_t*)(uintptr_t)ht_ptr(c, 3);
    if (id < 0 || id >= HT_MAX_EF) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    if (!g_efs[id].used) {
        LeaveCriticalSection(&g_lock);
        return ht_err(HT_ESRCH);
    }
    uint64_t cur = g_efs[id].bits;
    if (!ht_ef_match(cur, bits, mode)) {
        LeaveCriticalSection(&g_lock);
        return ht_err(HT_SEMA_ZERO);
    }
    if (out_bits) *out_bits = cur;
    ht_ef_consume(&g_efs[id], bits, mode);
    LeaveCriticalSection(&g_lock);
    return 0;
}

static int64_t t_sem_init(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    (void)ht_i32(c, 1);
    unsigned value = (unsigned)ht_u64(c, 2);
    if (!addr) return ht_err(HT_EINVAL);
    EnterCriticalSection(&g_lock);
    HtPosSem* s = ht_possem_get_locked(addr);
    if (s) s->count = value;
    LeaveCriticalSection(&g_lock);
    return 0;
}
static int64_t t_sem_destroy(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    EnterCriticalSection(&g_lock);
    HtPosSem* s = ht_possem_lookup_locked(addr);
    if (s) s->count = 0;
    LeaveCriticalSection(&g_lock);
    return 0;
}
static int64_t t_sem_post(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    EnterCriticalSection(&g_lock);
    HtPosSem* s = ht_possem_get_locked(addr);
    if (s) s->count++;
    WakeAllConditionVariable(&g_cv);
    LeaveCriticalSection(&g_lock);
    return 0;
}
static int64_t t_sem_wait(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    EnterCriticalSection(&g_lock);
    HtPosSem* s = ht_possem_get_locked(addr);
    if (!s) { LeaveCriticalSection(&g_lock); return ht_err(HT_EINVAL); }
    if (s->count == 0) ht_wait_begin("sem", addr, 0);
    while (s->count == 0) SleepConditionVariableCS(&g_cv, &g_lock, INFINITE);
    ht_wait_end();
    s->count--;
    LeaveCriticalSection(&g_lock);
    return 0;
}
static int64_t t_sem_timedwait(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    const void* abstime = (const void*)(uintptr_t)ht_ptr(c, 1);
    EnterCriticalSection(&g_lock);
    HtPosSem* s = ht_possem_get_locked(addr);
    if (!s) { LeaveCriticalSection(&g_lock); return ht_err(HT_EINVAL); }
    if (!abstime) {
        while (s->count == 0) SleepConditionVariableCS(&g_cv, &g_lock, INFINITE);
        s->count--;
        LeaveCriticalSection(&g_lock);
        return 0;
    }
    int expired = 0;
    DWORD rel = ht_timespec_wait_ms(abstime, &expired);
    uint64_t deadline = GetTickCount64() + rel;
    while (s->count == 0) {
        if (expired) { LeaveCriticalSection(&g_lock); return -1; }
        uint64_t now = GetTickCount64();
        if (now >= deadline) { LeaveCriticalSection(&g_lock); return -1; }
        ht_wait_begin("sem_timed", addr, rel);
        SleepConditionVariableCS(&g_cv, &g_lock, (DWORD)(deadline - now));
        ht_wait_end();
    }
    s->count--;
    LeaveCriticalSection(&g_lock);
    return 0;
}
static int64_t t_sem_trywait(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    EnterCriticalSection(&g_lock);
    HtPosSem* s = ht_possem_get_locked(addr);
    if (!s) { LeaveCriticalSection(&g_lock); return -1; }
    if (s->count == 0) { LeaveCriticalSection(&g_lock); return -1; }
    s->count--;
    LeaveCriticalSection(&g_lock);
    return 0;
}

/* ------------------------------------------------------------------ */
/* misc host shims (filesystem metadata no-ops, real sleep)            */
/* ------------------------------------------------------------------ */

static int64_t t_nop_ok(Wd2ImportCall* c, void* u) {
    (void)c; (void)u;
    return 0;
}
static int64_t t_usleep(Wd2ImportCall* c, void* u) {
    (void)u;
    uint32_t usec = (uint32_t)ht_u64(c, 0);
    InterlockedIncrement64(&g_usleep_calls);
    InterlockedAdd64(&g_usleep_requested_us, (LONG64)usec);
    if (usec == 0) {
        SwitchToThread();
        return 0;
    }
#ifdef __SWITCH__
    /* The kernel timer is exact, and three cores cannot afford a thread that spins. */
    svcSleepThread((s64)usec * 1000);
    return 0;
#endif
    DWORD ms = (usec + 999u) / 1000u;
    if (ms < 2) SwitchToThread();
    else {
        DWORD actual = ms > 1000u ? 1000u : ms;
        InterlockedAdd64(&g_usleep_actual_ms, (LONG64)actual);
        ht_wait_begin("usleep", usec, actual);
        Sleep(actual);
        ht_wait_end();
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* registration                                                        */
/* ------------------------------------------------------------------ */

typedef struct HtRegName {
    const char* name;
    Wd2ImportHandler handler;
} HtRegName;

/*
 * libSceUlt mutexes. The game only uses the mutex subset (no ulthreads), so an
 * OS-level mutex keyed by the object address is sufficient.
 */
static int64_t t_ult_mutex_create(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t addr = ht_ptr(c, 0);
    if (!addr) return (int64_t)0x80810001; /* SCE_ULT_ERROR_NULL */
    EnterCriticalSection(&g_lock);
    HtMutex* m = ht_mutex_get_locked(addr);
    LeaveCriticalSection(&g_lock);
    return m ? 0 : ht_err(HT_ENOMEM);
}
static int64_t t_ult_pool_size(Wd2ImportCall* c, void* u) {
    (void)u;
    return (int64_t)(256 + 64 * ((ht_u64(c, 0) & 0xffffffffu) + (ht_u64(c, 1) & 0xffffffffu)));
}

static const HtRegName kThreadNames[] = {
    { "sceUltInitialize", t_nop_ok },
    { "sceUltFinalize", t_nop_ok },
    { "sceUltWaitingQueueResourcePoolGetWorkAreaSize", t_ult_pool_size },
    { "_sceUltWaitingQueueResourcePoolCreate", t_nop_ok },
    { "sceUltWaitingQueueResourcePoolDestroy", t_nop_ok },
    { "_sceUltMutexOptParamInitialize", t_nop_ok },
    { "_sceUltMutexCreate", t_ult_mutex_create },
    { "sceUltMutexDestroy", t_nop_ok },
    { "sceUltMutexLock", t_mutex_lock },
    { "sceUltMutexUnlock", t_mutex_unlock },

    /* scePthread thread API */
    { "scePthreadCreate", t_pthread_create },
    { "scePthreadJoin", t_pthread_join },
    { "scePthreadDetach", t_pthread_detach },
    { "scePthreadExit", t_pthread_exit },
    { "scePthreadSelf", t_pthread_self },
    { "scePthreadRename", t_pthread_rename },
    { "scePthreadSetprio", t_pthread_setprio },
    { "scePthreadGetprio", t_pthread_getprio },
    { "scePthreadSetaffinity", t_pthread_setaffinity },
    { "scePthreadGetaffinity", t_pthread_getaffinity },
    { "scePthreadSetschedparam", t_pthread_setschedparam },
    { "scePthreadGetschedparam", t_pthread_getschedparam },
    { "scePthreadYield", t_pthread_yield },
    /* attributes */
    { "scePthreadAttrInit", t_attr_init },
    { "scePthreadAttrDestroy", t_attr_destroy },
    { "scePthreadAttrSetstacksize", t_attr_setstacksize },
    { "scePthreadAttrGetstacksize", t_attr_getstacksize },
    { "scePthreadAttrSetdetachstate", t_attr_setdetachstate },
    { "scePthreadAttrSetinheritsched", t_attr_setinheritsched },
    { "scePthreadAttrSetschedparam", t_attr_setschedparam },
    { "scePthreadAttrGetschedparam", t_attr_getschedparam },
    { "scePthreadAttrSetschedpolicy", t_attr_setschedpolicy },
    { "scePthreadAttrSetaffinity", t_attr_setaffinity },
    { "scePthreadAttrGet", t_attr_get },
    { "scePthreadAttrGetstack", t_attr_getstack },
    /* mutex */
    { "scePthreadMutexInit", t_mutex_init },
    { "scePthreadMutexDestroy", t_mutex_destroy },
    { "scePthreadMutexLock", t_mutex_lock },
    { "scePthreadMutexTrylock", t_mutex_trylock },
    { "scePthreadMutexTimedlock", t_mutex_timedlock },
    { "scePthreadMutexUnlock", t_mutex_unlock },
    { "scePthreadMutexattrInit", t_mutexattr_init },
    { "scePthreadMutexattrDestroy", t_mutexattr_destroy },
    { "scePthreadMutexattrSettype", t_mutexattr_settype },
    { "scePthreadMutexattrSetprotocol", t_mutexattr_setprotocol },
    /* cond */
    { "scePthreadCondInit", t_cond_init },
    { "scePthreadCondDestroy", t_cond_destroy },
    { "scePthreadCondWait", t_cond_wait },
    { "scePthreadCondTimedwait", t_cond_timedwait },
    { "scePthreadCondSignal", t_cond_signal },
    { "scePthreadCondBroadcast", t_cond_broadcast },
    /* rwlock */
    { "scePthreadRwlockInit", t_rwlock_init },
    { "scePthreadRwlockDestroy", t_rwlock_destroy },
    { "scePthreadRwlockRdlock", t_rwlock_rdlock },
    { "scePthreadRwlockWrlock", t_rwlock_wrlock },
    { "scePthreadRwlockTrywrlock", t_rwlock_trywrlock },
    { "scePthreadRwlockUnlock", t_rwlock_unlock },
    /* keys */
    { "scePthreadKeyCreate", t_key_create },
    { "scePthreadKeyDelete", t_key_delete },
    { "scePthreadGetspecific", t_getspecific },
    { "scePthreadSetspecific", t_setspecific },

    /* libScePosix names */
    { "pthread_create", t_pthread_create },
    { "pthread_join", t_pthread_join },
    { "pthread_detach", t_pthread_detach },
    { "pthread_exit", t_pthread_exit },
    { "pthread_self", t_pthread_self },
    { "pthread_attr_init", t_attr_init },
    { "pthread_attr_destroy", t_attr_destroy },
    { "pthread_attr_setstacksize", t_attr_setstacksize },
    { "pthread_attr_getstacksize", t_attr_getstacksize },
    { "pthread_attr_setdetachstate", t_attr_setdetachstate },
    { "pthread_mutexattr_init", t_mutexattr_init },
    { "pthread_mutexattr_destroy", t_mutexattr_destroy },
    { "pthread_mutexattr_settype", t_mutexattr_settype },
    { "pthread_mutex_init", t_mutex_init },
    { "pthread_mutex_destroy", t_mutex_destroy },
    { "pthread_mutex_lock", t_mutex_lock },
    { "pthread_mutex_trylock", t_mutex_trylock },
    { "pthread_mutex_timedlock", t_mutex_timedlock },
    { "pthread_mutex_unlock", t_mutex_unlock },
    { "pthread_cond_init", t_cond_init },
    { "pthread_cond_destroy", t_cond_destroy },
    { "pthread_cond_wait", t_cond_wait },
    { "pthread_cond_timedwait", t_cond_timedwait },
    { "pthread_cond_signal", t_cond_signal },
    { "pthread_cond_broadcast", t_cond_broadcast },
    { "pthread_rwlock_init", t_rwlock_init },
    { "pthread_rwlock_destroy", t_rwlock_destroy },
    { "pthread_rwlock_rdlock", t_rwlock_rdlock },
    { "pthread_rwlock_wrlock", t_rwlock_wrlock },
    { "pthread_rwlock_trywrlock", t_rwlock_trywrlock },
    { "pthread_rwlock_unlock", t_rwlock_unlock },
    { "pthread_key_create", t_key_create },
    { "pthread_key_delete", t_key_delete },
    { "pthread_getspecific", t_getspecific },
    { "pthread_setspecific", t_setspecific },
    { "pthread_setschedparam", t_pthread_setschedparam },
    { "pthread_getschedparam", t_pthread_getschedparam },
    { "sem_init", t_sem_init },
    { "sem_destroy", t_sem_destroy },
    { "sem_post", t_sem_post },
    { "sem_wait", t_sem_wait },
    { "sem_timedwait", t_sem_timedwait },
    { "sem_trywait", t_sem_trywait },

    /* libkernel sync */
    { "sceKernelCreateSema", t_create_sema },
    { "sceKernelDeleteSema", t_delete_sema },
    { "sceKernelSignalSema", t_signal_sema },
    { "sceKernelWaitSema", t_wait_sema },
    { "sceKernelPollSema", t_poll_sema },
    { "sceKernelCreateEventFlag", t_create_ef },
    { "sceKernelDeleteEventFlag", t_delete_ef },
    { "sceKernelSetEventFlag", t_set_ef },
    { "sceKernelClearEventFlag", t_clear_ef },
    { "sceKernelWaitEventFlag", t_wait_ef },
    { "sceKernelPollEventFlag", t_poll_ef },
    { "sceKernelChmod", t_nop_ok },
    { "sceKernelUtimes", t_nop_ok },
    { "sceKernelUsleep", t_usleep },
    { "usleep", t_usleep },
};

static const HtRegName kThreadNids[] = {
    { "6UgtwV+0zb4", t_pthread_create },
    { "onNY9Byn-W8", t_pthread_join },
    { "4qGrR6eoP9Y", t_pthread_detach },
    { "3kg7rT0NQIs", t_pthread_exit },
    { "aI+OeCz8xrQ", t_pthread_self },
    { "GBUY7ywdULE", t_pthread_rename },
    { "W0Hpm2X0uPE", t_pthread_setprio },
    { "1tKyG7RlMJo", t_pthread_getprio },
    { "bt3CTBKmGyI", t_pthread_setaffinity },
    { "rcrVFJsQWRY", t_pthread_getaffinity },
    { "oIRFTjoILbg", t_pthread_setschedparam },
    { "P41kTWUS3EI", t_pthread_getschedparam },
    { "T72hz6ffq08", t_pthread_yield },
    { "nsYoNRywwNg", t_attr_init },
    { "62KCwEMmzcM", t_attr_destroy },
    { "UTXzJbWhhTE", t_attr_setstacksize },
    { "-Wreprtu0Qs", t_attr_setdetachstate },
    { "eXbUSpEaTsA", t_attr_setinheritsched },
    { "DzES9hQF4f4", t_attr_setschedparam },
    { "4+h9EzwKF4I", t_attr_setschedpolicy },
    { "3qxgM4ezETA", t_attr_setaffinity },
    { "x1X76arYMxU", t_attr_get },
    { "FXPWHNk8Of0", t_attr_getschedparam },
    { "-quPa4SEJUw", t_attr_getstack },
    { "-fA+7ZlGDQs", t_attr_getstacksize },
    { "cmo1RIYva9o", t_mutex_init },
    { "2Of0f+3mhhE", t_mutex_destroy },
    { "9UK1vLZQft4", t_mutex_lock },
    { "upoVrzMHFeE", t_mutex_trylock },
    { "IafI2PxcPnQ", t_mutex_timedlock },
    { "tn3VlD0hG60", t_mutex_unlock },
    { "F8bUHwAG284", t_mutexattr_init },
    { "iMp8QpE+XO4", t_mutexattr_settype },
    { "smWEktiyyG0", t_mutexattr_destroy },
    { "1FGvU0i9saQ", t_mutexattr_setprotocol },
    { "2Tb92quprl0", t_cond_init },
    { "g+PZd2hiacg", t_cond_destroy },
    { "WKAXJ4XBPQ4", t_cond_wait },
    { "BmMjYxmew1w", t_cond_timedwait },
    { "kDh-NfxgMtE", t_cond_signal },
    { "JGgj7Uvrl+A", t_cond_broadcast },
    { "6ULAa0fq4jA", t_rwlock_init },
    { "BB+kb08Tl9A", t_rwlock_destroy },
    { "Ox9i0c7L5w0", t_rwlock_rdlock },
    { "bIHoZCTomsI", t_rwlock_trywrlock },
    { "+L98PIbGttk", t_rwlock_unlock },
    { "mqdNorrB+gI", t_rwlock_wrlock },
    { "geDaqgH9lTg", t_key_create },
    { "eoht7mQOCmo", t_getspecific },
    { "PrdHuuDekhY", t_key_delete },
    { "+BzXYkqYeLE", t_setspecific },
    { "fgIsQ10xYVA", t_nop_ok }, /* sceKernelChmod */
    { "0Cq8ipKr9n0", t_nop_ok }, /* sceKernelUtimes */
};

unsigned wd2_host_register_thread_shims(Wd2ImportDispatcher* dispatcher) {
    if (!dispatcher) return 0;
    if (!g_inited) wd2_host_threads_init();
    unsigned bound = 0;
    size_t n = sizeof(kThreadNames) / sizeof(kThreadNames[0]);
    for (size_t i = 0; i < n; i++) {
        bound += wd2_dispatcher_register_name(dispatcher, kThreadNames[i].name,
                                              kThreadNames[i].handler, NULL);
    }
    size_t m = sizeof(kThreadNids) / sizeof(kThreadNids[0]);
    for (size_t i = 0; i < m; i++) {
        bound += wd2_dispatcher_register_nid(dispatcher, kThreadNids[i].name,
                                             kThreadNids[i].handler, NULL);
    }
    return bound;
}

#else /* !WD2_OS */

void wd2_host_threads_set_tls_template(const void* data, uint64_t filesz,
                                       uint64_t memsz, uint64_t align) {
    (void)data; (void)filesz; (void)memsz; (void)align;
}
void wd2_host_threads_init(void) {}
void wd2_host_threads_set_main(uint64_t stack_base, uint64_t stack_size,
                               uint64_t tls_base) {
    (void)stack_base; (void)stack_size; (void)tls_base;
}
void wd2_host_threads_dump(void) {}
uint64_t wd2_host_threads_alloc_tls(void) { return 0; }
void wd2_host_threads_set_code_range(uint64_t lo, uint64_t hi) { (void)lo; (void)hi; }
unsigned wd2_host_register_thread_shims(Wd2ImportDispatcher* dispatcher) {
    (void)dispatcher;
    return 0;
}

#endif
