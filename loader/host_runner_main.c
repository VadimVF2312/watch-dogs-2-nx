#include "loader.h"
#include "import_dispatch.h"
#include "native_bridge.h"
#include "host_fibers.h"
#include "host_threads.h"
#include "wd2_pad.h"
#include "wd2_libc_data.h"
#include "wd2_gpu.h"
#include "wd2_vmem.h"
#include "gnm_shims.h"
#ifdef WD2_HAVE_VK
#include "gpu_vk.h"
#include "wd2_gpu.h"
#endif
#include "shim_registry.h"
#include "orbis_libc.h"
#include "wd2_runtime.h"

#include <inttypes.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__CYGWIN__) || (defined(_WIN32) && !defined(__SWITCH__))
#include <windows.h>
#define WD2_HOST_WINDOWS 1
#else
#include <sys/mman.h>
#endif

/*
 * Host x86-64 execution harness.
 *
 * Loads the PS4 eboot with a non-zero load bias, applies all relocations,
 * maps the synthetic import stubs, registers the host runtime shims, and
 * calls the real entry point on the host CPU. Guest code runs natively (same
 * x86-64 ISA) with syscalls/library calls routed through the dispatcher.
 *
 * This is a development/tracing backend only; the Switch build needs static
 * recompilation instead.
 *
 *   wd2_host_runner <eboot.elf> [data_orbis_dir] [--trace] [--base 0x...]
 *                   [--max-calls N]
 */

static jmp_buf g_exit_jmp;
static int g_exit_code = 0;
static int g_exit_aborted = 0;
static int g_exit_hit = 0;

static uint64_t g_guest_base = 0;
static uint64_t g_guest_span = 0;
static int g_trace_enabled = 0;
static const Wd2ImportDispatcher* g_veh_dispatcher = NULL;

/* Multi-threaded guest execution state (host-only). */
static int g_threads_enabled = 0;
static int g_mt_runtime = 0;
static Wd2ImportDispatcher* g_dispatcher = NULL;
static Wd2Image* g_image = NULL;
static volatile LONG g_stats_lock = 0;
static volatile LONG g_terminate_lock = 0;
static void host_dump_stats(const char* reason);
#ifdef WD2_LIFTED_BOOT
void* wd2_lifted_memory(size_t* size);
bool wd2_lifted_init(uint64_t base, const Wd2Image* img);
void wd2_lifted_report(void);
#endif
#ifdef WD2_HOST_WINDOWS
static void host_mt_finish_process(const char* reason, DWORD rc) {
    if (InterlockedExchange(&g_terminate_lock, 1) == 0) {
        host_dump_stats(reason);
        wd2_host_threads_dump();
        wd2_gpu_dump(stdout);
        wd2_vmem_dump(stdout);
        fflush(stdout);
        fflush(stderr);
        TerminateProcess(GetCurrentProcess(), rc);
        ExitProcess(rc);
    }
    /* Another thread is already printing the summary and terminating the
     * process; wait quietly without touching guest state or stdio. */
    for (;;) Sleep(25);
}
#endif

/* PT_TLS template copied into every guest variant-II TLS block. */
static uint8_t g_tls_template[4096];
static uint64_t g_tls_filesz = 0;
static uint64_t g_tls_memsz = 0;
static uint64_t g_tls_align = 8;

#ifdef WD2_HOST_WINDOWS
static DWORD g_main_thread_id = 0;
#endif

/* Host FS base (Windows TEB/TLS). Shared with native_trampoline.S. */
uint64_t wd2_host_fs_base = 0;

/*
 * Guest TLS base (FS base used by guest code). Windows does not track
 * user-mode wrfsbase updates in the thread's kernel context: a preemption
 * can reload FS=0 behind our back, so the VEH restores this base lazily when
 * a guest fs-relative access faults at a small address.
 */
uint64_t wd2_guest_tls_base = 0;
extern uint64_t wd2_host_veh_saved_rsp; /* defined in native_trampoline.S */
extern uint64_t wd2_host_veh_fault_fs;  /* defined in native_trampoline.S */

static void host_set_fs_base(uint64_t value);
static uint64_t host_get_fs_base(void);

/* Optional hardware execution breakpoints on guest virtual addresses. */
#define WD2_MAX_WATCH 4
static uint64_t g_watch_guest_va[WD2_MAX_WATCH];
static uint64_t g_watch_addr[WD2_MAX_WATCH];
static uint64_t g_watch_hits[WD2_MAX_WATCH];
static int g_watch_count = 0;
#define WD2_MAX_VEH_DUMP 12
#define WD2_MAX_DUMP_STEPS 12
typedef struct {
    char label[96];
    uint64_t start;
    int raw;                  /* start is a raw host pointer */
    int nsteps;
    int kind[WD2_MAX_DUMP_STEPS]; /* 0 = add offset, 1 = deref qword */
    uint64_t off[WD2_MAX_DUMP_STEPS];
    uint64_t len;
} Wd2VehDump;
static Wd2VehDump g_veh_dumps[WD2_MAX_VEH_DUMP];
static int g_veh_dump_count = 0;
static int g_watch_dump = 0;
static int tun_readable(const void* p, size_t n);
static int g_watch_shadow_hits = 0;

static void host_exit_hook(int code, int aborted) {
    g_exit_code = code;
    g_exit_aborted = aborted;
    g_exit_hit = 1;
    /* Called from a shim with host FS active, but make sure the longjmp and
     * the subsequent host printf() in main() run with the host FS base. */
    host_set_fs_base(wd2_host_fs_base);
#ifdef WD2_HOST_WINDOWS
    if (g_mt_runtime && GetCurrentThreadId() != g_main_thread_id) {
        /* A worker called exit()/abort(): longjmp would only unwind its own
         * host stack. Print the summary and terminate the process. */
        host_mt_finish_process(aborted ? "worker aborted" : "worker exited",
                               (DWORD)(aborted ? 1 : (code & 0xff)));
    }
#endif
    longjmp(g_exit_jmp, 1);
}

static void host_dispatch_log(void* user, const char* message) {
    (void)user;
    fprintf(stderr, "[import] %s\n", message);
    fflush(stderr);
}

/* Invoked by the native bridge with host FS active when --max-dispatch is hit. */
static void host_dispatch_limit_hit(void) {
    fprintf(stderr, "[host_runner] dispatch call limit reached, stopping trace\n");
    fflush(stderr);
#ifdef WD2_HOST_WINDOWS
    if (g_mt_runtime && GetCurrentThreadId() != g_main_thread_id) {
        host_mt_finish_process("dispatch limit", 0);
    }
#endif
    wd2_runtime_request_exit(0, 0);
}

#ifdef WD2_HOST_WINDOWS
/*
 * Exception reporting must not use the guest stack or guest FS base. The
 * assembly entry wd2_host_veh_entry switches to a dedicated host stack and
 * restores the host FS base before calling this function. We also avoid
 * stdio here (a guest may have crashed inside a host libc call) and write a
 * fixed static report directly with WriteFile before terminating the process.
 */
static char g_veh_report[16384];
static size_t g_veh_len = 0;

static void veh_ch(char c) {
    if (g_veh_len < sizeof(g_veh_report)) g_veh_report[g_veh_len++] = c;
}
static void veh_str(const char* s) {
    while (s && *s) veh_ch(*s++);
}
static void veh_hex_width(uint64_t v, int digits) {
    static const char hex[] = "0123456789abcdef";
    veh_str("0x");
    for (int i = digits - 1; i >= 0; i--) veh_ch(hex[(v >> (i * 4)) & 15]);
}
static void veh_hex(uint64_t v) {
    static const char hex[] = "0123456789abcdef";
    char tmp[16];
    int n = 0;
    veh_str("0x");
    if (v == 0) {
        veh_ch('0');
        return;
    }
    while (v && n < (int)sizeof(tmp)) {
        tmp[n++] = hex[v & 15];
        v >>= 4;
    }
    while (n > 0) veh_ch(tmp[--n]);
}
static void veh_dec(uint64_t v) {
    char tmp[24];
    int n = 0;
    if (v == 0) { veh_ch('0'); return; }
    while (v && n < (int)sizeof(tmp)) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0) veh_ch(tmp[--n]);
}

/*
 * --func-trace FILE: record every guest function that runs. Each function start
 * (from .eh_frame_hdr) gets an int3, removed the first time it is hit.
 */
static const char* g_trace_path;
static uint32_t* g_trace_va;
static uint8_t *g_trace_orig, *g_trace_hit;
static uint32_t g_trace_count;

