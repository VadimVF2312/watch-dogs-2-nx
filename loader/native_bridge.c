#include "native_bridge.h"
#include "host_threads.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "wd2_os.h" /* WD2_OS: threads, thread-local slots, atomics */

/* Implemented in native_trampoline.S. */
extern const uint8_t wd2_native_stub_common[];
extern const uint8_t wd2_native_stub_common_end[];
extern const uint8_t wd2_native_guest_setjmp[];
extern const uint8_t wd2_native_guest_longjmp[];

static Wd2ImportDispatcher* g_native_dispatcher;
static int g_native_trace = 0;
static uint64_t g_native_trace_max = 0;
static uint64_t g_native_trace_lines = 0;
static uint64_t g_native_host_fs_base = 0;
static uint64_t g_native_expected_guest_fs = 0;
static uint64_t g_native_dispatch_count = 0;
static uint64_t g_native_dispatch_limit = 0;
static void (*g_native_on_limit)(void) = NULL;
static Wd2NativeCallHook g_native_call_hook = NULL;
static Wd2GuestEnterHook g_guest_enter_hook = NULL;
#ifdef WD2_OS
/* Per-thread expected guest FS base, stored as (base | 1) so 0 = unset. */
static DWORD g_native_fs_slot = TLS_OUT_OF_INDEXES;
/* Lifted code only: guest rsp of the import call this thread is in. */
static DWORD g_guest_rsp_slot = TLS_OUT_OF_INDEXES;
static volatile LONG g_native_fs_mismatch_logs = 0;
static volatile LONG64 g_native_trace_lines_atomic = 0;
#endif

Wd2RecentDispatch wd2_recent_dispatches[WD2_RECENT_DISPATCH_MAX];
volatile uint64_t wd2_recent_dispatch_seq = 0;

#define WD2_STUB_REGION_SIZE 0x200000u
#define WD2_STUB_COMMON_OFF  0x100000u

#if defined(__x86_64__) && !defined(__SWITCH__)
static inline uint64_t native_read_fs_base(void) {
    uint64_t value = 0;
    __asm__ __volatile__("rdfsbase %0" : "=r"(value));
    return value;
}

static inline void native_write_fs_base(uint64_t value) {
    __asm__ __volatile__("wrfsbase %0" :: "r"(value));
}
#else /* lifted code: the base is not a register */
static inline uint64_t native_read_fs_base(void) { return wd2_native_bridge_current_guest_fs(); }
static inline void native_write_fs_base(uint64_t value) { (void)value; }
#endif

void wd2_guest_set_enter_hook(Wd2GuestEnterHook hook) {
    g_guest_enter_hook = hook;
#ifdef WD2_OS
    if (g_guest_rsp_slot == TLS_OUT_OF_INDEXES) g_guest_rsp_slot = TlsAlloc();
#endif
}
bool wd2_guest_is_lifted(void) { return g_guest_enter_hook != NULL; }

int64_t wd2_guest_enter(uint64_t entry, uint64_t arg0, uint64_t arg1, uint64_t guest_stack_top) {
    if (g_guest_enter_hook) return g_guest_enter_hook(entry, arg0, arg1, guest_stack_top);
#if defined(__x86_64__) && !defined(__SWITCH__)
    return wd2_native_call_entry(entry, arg0, arg1, guest_stack_top);
#else
    return 0;
#endif
}

void wd2_native_bridge_init(Wd2ImportDispatcher* dispatcher) {
    g_native_dispatcher = dispatcher;
#ifdef WD2_OS
    if (g_native_fs_slot == TLS_OUT_OF_INDEXES) g_native_fs_slot = TlsAlloc();
#endif
}

void wd2_native_bridge_set_host_fs_base(uint64_t host_fs_base) {
    g_native_host_fs_base = host_fs_base;
}

