#include "import_dispatch.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* const kCategoryNames[WD2_IMPORT_CAT_COUNT] = {
    "kernel", "libc", "filesystem", "system", "time", "content", "input",
    "audio", "save", "graphics", "ui_dialog", "network_np", "misc",
};

const char* wd2_import_category_name(Wd2ImportCategory category) {
    if ((unsigned)category >= WD2_IMPORT_CAT_COUNT) return "misc";
    return kCategoryNames[category];
}

Wd2ImportCategory wd2_import_category_parse(const char* name) {
    if (!name) return WD2_IMPORT_CAT_MISC;
    for (unsigned i = 0; i < (unsigned)WD2_IMPORT_CAT_COUNT; i++) {
        if (strcmp(name, kCategoryNames[i]) == 0) return (Wd2ImportCategory)i;
    }
    return WD2_IMPORT_CAT_MISC;
}

static Wd2ImportBinding* find_by_stub_internal(Wd2ImportDispatcher* d, uint64_t stub_addr) {
    if (!d || !d->bindings || stub_addr < WD2_IMPORT_STUB_BASE) return NULL;
    uint64_t delta = stub_addr - WD2_IMPORT_STUB_BASE;
    if (delta % WD2_IMPORT_STUB_STRIDE != 0) return NULL;
    uint64_t idx = delta / WD2_IMPORT_STUB_STRIDE;
    if (idx >= d->binding_count) return NULL;
    if (d->bindings[idx].stub_addr != stub_addr) return NULL;
    return &d->bindings[idx];
}

bool wd2_dispatcher_init(Wd2ImportDispatcher* d, const Wd2Image* image) {
    if (!d) return false;
    memset(d, 0, sizeof(*d));
    if (!image || !image->symbols || image->symbol_count == 0) return false;

    d->bindings = (Wd2ImportBinding*)calloc(image->symbol_count, sizeof(Wd2ImportBinding));
    if (!d->bindings) return false;
    d->image = image;
    d->binding_count = image->symbol_count;

    for (uint32_t i = 0; i < image->symbol_count; i++) {
        const Wd2ImportSymbol* sym = &image->symbols[i];
        Wd2ImportBinding* b = &d->bindings[i];
        b->stub_addr = sym->stub_addr;
        b->symbol_index = i;
        b->category = wd2_import_category_parse(sym->category);
        b->has_plt_slot = sym->plt_refs > 0;
        if (b->has_plt_slot) {
            d->plt_binding_count++;
            d->category_slots[b->category]++;
            if (sym->resolved_name) {
                d->resolved_plt_count++;
                d->category_resolved[b->category]++;
            }
        }
    }
    return true;
}

void wd2_dispatcher_shutdown(Wd2ImportDispatcher* d) {
    if (!d) return;
    free(d->bindings);
    memset(d, 0, sizeof(*d));
}

void wd2_dispatcher_set_logger(Wd2ImportDispatcher* d, Wd2ImportLogFn log_fn, void* user_data) {
    if (!d) return;
    d->log_fn = log_fn;
    d->log_user_data = user_data;
}

Wd2ImportBinding* wd2_dispatcher_find_by_stub(Wd2ImportDispatcher* d, uint64_t stub_addr) {
    return find_by_stub_internal(d, stub_addr);
}

Wd2ImportBinding* wd2_dispatcher_find_by_name(Wd2ImportDispatcher* d, const char* resolved_name) {
    if (!d || !d->bindings || !resolved_name) return NULL;
    for (uint32_t i = 0; i < d->binding_count; i++) {
        const Wd2ImportSymbol* sym = &d->image->symbols[i];
        if (sym->resolved_name && strcmp(sym->resolved_name, resolved_name) == 0) {
            return &d->bindings[i];
        }
    }
    return NULL;
}

bool wd2_dispatcher_register_stub(Wd2ImportDispatcher* d, uint64_t stub_addr,
                                  Wd2ImportHandler handler, void* user_data) {
    if (!handler) return false;
    Wd2ImportBinding* b = find_by_stub_internal(d, stub_addr);
    if (!b) return false;
    b->handler = handler;
    b->user_data = user_data;
    return true;
}