static bool func_trace_start(const Wd2Image* img, uint64_t base) {
    const Wd2MappedSegment* eh = NULL;
    for (size_t i = 0; i < img->segment_count; i++)
        if (img->segments[i].type == 0x6474E550u) eh = &img->segments[i];
    if (!eh) return false;
    const uint8_t* h = img->mapped + eh->va;
    memcpy(&g_trace_count, h + 8, 4);
    g_trace_va = malloc(g_trace_count * sizeof(*g_trace_va));
    g_trace_orig = malloc(g_trace_count);
    g_trace_hit = calloc(1, g_trace_count);
    if (!g_trace_va || !g_trace_orig || !g_trace_hit) return false;
    for (uint32_t i = 0; i < g_trace_count; i++) {
        int32_t rel;
        memcpy(&rel, h + 12 + 8 * (size_t)i, 4); /* sorted by address */
        g_trace_va[i] = (uint32_t)(eh->va + (int64_t)rel);
        g_trace_orig[i] = img->mapped[g_trace_va[i]];
    }
    for (uint32_t i = 0; i < g_trace_count; i++) img->mapped[g_trace_va[i]] = 0xCC;
    fprintf(stderr, "[host_runner] tracing %u functions at base 0x%" PRIx64 "\n", g_trace_count, base);
    return true;
}
static int func_trace_hit(uint64_t rip) {
    if (!g_trace_hit || rip < g_guest_base) return 0;
    const uint64_t va = rip - g_guest_base;
    uint32_t lo = 0, hi = g_trace_count;
    while (lo < hi) {
        const uint32_t mid = (lo + hi) / 2;
        if (g_trace_va[mid] < va) lo = mid + 1; else hi = mid;
    }
    if (lo == g_trace_count || g_trace_va[lo] != va) return 0;
    *(volatile uint8_t*)(uintptr_t)rip = g_trace_orig[lo];
    g_trace_hit[lo] = 1;
    return 1;
}
static void func_trace_save(void) {
    FILE* f = g_trace_hit ? fopen(g_trace_path, "w") : NULL;
    if (!f) return;
    uint32_t n = 0;
    for (uint32_t i = 0; i < g_trace_count; i++)
        if (g_trace_hit[i]) { fprintf(f, "%x\n", g_trace_va[i]); n++; }
    fclose(f);
    printf("[host_runner] %u of %u guest functions ran\n", n, g_trace_count);
}

static int host_mem_committed(uint64_t addr, uint64_t len, uint64_t* region_end) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!addr) return 0;
    if (!VirtualQuery((void*)(uintptr_t)addr, &mbi, sizeof(mbi))) return 0;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return 0;
    uint64_t end = (uint64_t)(uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    if (region_end) *region_end = end;
    return addr + len > addr && addr + len <= end;
}

static int wd2_eval_dump(const Wd2VehDump* d, uint64_t* out_addr) {
    uint64_t cur = d->raw ? d->start : g_guest_base + d->start;
    for (int s = 0; s < d->nsteps; s++) {
        if (d->kind[s] == 0) {
            cur += d->off[s];
        } else {
            if (!host_mem_committed(cur, 8, NULL)) return 0;
            uint64_t v = 0;
            memcpy(&v, (void*)(uintptr_t)cur, 8);
            cur = v;
        }
    }
    *out_addr = cur;
    return 1;
}

static void wd2_dump_emit_str(int to_veh, const char* s) {
    if (to_veh) veh_str(s); else fputs(s, stderr);
}
static void wd2_dump_emit_ch(int to_veh, char c) {
    if (to_veh) veh_ch(c); else fputc(c, stderr);
}
static void wd2_dump_emit_hex(int to_veh, uint64_t v) {
    if (to_veh) { veh_hex(v); }
    else { fprintf(stderr, "%#llx", (unsigned long long)v); }
}

static void wd2_dump_one(const Wd2VehDump* d, int to_veh) {
    uint64_t addr = 0;
    int ok = wd2_eval_dump(d, &addr);
    wd2_dump_emit_str(to_veh, "    dump[");
    wd2_dump_emit_str(to_veh, d->label);
    wd2_dump_emit_str(to_veh, "] -> ");
    wd2_dump_emit_hex(to_veh, addr);
    wd2_dump_emit_ch(to_veh, '\n');
    uint64_t rend = 0;
    if (!ok || !host_mem_committed(addr, 1, &rend)) {
        wd2_dump_emit_str(to_veh, "      <unmapped>\n");
        return;
    }
    uint64_t len = d->len ? d->len : 64;
    for (uint64_t off = 0; off < len; off += 16) {
        wd2_dump_emit_str(to_veh, "      ");
        wd2_dump_emit_hex(to_veh, addr + off);
        wd2_dump_emit_str(to_veh, ":");
        for (uint64_t j = 0; j < 16 && off + j < len; j += 8) {
            uint64_t q = 0;
            if (addr + off + j + 8 <= rend)
                memcpy(&q, (void*)(uintptr_t)(addr + off + j), 8);
            wd2_dump_emit_ch(to_veh, ' ');
            wd2_dump_emit_hex(to_veh, q);
        }
        wd2_dump_emit_ch(to_veh, '\n');
    }
}

static void wd2_dump_all(int to_veh) {
    for (int i = 0; i < g_veh_dump_count; i++) {
        wd2_dump_one(&g_veh_dumps[i], to_veh);
    }
}

static int wd2_parse_dump_expr(const char* s, Wd2VehDump* d) {
    memset(d, 0, sizeof(*d));
    const char* p = s;
    if (*p == '%') { d->raw = 1; p++; }
    char* end = NULL;
    d->start = strtoull(p, &end, 0);
    if (end == p) return -1;
    p = end;
    while (*p) {
        if (*p == '*') {
            if (d->nsteps >= WD2_MAX_DUMP_STEPS) return -1;
            d->kind[d->nsteps] = 1;
            d->off[d->nsteps] = 0;
            d->nsteps++;
            p++;
        } else if (*p == '+' || *p == '-') {
            int neg = (*p == '-');
            char* e2 = NULL;
            uint64_t v = strtoull(p + 1, &e2, 0);
            if (e2 == p + 1) return -1;
            if (d->nsteps >= WD2_MAX_DUMP_STEPS) return -1;
            d->kind[d->nsteps] = 0;
            d->off[d->nsteps] = neg ? (uint64_t)(-(int64_t)v) : v;
            d->nsteps++;
            p = e2;
        } else if (*p == '@') {
            char* e2 = NULL;
            uint64_t v = strtoull(p + 1, &e2, 0);
            if (e2 == p + 1) return -1;
            d->len = v;
            p = e2;
        } else {
            return -1;
        }
    }
    if (d->len == 0) d->len = 64;
    snprintf(d->label, sizeof(d->label), "%s", s);
    return 0;
}