void wd2_native_bridge_set_guest_fs_base(uint64_t guest_fs_base) {
    g_native_expected_guest_fs = guest_fs_base;
#ifdef WD2_OS
    if (g_native_fs_slot != TLS_OUT_OF_INDEXES) {
        TlsSetValue(g_native_fs_slot, (void*)(uintptr_t)(guest_fs_base | 1ULL));
    }
#endif
}

uint64_t wd2_native_bridge_current_guest_fs(void) {
#ifdef WD2_OS
    if (g_native_fs_slot != TLS_OUT_OF_INDEXES) {
        void* v = TlsGetValue(g_native_fs_slot);
        if (v) return ((uint64_t)(uintptr_t)v) & ~1ULL;
    }
#endif
    return g_native_expected_guest_fs;
}

void wd2_native_bridge_set_trace(int enabled, uint64_t max_calls) {
    g_native_trace = enabled;
    g_native_trace_max = max_calls;
    g_native_trace_lines = 0;
}

void wd2_native_bridge_set_call_hook(Wd2NativeCallHook hook) {
    g_native_call_hook = hook;
}

void wd2_native_bridge_set_dispatch_limit(uint64_t limit, void (*on_limit)(void)) {
    g_native_dispatch_limit = limit;
    g_native_on_limit = on_limit;
#ifdef WD2_OS
    InterlockedExchange64((volatile LONG64*)&g_native_dispatch_count, 0);
#else
    g_native_dispatch_count = 0;
#endif
}

uint64_t wd2_native_bridge_dispatch_count(void) {
#ifdef WD2_OS
    return (uint64_t)InterlockedCompareExchange64((volatile LONG64*)&g_native_dispatch_count, 0, 0);
#else
    return g_native_dispatch_count;
#endif
}

