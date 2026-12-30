#pragma once
#include "import_dispatch.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * x86-64 native host bridge.
 *
 * An x86-64 host can execute the mapped, relocated PS4 code directly (same
 * instruction set). Synthetic import stubs live at WD2_IMPORT_STUB_BASE and
 * jump to a snapshot trampoline that converts the SysV guest call into a
 * Wd2ImportCall for the regular dispatcher. This is only a development /
 * tracing backend for PCs: Switch/AArch64 needs the static recompiler.
 */

typedef struct Wd2NativeRegs {
    uint64_t rdi;
    uint64_t rsi;
    uint64_t rdx;
    uint64_t rcx;
    uint64_t r8;
    uint64_t r9;
    uint64_t rax;        /* guest RAX at entry (AL = vector arg count for varargs) */
    uint64_t retaddr;    /* guest return address on the stack */
    uint64_t stack_args[8]; /* guest stack arguments: [rsp+8], [rsp+16], ... */
    uint8_t xmm[8][16];  /* packed XMM0-7; handlers may overwrite xmm[0] for float returns */
    uint32_t sym_index;
    uint32_t reserved;
    uint64_t rbp;        /* guest RBP at the import call site */
    uint64_t rsp;        /* guest RSP at stub entry (points at retaddr) */
} Wd2NativeRegs;

/* Ring buffer of the most recent import dispatches, for crash reports. */
#define WD2_RECENT_DISPATCH_MAX 64
typedef struct Wd2RecentDispatch {
    uint64_t seq;         /* 1-based dispatch number; 0 = empty slot */
    uint32_t sym_index;
    uint32_t pad;
    uint64_t retaddr;
    uint64_t rax;
    uint64_t args[4];
    uint64_t xmm0_lo;
} Wd2RecentDispatch;
extern Wd2RecentDispatch wd2_recent_dispatches[WD2_RECENT_DISPATCH_MAX];
extern volatile uint64_t wd2_recent_dispatch_seq;

/* Attaches the dispatcher used by wd2_native_dispatch(). */
void wd2_native_bridge_init(Wd2ImportDispatcher* dispatcher);

/*
 * Host FS base (TEB/TLS) used by the C runtime. Guest code runs with a
 * separate FS base for its stack canary/TLS; the native bridge switches back
 * to this value before calling any host C code and restores the guest FS base
 * before returning to guest code.
 */
void wd2_native_bridge_set_host_fs_base(uint64_t host_fs_base);
void wd2_native_bridge_set_guest_fs_base(uint64_t guest_fs_base);

/*
 * Per-thread guest FS base (thread-local on Windows). Returns the expected
 * guest FS base for the calling thread, or the last globally set value when
 * the caller has none. Used by the VEH and by the dispatch FS restore path.
 */
uint64_t wd2_native_bridge_current_guest_fs(void);

/* Logs each dispatched import call (up to max_calls lines; 0 = unlimited). */
void wd2_native_bridge_set_trace(int enabled, uint64_t max_calls);

/* Optional per-thread diagnostics hook invoked before each import call. */
typedef void (*Wd2NativeCallHook)(uint32_t sym_index, const char* name,
                                  uint64_t retaddr, const uint64_t args[4],
                                  uint64_t rbp, uint64_t rsp);
void wd2_native_bridge_set_call_hook(Wd2NativeCallHook hook);

/*
 * Stops tracing runs stuck in a spin loop: once the total number of
 * dispatched import calls reaches limit, on_limit() is invoked (from inside
 * the host-side dispatch context, with the host FS base active) and is
 * expected to not return (e.g. request a runtime exit). limit 0 disables.
 */
void wd2_native_bridge_set_dispatch_limit(uint64_t limit, void (*on_limit)(void));
uint64_t wd2_native_bridge_dispatch_count(void);

/* Calls guest fn(a, b) from inside an import handler (e.g. qsort comparators). */
uint64_t wd2_native_guest_call2(uint64_t fn, uint64_t a, uint64_t b);

/* C entry called from the trampoline. Returns value placed in guest RAX. */
int64_t wd2_native_dispatch(uint32_t sym_index, Wd2NativeRegs* regs);

/*
 * Reserves the synthetic stub page (WD2_IMPORT_STUB_BASE), copies the common
 * trampoline there and fills one 16-byte stub per symbol index.
 */
bool wd2_native_install_stubs(uint32_t symbol_count);

/* Switches to guest_stack_top and calls entry(arg0, arg1) with SysV ABI. */
int64_t wd2_native_call_entry(uint64_t entry, uint64_t arg0, uint64_t arg1,
                              uint64_t guest_stack_top);

/*
 * Every host -> guest call goes through wd2_guest_enter(). By default it is
 * wd2_native_call_entry(); a build with lifted code installs its own hook. The
 * hook runs on the host stack and only uses guest_stack_top as guest memory.
 */
typedef int64_t (*Wd2GuestEnterHook)(uint64_t entry, uint64_t arg0, uint64_t arg1,
                                     uint64_t guest_stack_top);
void wd2_guest_set_enter_hook(Wd2GuestEnterHook hook);
bool wd2_guest_is_lifted(void);
int64_t wd2_guest_enter(uint64_t entry, uint64_t arg0, uint64_t arg1, uint64_t guest_stack_top);

/* Entry for wd2_native_call_entry(): arg0 -> uint64_t { fn, a0, a1, a2, a3 }. */
void wd2_native_call4_thunk(void);

#ifdef __cplusplus
}
#endif