static void wd2_host_veh_report(PEXCEPTION_POINTERS ep) {
    g_veh_len = 0;
    EXCEPTION_RECORD* er = ep->ExceptionRecord;
    CONTEXT* ctx = ep->ContextRecord;
    uint64_t rip = (uint64_t)ctx->Rip;
    veh_str("\n*** GUEST EXCEPTION code=");
    veh_hex_width((uint32_t)er->ExceptionCode, 8);
    veh_str(" at rip=");
    veh_hex(rip);
    if (rip >= g_guest_base && rip < g_guest_base + g_guest_span) {
        veh_str(" (guest VA ");
        veh_hex(rip - g_guest_base);
        veh_ch(')');
    } else if (rip >= WD2_IMPORT_STUB_BASE &&
               rip < WD2_IMPORT_STUB_BASE + 0x200000ULL) {
        veh_str(" (import stub #");
        veh_hex((rip - WD2_IMPORT_STUB_BASE) / WD2_IMPORT_STUB_STRIDE);
        veh_ch(')');
    }
    veh_str("\n    rsp="); veh_hex((uint64_t)ctx->Rsp);
    veh_str(" rbp="); veh_hex((uint64_t)ctx->Rbp);
    veh_str(" rax="); veh_hex((uint64_t)ctx->Rax);
    veh_str(" rbx="); veh_hex((uint64_t)ctx->Rbx);
    veh_ch('\n');
    veh_str("    rdi="); veh_hex((uint64_t)ctx->Rdi);
    veh_str(" rsi="); veh_hex((uint64_t)ctx->Rsi);
    veh_str(" rdx="); veh_hex((uint64_t)ctx->Rdx);
    veh_str(" rcx="); veh_hex((uint64_t)ctx->Rcx);
    veh_ch('\n');
    veh_str("    r8="); veh_hex((uint64_t)ctx->R8);
    veh_str(" r9="); veh_hex((uint64_t)ctx->R9);
    veh_str(" r10="); veh_hex((uint64_t)ctx->R10);
    veh_str(" r11="); veh_hex((uint64_t)ctx->R11);
    veh_ch('\n');
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
        veh_str("    access violation: ");
        veh_str(er->ExceptionInformation[0] == 0 ? "read address " : "write address ");
        veh_hex((uint64_t)er->ExceptionInformation[1]);
        veh_ch('\n');
    }
    uint64_t* sp = (uint64_t*)ctx->Rsp;
    for (int i = 0; i < 8; i++) {
        uint64_t a = (uint64_t)(uintptr_t)(sp + i);
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void*)(uintptr_t)a, &mbi, sizeof(mbi))) break;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) break;
        if (a + 8 > (uint64_t)(uintptr_t)mbi.BaseAddress + mbi.RegionSize) break;
        veh_str("    stack["); veh_hex((uint64_t)i);
        veh_str("] @"); veh_hex(a);
        veh_str(" = "); veh_hex(sp[i]);
        veh_ch('\n');
    }
    veh_ch('\n');
    veh_str("    rbp chain returns:");
    {
        uint64_t bp = (uint64_t)ctx->Rbp;
        for (int i = 0; i < 10; i++) {
            if (!bp || (bp & 7)) break;
            MEMORY_BASIC_INFORMATION mbi;
            if (!VirtualQuery((void*)(uintptr_t)bp, &mbi, sizeof(mbi))) break;
            if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) break;
            uint64_t rlim = (uint64_t)(uintptr_t)mbi.BaseAddress + mbi.RegionSize;
            if (bp + 16 > rlim) break;
            uint64_t ret = *(uint64_t*)(uintptr_t)(bp + 8);
            uint64_t next = *(uint64_t*)(uintptr_t)bp;
            veh_ch(' '); veh_hex(ret);
            if (next <= bp) break;
            bp = next;
        }
        veh_ch('\n');
    }
    wd2_dump_all(1);
    /* Most recent import dispatches (newest first). */
    {
        uint64_t seq = wd2_recent_dispatch_seq;
        veh_str("    total dispatched=");
        veh_dec(seq);
        veh_ch('\n');
        for (uint64_t i = 0; i < WD2_RECENT_DISPATCH_MAX && i < seq; i++) {
            const Wd2RecentDispatch* r =
                &wd2_recent_dispatches[(seq - 1 - i) % WD2_RECENT_DISPATCH_MAX];
            if (r->seq != seq - i) continue;
            veh_str("    #"); veh_dec(r->seq);
            veh_str(" idx="); veh_dec(r->sym_index);
            if (g_veh_dispatcher && r->sym_index < g_veh_dispatcher->binding_count) {
                const Wd2ImportSymbol* sym = &g_veh_dispatcher->image->symbols[r->sym_index];
                veh_str(" ");
                veh_str(sym->import_lib_name ? sym->import_lib_name : "?");
                veh_str("::");
                if (sym->resolved_name && sym->resolved_name[0]) veh_str(sym->resolved_name);
                else veh_str(sym->nid ? sym->nid : sym->full_name);
            }
            veh_str(" ret="); veh_hex(r->retaddr);
            veh_str(" a0="); veh_hex(r->args[0]);
            veh_str(" a1="); veh_hex(r->args[1]);
            veh_str(" a2="); veh_hex(r->args[2]);
            veh_str(" a3="); veh_hex(r->args[3]);
            veh_ch('\n');
        }
    }
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(h, g_veh_report, (DWORD)g_veh_len, &written, NULL);
    }
    /* TerminateProcess avoids running DLL detach handlers on the small VEH stack. */
    TerminateProcess(GetCurrentProcess(), 3);
    ExitProcess(3);
}

/*
 * VEH filter called from wd2_host_veh_entry with host FS and a dedicated
 * stack. Recover from the kernel dropping a user-mode FS base: if the guest
 * code faulted on a small address and the guest TLS base was not active at
 * the time, put the guest TLS base back and retry the instruction. Genuine
 * faults are reported once and terminate the process.
 */
static void veh_print_cstr(const char* label, uint64_t ptr) {
    if (ptr < 0x10000ULL) {
        fprintf(stderr, " %s=%#llx", label, (unsigned long long)ptr);
        return;
    }
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((void*)(uintptr_t)ptr, &mbi, sizeof(mbi)) ||
        mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
        fprintf(stderr, " %s=%#llx", label, (unsigned long long)ptr);
        return;
    }
    char buf[120];
    size_t n = 0;
    const char* p = (const char*)(uintptr_t)ptr;
    size_t avail = (size_t)((uintptr_t)mbi.BaseAddress + mbi.RegionSize - ptr);
    if (avail > 100) avail = 100;
    while (n < avail && n < sizeof(buf) - 1 && p[n]) {
        unsigned char c = (unsigned char)p[n];
        if (c < 0x20 || c > 0x7e) break;
        buf[n++] = (char)c;
    }
    buf[n] = 0;
    fprintf(stderr, " %s=%#llx(\"%s\")", label, (unsigned long long)ptr, buf);
}

/* True if the faulting instruction carries an FS segment override (0x64). */
static int veh_insn_uses_fs(const uint8_t* insn) {
    if ((uint64_t)(uintptr_t)insn < 0x10000ULL) return 0; /* jump through null */
    for (int i = 0; i < 4; i++) {
        switch (insn[i]) {
            case 0x64: return 1;
            case 0x66: case 0x67: case 0xF0: case 0xF2: case 0xF3: break;
            default: return 0;
        }
    }
    return 0;
}