int64_t wd2_native_dispatch(uint32_t sym_index, Wd2NativeRegs* regs) {
    if (!g_native_dispatcher || !regs) return 0;

    /*
     * This function is entered with the guest's FS base (guest TLS/canary).
     * Any host C runtime call below (stdio, malloc, stack protector, TLS)
     * must run with the host FS base. Restore the guest FS base before
     * returning to the trampoline. Note that this function's own stack
     * protector, if any, was read from the guest FS at entry and is checked
     * again after we restore the same guest FS base, so it remains valid.
     */
    const uint64_t guest_fs_base = native_read_fs_base();
#ifdef WD2_OS
    /*
     * Always switch to the host FS base, even when it is 0 (native x64
     * Windows/Cygwin keeps the TEB in GS and leaves FS at 0). Some host APIs
     * (e.g. Sleep) reset a user-set FS base, so host calls must never run
     * with the guest TLS base active.
     */
    native_write_fs_base(g_native_host_fs_base);
#else
    if (g_native_host_fs_base) native_write_fs_base(g_native_host_fs_base);
#endif

#ifdef WD2_OS
    const uint64_t dispatch_no =
        (uint64_t)InterlockedIncrement64((volatile LONG64*)&g_native_dispatch_count);
#else
    const uint64_t dispatch_no = ++g_native_dispatch_count;
#endif
    const uint64_t expected_guest_fs = wd2_native_bridge_current_guest_fs();
    const uint64_t restore_fs_base =
        expected_guest_fs ? expected_guest_fs : guest_fs_base;
    if (expected_guest_fs && guest_fs_base != expected_guest_fs) {
#ifdef WD2_OS
        LONG log_no = InterlockedIncrement(&g_native_fs_mismatch_logs);
#else
        static unsigned fs_log_no = 0;
        unsigned log_no = ++fs_log_no;
#endif
        if (log_no <= 20) {
            fprintf(stderr,
                    "[fs-audit] dispatch=%" PRIu64 " guest_fs=0x%" PRIx64
                    " expected=0x%" PRIx64 " ret=0x%" PRIx64 " sym=%u\n",
                    dispatch_no, guest_fs_base, expected_guest_fs,
                    regs->retaddr, sym_index);
            if (log_no == 1) {
                uint64_t seq = wd2_recent_dispatch_seq;
                for (int back = 16; back >= 1; back--) {
                    if (seq < (uint64_t)back) break;
                    const Wd2RecentDispatch* r =
                        &wd2_recent_dispatches[(seq - back) % WD2_RECENT_DISPATCH_MAX];
                    if (r->seq != seq - (uint64_t)back || r->sym_index >= g_native_dispatcher->binding_count)
                        continue;
                    const Wd2ImportSymbol* s = &g_native_dispatcher->image->symbols[r->sym_index];
                    fprintf(stderr,
                            "  [pre-fs-loss] #%" PRIu64 " %s::%s ret=0x%" PRIx64
                            " a0=0x%" PRIx64 " a1=0x%" PRIx64 "\n",
                            r->seq, s->import_lib_name,
                            s->resolved_name ? s->resolved_name : s->full_name,
                            r->retaddr, r->args[0], r->args[1]);
                }
            }
        }
    }
    if (g_native_dispatch_limit && dispatch_no >= g_native_dispatch_limit &&
        g_native_on_limit) {
        g_native_on_limit(); /* expected not to return */
    }

    const uint64_t stub_addr =
        WD2_IMPORT_STUB_BASE + (uint64_t)sym_index * WD2_IMPORT_STUB_STRIDE;
    uint64_t args[8];
    args[0] = regs->rdi;
    args[1] = regs->rsi;
    args[2] = regs->rdx;
    args[3] = regs->rcx;
    args[4] = regs->r8;
    args[5] = regs->r9;
    args[6] = regs->stack_args[0];
    args[7] = regs->stack_args[1];

    if (g_native_call_hook) {
        const Wd2ImportSymbol* hs = &g_native_dispatcher->image->symbols[sym_index];
        const char* hname = hs->resolved_name ? hs->resolved_name
                            : (hs->nid[0] ? hs->nid : hs->full_name);
        g_native_call_hook(sym_index, hname, regs->retaddr, args,
                           regs->rbp, regs->rsp);
    }

    {
#ifdef WD2_OS
        uint64_t seq = (uint64_t)InterlockedIncrement64(
            (volatile LONG64*)&wd2_recent_dispatch_seq);
#else
        uint64_t seq = ++wd2_recent_dispatch_seq;
#endif
        Wd2RecentDispatch* r =
            &wd2_recent_dispatches[(seq - 1) % WD2_RECENT_DISPATCH_MAX];
        r->sym_index = sym_index;
        r->pad = 0;
        r->retaddr = regs->retaddr;
        r->rax = regs->rax;
        r->args[0] = args[0];
        r->args[1] = args[1];
        r->args[2] = args[2];
        r->args[3] = args[3];
        memcpy(&r->xmm0_lo, regs->xmm[0], sizeof(uint64_t));
        /* Publish the slot stamp last so crash reports skip torn entries. */
#ifdef WD2_OS
        MemoryBarrier();
        InterlockedExchange64((volatile LONG64*)&r->seq, (LONG64)seq);
#else
        r->seq = seq;
#endif
    }

    uint64_t xmm[16];
    memcpy(xmm, regs->xmm, sizeof(xmm));
    uint64_t xmm0_out[2];
    memcpy(xmm0_out, regs->xmm[0], sizeof(xmm0_out));

    if (g_native_trace && (g_native_trace_max == 0 || g_native_trace_lines < g_native_trace_max)) {
        uint64_t line;
#ifdef WD2_OS
        line = (uint64_t)InterlockedIncrement64((volatile LONG64*)&g_native_trace_lines_atomic) - 1;
#else
        line = g_native_trace_lines++;
#endif
        if (g_native_trace_max == 0 || line < g_native_trace_max) {
            const Wd2ImportSymbol* s = &g_native_dispatcher->image->symbols[sym_index];
            fprintf(stderr, "[call %" PRIu64 "] ret=0x%" PRIx64 " %s::%s (0x%" PRIx64
                            ", 0x%" PRIx64 ", 0x%" PRIx64 ", 0x%" PRIx64 ")\n",
                    line, regs->retaddr, s->import_lib_name,
                    s->resolved_name ? s->resolved_name : s->full_name,
                    args[0], args[1], args[2], args[3]);
        }
    }
#ifdef WD2_OS
    if (g_guest_enter_hook) TlsSetValue(g_guest_rsp_slot, (void*)(uintptr_t)regs->rsp);
#endif
    bool handled = false;
    int64_t result = wd2_dispatcher_invoke_vec(g_native_dispatcher, stub_addr, args, 8,
                                               xmm, xmm0_out,
                                               (const uint64_t*)(uintptr_t)(regs->rsp + 8),
                                               &handled);
    memcpy(regs->xmm[0], xmm0_out, sizeof(xmm0_out));

#ifdef WD2_OS
    /* A fiber shim may return on another thread: use that thread's TLS. */
    const uint64_t resumed_fs = wd2_native_bridge_current_guest_fs();
    native_write_fs_base(resumed_fs ? resumed_fs : restore_fs_base);
#else
    if (g_native_host_fs_base) native_write_fs_base(restore_fs_base);
#endif
    return result;
}

