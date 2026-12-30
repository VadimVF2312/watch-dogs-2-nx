#pragma once
#include "loader.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Import dispatcher prototype.
 *
 * The loader binds every SCE import to a synthetic stub address
 * (WD2_IMPORT_STUB_BASE + symbol_index * 16). A recompiled AArch64 thunk can
 * route calls at those addresses here. The dispatcher resolves the stub back
 * to the Wd2ImportSymbol (NID, import library, category, resolved human name),
 * invokes a registered handler, or logs an unhandled import and returns a
 * placeholder value.
 *
 * This is plumbing for the runtime shims, not an implementation of Orbis.
 */

typedef enum Wd2ImportCategory {
    WD2_IMPORT_CAT_KERNEL = 0,
    WD2_IMPORT_CAT_LIBC,
    WD2_IMPORT_CAT_FILESYSTEM,
    WD2_IMPORT_CAT_SYSTEM,
    WD2_IMPORT_CAT_TIME,
    WD2_IMPORT_CAT_CONTENT,
    WD2_IMPORT_CAT_INPUT,
    WD2_IMPORT_CAT_AUDIO,
    WD2_IMPORT_CAT_SAVE,
    WD2_IMPORT_CAT_GRAPHICS,
    WD2_IMPORT_CAT_UI_DIALOG,
    WD2_IMPORT_CAT_NETWORK_NP,
    WD2_IMPORT_CAT_MISC,
    WD2_IMPORT_CAT_COUNT
} Wd2ImportCategory;

typedef struct Wd2ImportCall {
    const Wd2ImportSymbol* symbol;
    const char* name;       /* resolved human name, or NULL */
    uint64_t stub_addr;
    const uint64_t* args;   /* integer/pointer args: rdi,rsi,rdx,rcx,r8,r9,stack0.. */
    uint32_t argc;
    /*
     * Optional vector register state (SysV XMM0-7, 16 bytes each = 16 qwords,
     * low qword first). NULL when the caller has no vector context (e.g. the
     * AArch64/Switch trampoline until it forwards FP registers).
     * xmm0_out, when non-NULL, points to 2 qwords used as the XMM0 result.
     */
    const uint64_t* xmm;
    uint64_t* xmm0_out;
    /* Guest stack argument area (7th integer argument onwards), for variadic
     * calls longer than args[]. NULL when the backend does not provide it. */
    const uint64_t* stack;
} Wd2ImportCall;

typedef int64_t (*Wd2ImportHandler)(Wd2ImportCall* call, void* user_data);
typedef void (*Wd2ImportLogFn)(void* user_data, const char* message);

typedef struct Wd2ImportBinding {
    uint64_t stub_addr;
    uint32_t symbol_index;
    Wd2ImportCategory category;
    Wd2ImportHandler handler;
    void* user_data;
    uint64_t call_count;
    uint32_t unhandled_log_count;
    bool has_plt_slot;
} Wd2ImportBinding;

typedef struct Wd2ImportDispatcher {
    const Wd2Image* image;
    Wd2ImportBinding* bindings; /* one per image symbol */
    uint32_t binding_count;
    uint32_t plt_binding_count;
    uint32_t resolved_plt_count;
    uint64_t category_slots[WD2_IMPORT_CAT_COUNT];
    uint64_t category_resolved[WD2_IMPORT_CAT_COUNT];
    uint64_t handled_calls;
    uint64_t unhandled_calls;
    uint64_t invalid_stub_calls;
    Wd2ImportLogFn log_fn;
    void* log_user_data;
} Wd2ImportDispatcher;

const char* wd2_import_category_name(Wd2ImportCategory category);
Wd2ImportCategory wd2_import_category_parse(const char* name);

/* Builds a dispatcher over all symbols in a loaded/bound image. */
bool wd2_dispatcher_init(Wd2ImportDispatcher* dispatcher, const Wd2Image* image);
void wd2_dispatcher_shutdown(Wd2ImportDispatcher* dispatcher);

void wd2_dispatcher_set_logger(Wd2ImportDispatcher* dispatcher,
                               Wd2ImportLogFn log_fn, void* user_data);

Wd2ImportBinding* wd2_dispatcher_find_by_stub(Wd2ImportDispatcher* dispatcher,
                                              uint64_t stub_addr);
Wd2ImportBinding* wd2_dispatcher_find_by_name(Wd2ImportDispatcher* dispatcher,
                                              const char* resolved_name);

bool wd2_dispatcher_register_stub(Wd2ImportDispatcher* dispatcher, uint64_t stub_addr,
                                  Wd2ImportHandler handler, void* user_data);
/* Attaches the same handler to every binding whose resolved name matches.
 * Returns the number of bindings updated (normally 1). */
unsigned wd2_dispatcher_register_name(Wd2ImportDispatcher* dispatcher, const char* resolved_name,
                                      Wd2ImportHandler handler, void* user_data);
/* Same, keyed by Orbis NID (for imports not yet in the NID name database). */
unsigned wd2_dispatcher_register_nid(Wd2ImportDispatcher* dispatcher, const char* nid,
                                     Wd2ImportHandler handler, void* user_data);

/*
 * Dispatches a call that arrived at stub_addr with up to 8 integer arguments.
 * If a handler is registered it is called and *handled is set to true.
 * Otherwise the call is logged (when a logger is set), *handled is false and
 * the placeholder result is 0. Binding call_count is incremented either way.
 */
int64_t wd2_dispatcher_invoke(Wd2ImportDispatcher* dispatcher, uint64_t stub_addr,
                              const uint64_t* args, uint32_t argc, bool* handled);

/* Variant that also forwards SysV XMM0-7 and receives an XMM0 result. */
int64_t wd2_dispatcher_invoke_vec(Wd2ImportDispatcher* dispatcher, uint64_t stub_addr,
                                  const uint64_t* args, uint32_t argc,
                                  const uint64_t* xmm, uint64_t* xmm0_out,
                                  const uint64_t* stack, bool* handled);

#ifdef __cplusplus
}
#endif