LONG wd2_host_veh_filter(PEXCEPTION_POINTERS ep) {
    EXCEPTION_RECORD* er = ep->ExceptionRecord;
    CONTEXT* ctx = ep->ContextRecord;

    if (er->ExceptionCode == EXCEPTION_BREAKPOINT && func_trace_hit((uint64_t)ctx->Rip)) return EXCEPTION_CONTINUE_EXECUTION;

    if (er->ExceptionCode == EXCEPTION_SINGLE_STEP) {
        uint64_t rip = (uint64_t)ctx->Rip;
        for (int i = 0; i < g_watch_count; i++) {
            if (rip != g_watch_addr[i]) continue;
            uint64_t hit = ++g_watch_hits[i];
            int show = hit <= 16;
            if (g_watch_guest_va[i] == 0x103f20 && getenv("WD2_WATCH_SHADOW")) {
                show = 0;
                uint64_t ep = (uint64_t)ctx->Rdi, namep = 0;
                if (tun_readable((void*)(uintptr_t)ep, 0x58)) memcpy(&namep, (void*)(uintptr_t)(ep + 0x28), 8);
                if (namep && tun_readable((void*)(uintptr_t)namep, 1)) {
                    const char* nm = (const char*)(uintptr_t)namep;
                    if (strstr(nm, "hadow") || strstr(nm, "Shadow") || strstr(nm, "AO") || strstr(nm, "Resolution")) {
                        if (g_watch_shadow_hits < 200) {
                            g_watch_shadow_hits++;
                            uint32_t off = 0; memcpy(&off, (void*)(uintptr_t)(ep + 0x50), 4);
                            uint64_t valp = (uint64_t)ctx->Rsi + off;
                            uint32_t v = 0;
                            if (tun_readable((void*)(uintptr_t)valp, 4)) memcpy(&v, (void*)(uintptr_t)valp, 4);
                            fprintf(stderr, "[shadowp] #%d entry=%#llx '%s' off=%#x base=%#llx ptr=%#llx val=%#x(%u,%.4g) ret=%#llx\n",
                                    g_watch_shadow_hits, (unsigned long long)ep, nm, off,
                                    (unsigned long long)ctx->Rsi, (unsigned long long)valp, v, v, (double)*(float*)&v,
                                    (unsigned long long)(uintptr_t)(*(uint64_t*)(uintptr_t)ctx->Rsp));
                            fflush(stderr);
                        }
                    }
                }
            }
            if (show) {
                uint64_t ret = 0;
                uint64_t rsp = (uint64_t)ctx->Rsp;
                MEMORY_BASIC_INFORMATION mbi;
                if (VirtualQuery((void*)(uintptr_t)rsp, &mbi, sizeof(mbi)) &&
                    mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
                    rsp + 8 <= (uint64_t)(uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
                    ret = *(uint64_t*)(uintptr_t)rsp;
                }
                fprintf(stderr,
                        "[watch %#llx] hit#%llu rsp=%#llx ret=%#llx rax=%#llx rbx=%#llx",
                        (unsigned long long)g_watch_guest_va[i], (unsigned long long)hit,
                        (unsigned long long)rsp, (unsigned long long)ret,
                        (unsigned long long)ctx->Rax, (unsigned long long)ctx->Rbx);
                fprintf(stderr, " rdi=%#llx rsi=%#llx rdx=%#llx rcx=%#llx r8=%#llx r9=%#llx",
                        (unsigned long long)ctx->Rdi, (unsigned long long)ctx->Rsi,
                        (unsigned long long)ctx->Rdx, (unsigned long long)ctx->Rcx,
                        (unsigned long long)ctx->R8, (unsigned long long)ctx->R9);
                veh_print_cstr(" rdi_str", (uint64_t)ctx->Rdi);
                veh_print_cstr(" rsi_str", (uint64_t)ctx->Rsi);
                fprintf(stderr, "\n");
                if (g_watch_dump && g_veh_dump_count > 0) {
                    wd2_dump_all(0);
                }
                fflush(stderr);
            }
            ctx->Dr6 = 0;
            /* Resume flag: execute this instruction once without re-firing. */
            ctx->EFlags |= 0x10000ULL;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }

    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
        uint64_t expected_fs = wd2_native_bridge_current_guest_fs();
        if (!expected_fs) expected_fs = wd2_guest_tls_base;
        uint64_t addr = (uint64_t)er->ExceptionInformation[1];
        if (expected_fs != 0 && addr < 0x10000ULL) {
            /*
             * Spin loops hit the same fs: instruction with a dropped base any
             * number of times, so a retry cap is wrong. The segment prefix
             * tells a lost FS base from a genuine null dereference.
             */
            if (veh_insn_uses_fs((const uint8_t*)(uintptr_t)ctx->Rip)) {
                host_set_fs_base(expected_fs);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
    }
    wd2_host_veh_report(ep);
    return EXCEPTION_CONTINUE_SEARCH;
}

static uint64_t host_alloc_stack(size_t size) {
    void* p = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    return (uint64_t)(uintptr_t)p;
}

static uint64_t host_alloc_tls(size_t size) {
    void* p = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) return 0;
    /*
     * Variant-II TLS layout (Orbis): FS base points at the TCB, fs:[0] holds
     * the TCB self pointer, and thread-local variables live at negative
     * offsets from it (compiler emits fs:[0] + tpoff, tpoff < 0). Keep half
     * of the region below the TCB for those variables.
     */
    uint64_t tp = (uint64_t)(uintptr_t)p + size / 2;
    *(uint64_t*)(uintptr_t)tp = tp;
    /* Stack protector canary at fs:0x28 (matches common x86-64 layouts). */
    *(uint64_t*)(uintptr_t)(tp + 0x28) = 0x5A5A5A5A5A5A5A00ULL;
    return tp;
}

static void host_set_fs_base(uint64_t value) {
    __asm__ __volatile__("wrfsbase %0" :: "r"(value));
}
static uint64_t host_get_fs_base(void) {
    uint64_t value = 0;
    __asm__ __volatile__("rdfsbase %0" : "=r"(value));
    return value;
}
static uint64_t host_last_retaddr(void) {
    uint64_t seq = wd2_recent_dispatch_seq;
    if (!seq) return 0;
    return wd2_recent_dispatches[(seq - 1) % WD2_RECENT_DISPATCH_MAX].retaddr;
}
static int host_install_watchpoints(uint64_t guest_base) {
    if (g_watch_count <= 0) return 1;
    HANDLE h = GetCurrentThread();
    CONTEXT ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (!GetThreadContext(h, &ctx)) {
        fprintf(stderr, "GetThreadContext failed: %lu\n", (unsigned long)GetLastError());
        return 0;
    }
    for (int i = 0; i < g_watch_count; i++) {
        g_watch_addr[i] = guest_base + g_watch_guest_va[i];
        if (i == 0) ctx.Dr0 = g_watch_addr[i];
        else if (i == 1) ctx.Dr1 = g_watch_addr[i];
        else if (i == 2) ctx.Dr2 = g_watch_addr[i];
        else ctx.Dr3 = g_watch_addr[i];
    }
    /* Local enable bits L0..L3, execute breakpoints (RW=00, LEN=00). */
    ctx.Dr7 = 0x55ULL;
    ctx.Dr6 = 0;
    ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (!SetThreadContext(h, &ctx)) {
        fprintf(stderr, "SetThreadContext failed: %lu\n", (unsigned long)GetLastError());
        return 0;
    }
    for (int i = 0; i < g_watch_count; i++) {
        fprintf(stderr, "[host_runner] watch %#llx (addr 0x%llx)\n",
                (unsigned long long)g_watch_guest_va[i],
                (unsigned long long)g_watch_addr[i]);
    }
    fflush(stderr);
    return 1;
}
#else
static uint64_t host_alloc_stack(size_t size) {
    void* p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? 0 : (uint64_t)(uintptr_t)p;
}
static uint64_t host_alloc_tls(size_t size) {
    void* p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return 0;
    uint64_t tp = (uint64_t)(uintptr_t)p + size / 2;
    *(uint64_t*)(uintptr_t)tp = tp;
    *(uint64_t*)(uintptr_t)(tp + 0x28) = 0x5A5A5A5A5A5A5A00ULL;
    return tp;
}
static void host_set_fs_base(uint64_t value) {
    (void)value; /* arch_prctl(ARCH_SET_FS) on Linux if ever needed */
}
static uint64_t host_get_fs_base(void) {
    return 0;
}
static int host_install_watchpoints(uint64_t guest_base) {
    (void)guest_base;
    return g_watch_count <= 0;
}
#endif

__attribute__((unused)) static uint64_t try_load_image(const char* elf, Wd2Image* img) {
    static const uint64_t candidates[] = {
        0x0000000100000000ULL,
        0x0000000200000000ULL,
        0x0000000300000000ULL,
        0x0000000400000000ULL,
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (wd2_image_load_bias(elf, candidates[i], img)) return candidates[i];
    }
    return 0;
}

/* Minimal ELF64 headers for locating PT_TLS in the eboot. */
typedef struct HostElf64Ehdr {
    uint8_t ident[16];
    uint16_t type;
    uint16_t machine;
    uint32_t version;
    uint64_t entry;
    uint64_t phoff;
    uint64_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
} HostElf64Ehdr;
typedef struct HostElf64Phdr {
    uint32_t type;
    uint32_t flags;
    uint64_t offset;
    uint64_t vaddr;
    uint64_t paddr;
    uint64_t filesz;
    uint64_t memsz;
    uint64_t align;
} HostElf64Phdr;

static void host_load_pt_tls(const char* elf) {
    FILE* f = fopen(elf, "rb");
    if (!f) return;
    HostElf64Ehdr eh;
    if (fread(&eh, 1, sizeof(eh), f) == sizeof(eh) &&
        memcmp(eh.ident, "\x7f""ELF", 4) == 0 && eh.phentsize >= sizeof(HostElf64Phdr)) {
        for (uint16_t i = 0; i < eh.phnum; i++) {
            HostElf64Phdr ph;
            if (fseek(f, (long)(eh.phoff + (uint64_t)i * eh.phentsize), SEEK_SET) != 0) break;
            if (fread(&ph, 1, sizeof(ph), f) != sizeof(ph)) break;
            if (ph.type == 7 && ph.filesz > 0 && ph.filesz <= sizeof(g_tls_template)) {
                if (fseek(f, (long)ph.offset, SEEK_SET) == 0 &&
                    fread(g_tls_template, 1, (size_t)ph.filesz, f) == (size_t)ph.filesz) {
                    g_tls_filesz = ph.filesz;
                    g_tls_memsz = ph.memsz;
                    g_tls_align = ph.align ? ph.align : 8;
                    fprintf(stderr,
                            "[host_runner] PT_TLS filesz=0x%llx memsz=0x%llx align=0x%llx vaddr=0x%llx\n",
                            (unsigned long long)ph.filesz, (unsigned long long)ph.memsz,
                            (unsigned long long)ph.align, (unsigned long long)ph.vaddr);
                }
                break;
            }
        }
    }
    fclose(f);
}

static void host_apply_tls_template(uint64_t tp) {
    if (!g_tls_filesz || !tp) return;
    uint64_t align = g_tls_align < 8 ? 8 : g_tls_align;
    uint64_t off = (g_tls_memsz + align - 1) & ~(align - 1);
    if (off > 0 && off + 0x100 < 0x8000) {
        memcpy((void*)(uintptr_t)(tp - off), g_tls_template, (size_t)g_tls_filesz);
    }
}

static void host_dump_stats(const char* reason) {
#ifdef WD2_HOST_WINDOWS
    if (InterlockedExchange(&g_stats_lock, 1) != 0) return;
    func_trace_save();
#ifdef WD2_LIFTED_BOOT
    wd2_lifted_report();
#endif
#endif
#ifdef WD2_HOST_WINDOWS
    FILETIME created, exited, kernel, user;
    if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
        printf("[host_runner] CPU time: user %.1f s, kernel %.1f s\n",
               (double)((uint64_t)user.dwHighDateTime << 32 | user.dwLowDateTime) / 1e7,
               (double)((uint64_t)kernel.dwHighDateTime << 32 | kernel.dwLowDateTime) / 1e7);
#endif
    printf("[host_runner] %s: import calls: dispatched=%" PRIu64 " handled=%" PRIu64
           " unhandled=%" PRIu64 " invalid=%" PRIu64 "\n",
           reason ? reason : "import calls",
           wd2_native_bridge_dispatch_count(),
           g_dispatcher ? __atomic_load_n(&g_dispatcher->handled_calls, __ATOMIC_RELAXED) : 0,
           g_dispatcher ? __atomic_load_n(&g_dispatcher->unhandled_calls, __ATOMIC_RELAXED) : 0,
           g_dispatcher ? __atomic_load_n(&g_dispatcher->invalid_stub_calls, __ATOMIC_RELAXED) : 0);
    if (g_dispatcher && g_image) {
        for (uint32_t i = 0; i < g_dispatcher->binding_count; i++) {
            Wd2ImportBinding* b = &g_dispatcher->bindings[i];
            uint64_t count = __atomic_load_n(&b->call_count, __ATOMIC_RELAXED);
            if (count == 0) continue;
            const Wd2ImportSymbol* sym = &g_image->symbols[i];
            printf("  %8" PRIu64 "  %-18s %-32s %s\n",
                   count,
                   sym->import_lib_name,
                   sym->resolved_name ? sym->resolved_name : sym->full_name,
                   b->handler ? "" : "(unhandled)");
        }
    }
    fflush(stdout);
}

#ifdef WD2_HAVE_VK
/* --render DIR N: draw every frame, save every Nth as DIR/frameNNNNNN.png. */
static const char* g_render_dir;
static uint64_t g_render_every, g_render_frames, g_render_from;
/* --render-from FLIP[:MS]: the null GPU until that flip, to get far into the game quickly.
 * With MS, only compute shaders run until that time: the game reads the brightness of the
 * scene back and keeps an infinite exposure for good if nothing measures it. */
static uint64_t g_render_draw_ms, g_render_start_ms;
static bool render_draws(void) { return GetTickCount64() - g_render_start_ms >= g_render_draw_ms; }
static void render_packet(int queue, uint32_t op, const uint32_t* body, uint32_t n) {
    if (g_render_frames < g_render_from) return;
    if (g_render_draw_ms) wd2_vk_draws(render_draws());
    wd2_vk_packet(queue, op, body, n);
}
static void render_flip(int32_t buffer) {
    uint64_t n = g_render_frames++;
    if (n < g_render_from) return;
    if (n % g_render_every == 0 && render_draws()) {
        char path[1024];
        snprintf(path, sizeof path, "%s/frame%06" PRIu64 ".png", g_render_dir, n);
        bool ok = wd2_vk_save(wd2_gnm_display_buffer(buffer), path);
        fprintf(stderr, "[render] frame %" PRIu64 " %s, %llu ms: ", n, ok ? "saved" : "has no picture", (unsigned long long)GetTickCount64());
        wd2_vk_dump(stderr);
    }
    wd2_vk_next_frame();
}
/* This renderer waits at every label itself; the hook only makes the null GPU
 * hold labels back as it does on the Switch. */
static void render_sync(void) {}
static bool render_start(const char* dir, uint64_t every) {
    static const Wd2GpuBackend backend = { render_packet, render_flip, render_sync };
    Wd2VkConfig cfg = { .next_area = wd2_gnm_next_area, .next_freed = wd2_vmem_next_freed };
    g_render_dir = dir;
    g_render_start_ms = GetTickCount64();
    g_render_every = every ? every : 1;
    if (!wd2_vk_init(&cfg)) return false;
    wd2_gpu_set_backend(&backend);
    return true;
}
#endif

#ifdef WD2_HOST_WINDOWS
/* --sample-ms: also dump GPU and thread state at this interval. */
static uint64_t g_sample_ms;
static DWORD WINAPI host_watchdog(LPVOID ms) {
    uint64_t end = GetTickCount64() + (uintptr_t)ms;
    for (uint64_t now; (now = GetTickCount64()) < end;) {
        uint64_t left = end - now;
        if (!g_sample_ms || left <= g_sample_ms) { Sleep((DWORD)left); continue; }
        Sleep((DWORD)g_sample_ms);
        printf("[sample] %llu ms left\n", (unsigned long long)(end - GetTickCount64()));
        wd2_gpu_dump(stdout);
        wd2_vmem_dump(stdout);
        wd2_host_threads_dump();
    }
    host_mt_finish_process("time limit", 0);
    return 0;
}
#endif

static const char* g_game_args = ""; /* options for cmdline.txt */

/* TEMP DEBUG: dump the gfx tunable registry entries whose name contains "hadow". */
static int tun_readable(const void* p, size_t n) {
    MEMORY_BASIC_INFORMATION mbi;
    uintptr_t a = (uintptr_t)p, end = a + n;
    if (end < a) return 0;
    while (a < end) {
        if (!VirtualQuery((LPCVOID)a, &mbi, sizeof mbi)) return 0;
        if (mbi.State != MEM_COMMIT) return 0;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return 0;
        a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    return 1;
}
static void tun_dump_once(uint64_t base, const char* tag) {
    uint8_t* vec = (uint8_t*)(uintptr_t)(base + 0x65ab3f8ULL);
    if (!tun_readable(vec, 16)) { fprintf(stderr, "[tun %s] vec unmapped\n", tag); return; }
    uint64_t begin, meta;
    memcpy(&begin, vec, 8); memcpy(&meta, vec + 8, 8);
    uint32_t cap = (uint32_t)meta, count = (uint32_t)(meta >> 32);
    fprintf(stderr, "[tun %s] vec begin=%#llx cap=%u count=%u\n", tag, (unsigned long long)begin, cap, count);
    if (!begin || count > 5000 || !tun_readable((void*)(uintptr_t)begin, (size_t)count * 8)) return;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t e = 0;
        memcpy(&e, (void*)(uintptr_t)(begin + i * 8), 8);
        if (!e || !tun_readable((void*)(uintptr_t)e, 0x58)) continue;
        uint8_t* ep = (uint8_t*)(uintptr_t)e;
        uint64_t namep = 0;
        memcpy(&namep, ep + 0x28, 8);
        if (!namep || !tun_readable((void*)(uintptr_t)namep, 1)) continue;
        const char* name = (const char*)(uintptr_t)namep;
        uint64_t q[11];
        memcpy(q, ep, 0x58);
        if (!strcmp(tag, "2500ms")) {
            int typ = q[1] & 0xff;
            fprintf(stderr, "[tunall] #%02u off=%#05llx flag=%d '%s'\n", i, (unsigned long long)(q[10] & 0xffffffff), typ, name);
            continue;
        }
        if (!strstr(name, "hadow")) continue;
        fprintf(stderr, "[tun %s] #%u %p '%s'\n", tag, i, (void*)ep, name);
        fprintf(stderr, "    v=%#llx s=%#llx t10=%#llx t18=%#llx f20=%#llx name=%#llx hash=%#llx o38=%#llx o40=%#llx h48=%#llx d50=%#llx\n",
                (unsigned long long)q[0], (unsigned long long)q[1], (unsigned long long)q[2],
                (unsigned long long)q[3], (unsigned long long)q[4], (unsigned long long)q[5],
                (unsigned long long)q[6], (unsigned long long)q[7], (unsigned long long)q[8],
                (unsigned long long)q[9], (unsigned long long)q[10]);
        for (int k = 0; k < 2; k++) {
            uint64_t tp = q[2 + k];
            uint64_t tq[8];
            if (tp && tun_readable((void*)(uintptr_t)tp, 0x40)) {
                memcpy(tq, (void*)(uintptr_t)tp, 0x40);
                fprintf(stderr, "    T%d@%#llx: %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx\n", k,
                        (unsigned long long)tp, (unsigned long long)tq[0], (unsigned long long)tq[1],
                        (unsigned long long)tq[2], (unsigned long long)tq[3], (unsigned long long)tq[4],
                        (unsigned long long)tq[5], (unsigned long long)tq[6], (unsigned long long)tq[7]);
                if (tun_readable((void*)(uintptr_t)tq[0], 1)) fprintf(stderr, "      str0='%s'\n", (const char*)(uintptr_t)tq[0]);
            }
        }
        uint64_t obj = q[7];
        if (obj && tun_readable((void*)(uintptr_t)obj, 0x28)) {
            uint64_t o[5];
            memcpy(o, (void*)(uintptr_t)obj, 0x28);
            fprintf(stderr, "    O@%#llx: %016llx %016llx %016llx %016llx %016llx\n",
                    (unsigned long long)obj, (unsigned long long)o[0], (unsigned long long)o[1],
                    (unsigned long long)o[2], (unsigned long long)o[3], (unsigned long long)o[4]);
            for (int k = 0; k < 2; k++) {
                uint64_t sp = o[2 + k];
                if (sp && tun_readable((void*)(uintptr_t)sp, 1)) fprintf(stderr, "      Ostr%d='%s'\n", k, (const char*)(uintptr_t)sp);
                else if (sp && tun_readable((void*)(uintptr_t)sp, 32)) {
                    uint64_t x[4]; memcpy(x, (void*)(uintptr_t)sp, 32);
                    fprintf(stderr, "      Odata%d@%#llx: %016llx %016llx %016llx %016llx\n", k,
                            (unsigned long long)sp, (unsigned long long)x[0], (unsigned long long)x[1],
                            (unsigned long long)x[2], (unsigned long long)x[3]);
                }
            }
        }
    }
}
static int tun_pow2_ok(uint32_t v) {
    return v >= 128 && v <= 16384 && (v & (v - 1)) == 0;
}
static uintptr_t g_cand_addr[32];
static int g_cand_n;
static uint8_t g_cand_snap[32][0x180];
static int g_cand_snap_ok;
static void tun_scan_globals(uint64_t base) {
    fprintf(stderr, "[glob] --- qwords 0x65ab380..0x65ab900 ---\n");
    for (uint64_t va = 0x65ab380; va < 0x65ab900; va += 8) {
        uint64_t v = 0;
        memcpy(&v, (void*)(uintptr_t)(base + va), 8);
        if (v) fprintf(stderr, "[glob] %#llx = %#llx\n", (unsigned long long)va, (unsigned long long)v);
    }
    fprintf(stderr, "[scan] scanning readable memory for shadow tunables struct...\n");
    uintptr_t a = 0x10000;
    int cands = 0;
    while (a < 0x8000000000ULL) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((LPCVOID)a, &mbi, sizeof mbi)) break;
        uintptr_t rs = (uintptr_t)mbi.BaseAddress, re = rs + mbi.RegionSize;
        if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
            (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) &&
            mbi.RegionSize >= 0x140) {
            /* scan 4-byte aligned; skip own stack? include all */
            for (uintptr_t p = (rs + 3) & ~(uintptr_t)3; p + 0x130 <= re; p += 4) {
                const uint8_t* q = (const uint8_t*)p;
                uint32_t s54, s58, s5c;
                memcpy(&s54, q + 0x54, 4); memcpy(&s58, q + 0x58, 4); memcpy(&s5c, q + 0x5c, 4);
                if (!tun_pow2_ok(s54) || !tun_pow2_ok(s58) || !tun_pow2_ok(s5c)) continue;
                int32_t i3c, i40, i34, i28, i2c, i30, i60, i64;
                memcpy(&i3c, q + 0x3c, 4); memcpy(&i40, q + 0x40, 4); memcpy(&i34, q + 0x34, 4);
                memcpy(&i28, q + 0x28, 4); memcpy(&i2c, q + 0x2c, 4); memcpy(&i30, q + 0x30, 4);
                memcpy(&i60, q + 0x60, 4); memcpy(&i64, q + 0x64, 4);
                if (!(i3c >= 0 && i3c <= 1) || !(i40 >= 0 && i40 <= 1) || !(i34 >= 0 && i34 <= 1)) continue;
                if (!(i28 >= 0 && i28 <= 1) || !(i2c >= 0 && i2c <= 1) || !(i30 >= 0 && i30 <= 1)) continue;
                if (!(i60 >= 0 && i60 <= 1) || !(i64 >= 0 && i64 <= 3)) continue;
                float f38, f44, f48, f4c, f50, f68;
                memcpy(&f38, q + 0x38, 4); memcpy(&f44, q + 0x44, 4); memcpy(&f48, q + 0x48, 4);
                memcpy(&f4c, q + 0x4c, 4); memcpy(&f50, q + 0x50, 4); memcpy(&f68, q + 0x68, 4);
                if (!(f38 > 0 && f38 < 1e5) || !(f44 > 0 && f44 < 1e5) || !(f48 > 0 && f48 < 1e5) ||
                    !(f4c > 0 && f4c < 1e5) || !(f50 > 0 && f50 < 1e5) || !(f68 > 0 && f68 < 10)) continue;
                cands++;
                if (g_cand_n < 32) {
                    g_cand_addr[g_cand_n] = p;
                    if (p + 0x180 <= re) memcpy(g_cand_snap[g_cand_n], q, 0x180);
                    g_cand_n++;
                }
                if (cands <= 20) {
                    fprintf(stderr, "[scan] cand#%d @ %#llx: sizes=%u,%u,%u flags=%d%d%d%d%d%d%d%d f38=%.4g ranges=%.4g,%.4g,%.4g,%.4g f68=%.4g\n",
                            cands, (unsigned long long)p, s54, s58, s5c, i3c, i40, i34, i28, i2c, i30, i60, i64,
                            f38, f44, f48, f4c, f50, f68);
                    fprintf(stderr, "[scan]   bytes:");
                    for (int k = 0; k < 0x130; k += 4) {
                        uint32_t w; memcpy(&w, q + k, 4);
                        if (k % 16 == 0) fprintf(stderr, "\n[scan]   +%03x:", k);
                        fprintf(stderr, " %08x", w);
                    }
                    fprintf(stderr, "\n");
                }
            }
        }
        a = re;
    }
    fprintf(stderr, "[scan] total candidates: %d\n", cands);
    for (int k = 0; k < g_cand_n; k++) {
        fprintf(stderr, "[bytes] cand#%d @ %#llx ", k + 1, (unsigned long long)g_cand_addr[k]);
        const uint8_t* q = (const uint8_t*)g_cand_addr[k];
        for (int off = 0; off < 0x198; off += 16) {
            for (int j = 0; j < 16 && off + j < 0x198; j++) fprintf(stderr, "%02x", q[off + j]);
            fprintf(stderr, " ");
        }
        fprintf(stderr, "\n");
    }
    g_cand_snap_ok = 1;
    fprintf(stderr, "[regions] listing committed regions >= 0x100000000...\n");
    {
        int nr = 0;
        uintptr_t q = 0x100000000ULL;
        while (nr < 80) {
            MEMORY_BASIC_INFORMATION mbi;
            if (!VirtualQuery((LPCVOID)q, &mbi, sizeof mbi)) break;
            uintptr_t rs = (uintptr_t)mbi.BaseAddress, re = rs + mbi.RegionSize;
            if (mbi.State == MEM_COMMIT)
                fprintf(stderr, "[regions] %#llx-%#llx prot=%#lx size=%#llx\n", (unsigned long long)rs,
                        (unsigned long long)re, (unsigned long)mbi.Protect, (unsigned long long)mbi.RegionSize);
            if (re <= q) break;
            q = re;
            nr++;
        }
    }
    static uintptr_t vt_addrs[64];
    int vt_hits = 0;
    const uint64_t vt = base + 0x62efac0ULL;
    a = 0x10000;
    while (a < 0x7fffffffffffULL) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((LPCVOID)a, &mbi, sizeof mbi)) break;
        uintptr_t rs = (uintptr_t)mbi.BaseAddress, re = rs + mbi.RegionSize;
        if (rs >= 0x200000000ULL && mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
            (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) {
            for (uintptr_t p = (rs + 7) & ~(uintptr_t)7; p + 8 <= re; p += 8) {
                uint64_t v; memcpy(&v, (const void*)p, 8);
                if (v == vt && vt_hits < 40) {
                    vt_addrs[vt_hits++] = p;
                    uintptr_t obj = p;
                    uint32_t f3c, f40, f54, f58, f5c, f60, f64, f16c;
                    memcpy(&f3c, (void*)(obj + 0x3c), 4); memcpy(&f40, (void*)(obj + 0x40), 4);
                    memcpy(&f54, (void*)(obj + 0x54), 4); memcpy(&f58, (void*)(obj + 0x58), 4);
                    memcpy(&f5c, (void*)(obj + 0x5c), 4); memcpy(&f60, (void*)(obj + 0x60), 4);
                    memcpy(&f64, (void*)(obj + 0x64), 4); memcpy(&f16c, (void*)(obj + 0x16c), 4);
                    fprintf(stderr, "[vt] obj#%d @ %#llx csm=%u slices3=%u map=%u casc=%u rain=%u soft=%u u16=%u sm=%u\n",
                            vt_hits, (unsigned long long)obj, f3c, f40, f54, f58, f5c, f60, f64, f16c);
                }
            }
        }
        a = re;
    }
    fprintf(stderr, "[vt] total ShadowSettings vtable hits: %d\n", vt_hits);
    /* second pass over all readable memory: refs to each node (obj-0x28) or interior ptrs */
    int shown = 0;
    a = 0x10000;
    while (a < 0x7fffffffffffULL && shown < 260) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((LPCVOID)a, &mbi, sizeof mbi)) break;
        uintptr_t rs = (uintptr_t)mbi.BaseAddress, re = rs + mbi.RegionSize;
        if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
            (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) {
            for (uintptr_t p = (rs + 7) & ~(uintptr_t)7; p + 8 <= re; p += 8) {
                uint64_t v; memcpy(&v, (const void*)p, 8);
                for (int i = 0; i < vt_hits; i++) {
                    uint64_t node = (uint64_t)(vt_addrs[i] - 0x28);
                    if (v == node) {
                        int internal = 0;
                        for (int j = 0; j < vt_hits; j++) {
                            uint64_t n2 = (uint64_t)(vt_addrs[j] - 0x28);
                            if (p >= n2 && p < n2 + 0x20) { internal = 1; break; }
                        }
                        if (!internal) {
                            fprintf(stderr, "[extref] obj#%d node %#llx referenced from %#llx\n", i + 1,
                                    (unsigned long long)node, (unsigned long long)p);
                            uintptr_t lo2 = p >= 0x40 ? p - 0x40 : p;
                            for (uintptr_t z = lo2; z < p + 0x48; z += 8) {
                                uint64_t w; memcpy(&w, (const void*)z, 8);
                                fprintf(stderr, "[extowner] %#llx: %016llx\n", (unsigned long long)z, (unsigned long long)w);
                            }
                            shown++;
                        }
                    } else if (v > node + 0x28 && v < node + 0x28 + 0x198) {
                        fprintf(stderr, "[intref] obj#%d +%#llx referenced from %#llx\n", i + 1,
                                (unsigned long long)(v - (node + 0x28)), (unsigned long long)p);
                        shown++;
                    }
                }
                if (shown >= 260) break;
            }
        }
        a = re;
    }
}
static DWORD WINAPI host_tun_dump_thread(LPVOID p) {
    uint64_t base = (uint64_t)(uintptr_t)p;
    static const DWORD ts[] = { 2500, 5000, 10000, 18000, 28000 };
    DWORD prev = 0;
    for (unsigned i = 0; i < sizeof ts / sizeof ts[0]; i++) {
        Sleep(ts[i] - prev); prev = ts[i];
        char tag[32]; snprintf(tag, sizeof tag, "%lums", (unsigned long)ts[i]);
        tun_dump_once(base, tag);
        if (ts[i] == 2500) tun_scan_globals(base);
        else if (g_cand_snap_ok) {
            for (int k = 0; k < g_cand_n; k++) {
                uint8_t* q = (uint8_t*)g_cand_addr[k];
                for (int off = 0; off < 0x180; off += 4) {
                    uint32_t oldv, newv;
                    memcpy(&oldv, g_cand_snap[k] + off, 4);
                    memcpy(&newv, q + off, 4);
                    if (oldv != newv) {
                        fprintf(stderr, "[chg %s] cand#%d +%#x: %08x -> %08x\n", tag, k + 1, off, oldv, newv);
                        memcpy(g_cand_snap[k] + off, &newv, 4);
                    }
                }
            }
        }
    }
    return 0;
}