/* Runs guest fn(a, b) on the current (guest) stack from inside an import shim. */
__attribute__((noinline)) uint64_t wd2_native_guest_call2(uint64_t fn, uint64_t a, uint64_t b) {
#ifdef WD2_OS
    if (g_guest_enter_hook) {
        void* guest_rsp = TlsGetValue(g_guest_rsp_slot);
        native_write_fs_base(wd2_native_bridge_current_guest_fs());
        uint64_t v = (uint64_t)g_guest_enter_hook(fn, a, b, ((uint64_t)(uintptr_t)guest_rsp - 0x400) & ~0xFULL);
        native_write_fs_base(g_native_host_fs_base);
        TlsSetValue(g_guest_rsp_slot, guest_rsp);
        return v;
    }
#endif
#if defined(__x86_64__) && !defined(__SWITCH__)
    uint64_t rsp;
    __asm__ __volatile__("mov %%rsp, %0" : "=r"(rsp));
    native_write_fs_base(wd2_native_bridge_current_guest_fs());
    /* 1 KiB clears the save area wd2_native_call_entry pushes below rsp. */
    uint64_t r = (uint64_t)wd2_native_call_entry(fn, a, b, (rsp - 0x400) & ~0xFULL);
    native_write_fs_base(g_native_host_fs_base);
    return r;
#else
    (void)fn; (void)a; (void)b;
    return 0;
#endif
}

#ifdef WD2_OS_WINDOWS
/* Replaces the dispatcher stub of a symbol with a direct jump to native code. */
static void native_patch_stub(uint8_t* base, const char* name, const void* target) {
    for (uint32_t i = 0; i < g_native_dispatcher->binding_count; i++) {
        const char* n = g_native_dispatcher->image->symbols[i].resolved_name;
        if (!n || strcmp(n, name) != 0) continue;
        uint8_t* stub = base + (size_t)i * WD2_IMPORT_STUB_STRIDE;
        uint64_t addr = (uint64_t)(uintptr_t)target;
        stub[0] = 0x49; stub[1] = 0xBB; /* mov r11, imm64 */
        memcpy(stub + 2, &addr, 8);
        stub[10] = 0x41; stub[11] = 0xFF; stub[12] = 0xE3; /* jmp r11 */
    }
}
#endif