unsigned wd2_dispatcher_register_name(Wd2ImportDispatcher* d, const char* resolved_name,
                                      Wd2ImportHandler handler, void* user_data) {
    if (!d || !d->bindings || !resolved_name || !handler) return 0;
    unsigned count = 0;
    for (uint32_t i = 0; i < d->binding_count; i++) {
        const Wd2ImportSymbol* sym = &d->image->symbols[i];
        if (sym->resolved_name && strcmp(sym->resolved_name, resolved_name) == 0) {
            d->bindings[i].handler = handler;
            d->bindings[i].user_data = user_data;
            count++;
        }
    }
    return count;
}

unsigned wd2_dispatcher_register_nid(Wd2ImportDispatcher* d, const char* nid,
                                     Wd2ImportHandler handler, void* user_data) {
    if (!d || !d->bindings || !nid || !handler) return 0;
    unsigned count = 0;
    for (uint32_t i = 0; i < d->binding_count; i++) {
        const Wd2ImportSymbol* sym = &d->image->symbols[i];
        if (sym->nid[0] && strcmp(sym->nid, nid) == 0) {
            d->bindings[i].handler = handler;
            d->bindings[i].user_data = user_data;
            count++;
        }
    }
    return count;
}

int64_t wd2_dispatcher_invoke_vec(Wd2ImportDispatcher* d, uint64_t stub_addr,
                                  const uint64_t* args, uint32_t argc,
                                  const uint64_t* xmm, uint64_t* xmm0_out,
                                  const uint64_t* stack, bool* handled) {
    if (handled) *handled = false;
    Wd2ImportBinding* b = find_by_stub_internal(d, stub_addr);
    if (!b) {
        if (d) __atomic_fetch_add(&d->invalid_stub_calls, 1, __ATOMIC_RELAXED);
        if (d && d->log_fn) {
            char msg[128];
            snprintf(msg, sizeof(msg), "invalid import stub address 0x%llx",
                     (unsigned long long)stub_addr);
            d->log_fn(d->log_user_data, msg);
        }
        return 0;
    }

    const Wd2ImportSymbol* sym = &d->image->symbols[b->symbol_index];
    __atomic_fetch_add(&b->call_count, 1, __ATOMIC_RELAXED);
    Wd2ImportCall call;
    call.symbol = sym;
    call.name = sym->resolved_name;
    call.stub_addr = stub_addr;
    call.args = args;
    call.argc = argc;
    call.xmm = xmm;
    call.xmm0_out = xmm0_out;
    call.stack = stack;

    if (b->handler) {
        __atomic_fetch_add(&d->handled_calls, 1, __ATOMIC_RELAXED);
        if (handled) *handled = true;
        return b->handler(&call, b->user_data);
    }

    __atomic_fetch_add(&d->unhandled_calls, 1, __ATOMIC_RELAXED);
    if (d->log_fn) {
        /* Unhandled placeholders can be hit millions of times by spin loops;
         * report the first few occurrences per stub to keep logs bounded. */
        enum { WD2_UNHANDLED_LOG_LIMIT = 4 };
        uint32_t seen = __atomic_fetch_add(&b->unhandled_log_count, 1, __ATOMIC_RELAXED);
        if (seen < WD2_UNHANDLED_LOG_LIMIT) {
            char msg[256];
            if (seen == WD2_UNHANDLED_LOG_LIMIT - 1) {
                snprintf(msg, sizeof(msg),
                         "unhandled import stub=0x%llx module=%s category=%s nid=%s name=%s "
                         "argc=%u (last notice for this stub; further calls suppressed)",
                         (unsigned long long)stub_addr,
                         sym->import_lib_name,
                         wd2_import_category_name(b->category),
                         sym->nid,
                         sym->resolved_name ? sym->resolved_name : "(unresolved)",
                         (unsigned)argc);
            } else {
                snprintf(msg, sizeof(msg),
                         "unhandled import stub=0x%llx module=%s category=%s nid=%s name=%s argc=%u",
                         (unsigned long long)stub_addr,
                         sym->import_lib_name,
                         wd2_import_category_name(b->category),
                         sym->nid,
                         sym->resolved_name ? sym->resolved_name : "(unresolved)",
                         (unsigned)argc);
            }
            d->log_fn(d->log_user_data, msg);
        }
    }
    /* Placeholder only; real shims must register per-NID handlers. */
    return 0;
}

int64_t wd2_dispatcher_invoke(Wd2ImportDispatcher* d, uint64_t stub_addr,
                              const uint64_t* args, uint32_t argc, bool* handled) {
    return wd2_dispatcher_invoke_vec(d, stub_addr, args, argc, NULL, NULL, NULL, handled);
}