int main(int argc, char** argv) {
    const char* elf_path = NULL;
    const char* data_dir = NULL;
    uint64_t requested_base = 0;
    uint64_t trace_max = 200;
    uint64_t max_dispatch = 0;
    uint64_t max_ms = 0;
#ifdef WD2_HAVE_VK
    const char* render_dir = NULL;
    uint64_t render_every = 0;
#endif

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--trace") == 0) {
            g_trace_enabled = 1;
        } else if (strcmp(argv[i], "--threads") == 0) {
            g_threads_enabled = 1;
        } else if (strcmp(argv[i], "--base") == 0 && i + 1 < argc) {
            requested_base = strtoull(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--max-calls") == 0 && i + 1 < argc) {
            trace_max = strtoull(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--max-dispatch") == 0 && i + 1 < argc) {
            max_dispatch = strtoull(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--capture") == 0 && i + 2 < argc) {
            uint64_t flip = strtoull(argv[++i], NULL, 0);
            wd2_gnm_capture_frame(flip, argv[++i]);
#ifdef WD2_HAVE_VK
        } else if (strcmp(argv[i], "--render") == 0 && i + 2 < argc) {
            render_dir = argv[++i];
            render_every = strtoull(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--render-from") == 0 && i + 1 < argc) {
            char* colon;
            g_render_from = strtoull(argv[++i], &colon, 0);
            if (*colon == ':') g_render_draw_ms = strtoull(colon + 1, NULL, 0);
#endif
        } else if (strcmp(argv[i], "--press") == 0 && i + 1 < argc) {
            if (!wd2_pad_set_script(argv[++i])) {
                fprintf(stderr, "bad --press script: %s\n", argv[i]);
                return 2;
            }
        } else if (strcmp(argv[i], "--max-ms") == 0 && i + 1 < argc) {
            max_ms = strtoull(argv[++i], NULL, 0);
#ifdef WD2_HOST_WINDOWS
        } else if (strcmp(argv[i], "--game-args") == 0 && i + 1 < argc) {
            g_game_args = argv[++i];
        } else if (strcmp(argv[i], "--func-trace") == 0 && i + 1 < argc) {
            g_trace_path = argv[++i];
        } else if (strcmp(argv[i], "--sample-ms") == 0 && i + 1 < argc) {
            g_sample_ms = strtoull(argv[++i], NULL, 0);
#endif
        } else if (strcmp(argv[i], "--watch") == 0 && i + 1 < argc) {
            if (g_watch_count >= WD2_MAX_WATCH) {
                fprintf(stderr, "too many --watch addresses (max %d)\n", WD2_MAX_WATCH);
                return 2;
            }
            uint64_t va = strtoull(argv[++i], NULL, 0);
            /* Accept either a guest VA (0x2b68260) or a runtime address. */
            if ((va >> 32) == 0x2ULL) va &= 0xFFFFFFFFULL;
            g_watch_guest_va[g_watch_count++] = va;
        } else if (strcmp(argv[i], "--watch-dump") == 0) {
            g_watch_dump = 1;
        } else if (strcmp(argv[i], "--veh-dump") == 0 && i + 1 < argc) {
            if (g_veh_dump_count >= WD2_MAX_VEH_DUMP) {
                fprintf(stderr, "too many --veh-dump entries (max %d)\n", WD2_MAX_VEH_DUMP);
                return 2;
            }
            const char* expr = argv[++i];
            if (wd2_parse_dump_expr(expr, &g_veh_dumps[g_veh_dump_count]) != 0) {
                fprintf(stderr, "bad --veh-dump expression: %s\n", expr);
                return 2;
            }
            g_veh_dump_count++;
        } else if (!elf_path) {
            elf_path = argv[i];
        } else if (!data_dir) {
            data_dir = argv[i];
        } else {
            fprintf(stderr, "unexpected argument: %s\n", argv[i]);
            return 2;
        }
    }
    if (!elf_path) {
        fprintf(stderr,
                "usage: %s <eboot.elf> [data_orbis_dir] [--trace] [--max-calls N] [--base 0x...]\n"
                "       [--threads] [--max-dispatch N] [--capture FLIP FILE] [--render DIR EVERY] [--render-from FLIP[:MS]] [--max-ms N] [--press MS:HEXBUTTONS[:HOLD_MS],...] [--sample-ms N] [--func-trace FILE] [--watch VA] [--watch-dump] [--veh-dump EXPR]\n",
                argv[0]);
        return 2;
    }
#ifndef WD2_HOST_WINDOWS
    if (g_threads_enabled) {
        fprintf(stderr, "[host_runner] --threads is only supported on Windows/Cygwin hosts\n");
        return 2;
    }
#endif

    wd2_host_fs_base = host_get_fs_base();
    wd2_host_threads_init();
#ifdef WD2_HAVE_VK
    if (render_dir && !render_start(render_dir, render_every)) return 1;
#endif
#ifdef WD2_HOST_WINDOWS
    g_main_thread_id = GetCurrentThreadId();
    /* Assembly wrapper: switches to a host stack and restores host FS base. */
    extern LONG CALLBACK wd2_host_veh_entry(PEXCEPTION_POINTERS);
    AddVectoredExceptionHandler(1, (PVECTORED_EXCEPTION_HANDLER)wd2_host_veh_entry);
#endif

    Wd2RuntimeConfig cfg = {0};
    cfg.log_path = "wd2_host_runner_runtime.log";
    cfg.verbose = 1;
    if (data_dir) cfg.host_data_orbis_dir = data_dir;
    wd2_runtime_init(&cfg);
    if (data_dir) wd2_vfs_mount("/app0", data_dir);
    if (g_game_args[0] && !(CreateDirectoryA("wd2_userdata", NULL), wd2_vfs_set_command_line(g_game_args))) fprintf(stderr, "cannot write the game options\n");
    wd2_runtime_set_exit_hook(host_exit_hook);

    Wd2Image img;
    uint64_t base = 0;
#ifdef WD2_LIFTED_BOOT
    size_t image_room = 0;
    void* image_memory = wd2_lifted_memory(&image_room);
    if (!image_memory) return 1;
    if (requested_base) fprintf(stderr, "[host_runner] --base is ignored: lifted code brings its own image memory\n");
    if (!wd2_image_load_into(elf_path, image_memory, image_room, &img)) {
        fprintf(stderr, "failed to load ELF into 0x%zx bytes: %s\n", image_room, elf_path);
        return 1;
    }
    base = img.load_bias;
#else
    if (requested_base) {
        if (!wd2_image_load_bias(elf_path, requested_base, &img)) {
            fprintf(stderr, "failed to load ELF at requested base 0x%" PRIx64 ": %s\n",
                    requested_base, elf_path);
            return 1;
        }
        base = requested_base;
    } else {
        base = try_load_image(elf_path, &img);
        if (!base) {
            fprintf(stderr, "failed to load ELF with a native load bias: %s\n", elf_path);
            return 1;
        }
    }
#endif
    g_guest_base = base;
    g_guest_span = img.image_span;
    if (getenv("WD2_DUMP_TUN")) CreateThread(NULL, 0, host_tun_dump_thread, (LPVOID)(uintptr_t)base, 0, NULL);
    wd2_host_threads_set_code_range(base, base + 0x50C2000ULL); /* text segment of this eboot */

    if (!wd2_image_bind_imports(&img)) {
        fprintf(stderr, "failed to bind imports\n");
        return 1;
    }
    if (!wd2_image_apply_relocations(&img)) {
        fprintf(stderr, "failed to apply relocations\n");
        return 1;
    }

    Wd2ImportDispatcher dispatcher;
    if (!wd2_dispatcher_init(&dispatcher, &img)) {
        fprintf(stderr, "failed to init dispatcher\n");
        return 1;
    }
    wd2_dispatcher_set_logger(&dispatcher, host_dispatch_log, NULL);
    g_veh_dispatcher = &dispatcher;
    g_dispatcher = &dispatcher;
    g_image = &img;
    unsigned sims = wd2_register_runtime_shims(&dispatcher);

    wd2_native_bridge_init(&dispatcher);
    wd2_libc_set_guest_call2(wd2_native_guest_call2);
    wd2_libc_data_set_guest_call2(wd2_native_guest_call2);
    if (g_threads_enabled) {
        unsigned tsims = wd2_host_register_thread_shims(&dispatcher);
        tsims += wd2_host_register_fiber_shims(&dispatcher);
        fprintf(stderr, "[host_runner] --threads: %u thread/sync shim bindings\n", tsims);
    }
    host_load_pt_tls(elf_path);
    if (g_tls_filesz) {
        wd2_host_threads_set_tls_template(g_tls_template, g_tls_filesz, g_tls_memsz, g_tls_align);
    }
    wd2_shim_set_retaddr_provider(host_last_retaddr);
    wd2_native_bridge_set_host_fs_base(wd2_host_fs_base);
    wd2_native_bridge_set_trace(g_trace_enabled, trace_max);
    if (max_dispatch) wd2_native_bridge_set_dispatch_limit(max_dispatch, host_dispatch_limit_hit);
    if (!wd2_native_install_stubs(img.symbol_count)) {
        fprintf(stderr, "failed to install native import stubs\n");
        return 1;
    }

#ifdef WD2_HOST_WINDOWS
    if (g_trace_path && !func_trace_start(&img, base)) return 1;
#endif
#ifdef WD2_LIFTED_BOOT
    if (!wd2_lifted_init(base, &img)) return 1;
#endif

    const size_t stack_size = 8u * 1024u * 1024u;
    uint64_t stack_base = host_alloc_stack(stack_size);
    uint64_t tls_base = host_alloc_tls(0x10000);
    if (!stack_base || !tls_base) {
        fprintf(stderr, "failed to allocate guest stack/TLS\n");
        return 1;
    }
    host_apply_tls_template(tls_base);
    wd2_guest_tls_base = tls_base;
    wd2_native_bridge_set_guest_fs_base(tls_base);
    wd2_host_threads_set_main(stack_base, (uint64_t)stack_size, tls_base);
    fprintf(stderr, "[host_runner] host_fs_base=0x%" PRIx64 " guest_fs_base=0x%" PRIx64 "\n",
            wd2_host_fs_base, tls_base);
    /* Leave 4 KiB of mapped headroom above the initial stack top because the
     * import trampoline snapshots stack argument slots from [rsp+8..]. */
    uint64_t stack_top = (stack_base + stack_size - 0x1000) & ~0xFULL;
    uint64_t arg_block = wd2_host_build_args(stack_top, "eboot.bin", "");

    uint64_t entry = base + img.entry_va;
    printf("[host_runner] image base=0x%" PRIx64 " span=0x%" PRIx64 " entry=0x%" PRIx64
           " (%" PRIu64 " shim bindings)\n",
           base, (uint64_t)img.image_span, entry, (uint64_t)sims);
    printf("[host_runner] calling guest entry with arg block 0x%" PRIx64 ", stack top 0x%" PRIx64
           ", fs base 0x%" PRIx64 "\n",
           arg_block, stack_top, tls_base);
    fflush(stdout);

    int64_t entry_ret = 0;
    if (!host_install_watchpoints(base)) return 1;
    g_mt_runtime = g_threads_enabled;
#ifdef WD2_HOST_WINDOWS
    if (max_ms) CreateThread(NULL, 0, host_watchdog, (LPVOID)(uintptr_t)max_ms, 0, NULL);
#endif
    if (setjmp(g_exit_jmp) == 0) {
        host_set_fs_base(tls_base);
        entry_ret = wd2_guest_enter(entry, arg_block, 0, stack_top);
        host_set_fs_base(wd2_host_fs_base);
        printf("[host_runner] guest entry returned %" PRId64 " (0x%" PRIx64 ")\n",
               entry_ret, (uint64_t)entry_ret);
    } else {
        printf("[host_runner] guest %s with code %d\n",
               g_exit_aborted ? "aborted" : "exited", g_exit_code);
    }
    host_set_fs_base(wd2_host_fs_base);

    if (g_mt_runtime) {
#ifdef WD2_HOST_WINDOWS
        host_dump_stats("import calls");
        wd2_host_threads_dump();
        fflush(stdout);
        fflush(stderr);
        /* Worker threads may still be running; do not tear down the image,
         * dispatcher or runtime underneath them. */
        DWORD rc = (DWORD)(g_exit_hit ? (g_exit_aborted ? 1 : (g_exit_code & 0xff))
                                      : (entry_ret == 0 ? 0 : 1));
        TerminateProcess(GetCurrentProcess(), rc);
        ExitProcess(rc);
#endif
    }
    host_dump_stats("import calls");

    wd2_dispatcher_shutdown(&dispatcher);
    wd2_image_free(&img);
    wd2_runtime_shutdown();

    if (g_exit_hit) return g_exit_aborted ? 1 : (g_exit_code & 0xff);
    return entry_ret == 0 ? 0 : 1;
}