bool wd2_native_install_stubs(uint32_t symbol_count) {
#ifdef WD2_OS_WINDOWS
    const size_t common_size =
        (size_t)(wd2_native_stub_common_end - wd2_native_stub_common);
    if (common_size == 0 || common_size > WD2_STUB_COMMON_OFF) {
        fprintf(stderr, "native_bridge: invalid trampoline size %zu\n", common_size);
        return false;
    }
    if ((uint64_t)symbol_count * WD2_IMPORT_STUB_STRIDE > WD2_STUB_COMMON_OFF) {
        fprintf(stderr, "native_bridge: too many symbols (%u)\n", symbol_count);
        return false;
    }
    void* region = NULL;
    DWORD old;
    if (WD2_IMPORT_STUB_BASE == WD2_IMPORT_STUB_DEFAULT)
        region = VirtualAlloc((void*)(uintptr_t)WD2_IMPORT_STUB_BASE,
                              WD2_STUB_REGION_SIZE, MEM_RESERVE | MEM_COMMIT,
                              PAGE_EXECUTE_READWRITE);
    else if (VirtualProtect((void*)(uintptr_t)WD2_IMPORT_STUB_BASE, WD2_STUB_REGION_SIZE,
                            PAGE_EXECUTE_READWRITE, &old)) /* memory of the caller */
        region = (void*)(uintptr_t)WD2_IMPORT_STUB_BASE;
    if (region != (void*)(uintptr_t)WD2_IMPORT_STUB_BASE) {
        if (region) VirtualFree(region, 0, MEM_RELEASE);
        fprintf(stderr, "native_bridge: cannot reserve stub region at 0x%llx\n",
                (unsigned long long)WD2_IMPORT_STUB_BASE);
        return false;
    }
    uint8_t* base = (uint8_t*)region;
    memcpy(base + WD2_STUB_COMMON_OFF, wd2_native_stub_common, common_size);

    for (uint32_t i = 0; i < symbol_count; i++) {
        uint8_t* stub = base + (size_t)i * WD2_IMPORT_STUB_STRIDE;
        /* 41 BA <imm32>        mov r10d, i
         * E9 <rel32>           jmp common
         * 90 * 5               nop padding to 16 bytes */
        stub[0] = 0x41;
        stub[1] = 0xBA;
        uint32_t idx = i;
        memcpy(stub + 2, &idx, 4);
        stub[6] = 0xE9;
        uint64_t next = WD2_IMPORT_STUB_BASE + (uint64_t)i * WD2_IMPORT_STUB_STRIDE + 11;
        uint64_t common = WD2_IMPORT_STUB_BASE + WD2_STUB_COMMON_OFF;
        int64_t rel = (int64_t)(common - next);
        if (rel < INT32_MIN || rel > INT32_MAX) {
            fprintf(stderr, "native_bridge: stub jump out of range\n");
            return false;
        }
        int32_t rel32 = (int32_t)rel;
        memcpy(stub + 7, &rel32, 4);
        memset(stub + 11, 0x90, 5);
    }
    /* setjmp returns twice and longjmp unwinds the guest stack, so neither can
     * go through the C dispatcher. */
    native_patch_stub(base, "setjmp", wd2_native_guest_setjmp);
    native_patch_stub(base, "longjmp", wd2_native_guest_longjmp);
    return true;
#elif defined(__SWITCH__)
    (void)symbol_count; /* lifted code calls the dispatcher itself; stub addresses are only names */
    return true;
#else
    (void)symbol_count;
    fprintf(stderr, "native_bridge: only supported on Windows/Cygwin hosts\n");
    return false;
#endif
}

uint64_t wd2_host_build_args(uint64_t stack_top, const char* program, const char* args) {
    const uint64_t block = (stack_top - 0x800) & ~0xFull;
    char* text = (char*)(uintptr_t)(block + 0x200);
    const size_t room = 0x400, n = strlen(program) + 1;
    uint64_t* argv = (uint64_t*)(uintptr_t)(block + 8);
    memset((void*)(uintptr_t)block, 0, 0x800);
    memcpy(text, program, n);
    strncpy(text + n, args, room - n - 1);
    uint32_t argc = 0;
    argv[argc++] = (uint64_t)(uintptr_t)text;
    for (char* p = strtok(text + n, " "); p && argc < 32; p = strtok(NULL, " ")) argv[argc++] = (uint64_t)(uintptr_t)p;
    *(uint64_t*)(uintptr_t)block = argc;
    return block;
}
