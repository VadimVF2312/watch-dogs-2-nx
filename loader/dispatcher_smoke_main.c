#include "loader.h"
#include "import_dispatch.h"
#include "wd2_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Host-side smoke test for loader + import dispatcher plumbing.
 * It does NOT execute any PS4/x86-64 guest code. It verifies:
 *   - SCE tables parse; all RELA/JMPREL relocations apply;
 *   - all JMPREL slots in mapped memory point at their synthetic stub;
 *   - the dispatcher maps stub addresses back to symbols;
 *   - registered handlers are invoked with arguments and return values;
 *   - unknown imports and invalid stub addresses are logged and counted.
 */

static int g_failures = 0;
static int g_checks = 0;

static void check_impl(int ok, const char* what) {
    g_checks++;
    if (ok) {
        printf("  PASS  %s\n", what);
    } else {
        g_failures++;
        printf("  FAIL  %s\n", what);
    }
}

#define CHECK(cond, what) check_impl((cond) ? 1 : 0, what)

typedef struct LogCapture {
    unsigned messages;
    char last[512];
} LogCapture;

static void capture_log(void* user_data, const char* message) {
    LogCapture* cap = (LogCapture*)user_data;
    if (!cap) return;
    cap->messages++;
    snprintf(cap->last, sizeof(cap->last), "%s", message ? message : "");
}

static int64_t stub_strlen(Wd2ImportCall* call, void* user_data) {
    (void)user_data;
    if (!call || call->argc < 1) return -1;
    return (int64_t)strlen((const char*)(uintptr_t)call->args[0]);
}

static int64_t stub_memcpy(Wd2ImportCall* call, void* user_data) {
    (void)user_data;
    if (!call || call->argc < 3) return 0;
    void* dst = (void*)(uintptr_t)call->args[0];
    const void* src = (const void*)(uintptr_t)call->args[1];
    size_t n = (size_t)call->args[2];
    memcpy(dst, src, n);
    return (int64_t)(uintptr_t)dst;
}

static int64_t stub_get_process_time(Wd2ImportCall* call, void* user_data) {
    (void)call;
    (void)user_data;
    return (int64_t)0x1122334455667788LL;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <path-to-eboot.elf> [data_orbis_dir]\n", argv[0]);
        return 2;
    }
    Wd2RuntimeConfig cfg = {0};
    cfg.log_path = "wd2_smoke.log";
    if (argc >= 3) cfg.host_data_orbis_dir = argv[2];
    wd2_runtime_init(&cfg);

    Wd2Image img;
    if (!wd2_image_load(argv[1], &img)) {
        fprintf(stderr, "failed to load %s\n", argv[1]);
        wd2_runtime_shutdown();
        return 1;
    }
    CHECK(wd2_image_bind_imports(&img), "bind SCE imports");
    CHECK(wd2_image_apply_relocations(&img), "apply RELA relocations");
    CHECK(img.reloc_relative_applied == 518658ULL, "518,658 R_X86_64_RELATIVE relocations applied");
    CHECK(img.reloc_import_applied == 6721ULL, "6,721 symbolic import relocations applied");
    CHECK(img.reloc_unhandled == 0ULL, "no unhandled/out-of-range relocations");
    CHECK(img.import_slot_count == 790u, "790 JMPREL slots bound");
    CHECK(img.symbol_count == 813u, "813 SCE symbols parsed");

    Wd2ImportDispatcher dispatcher;
    CHECK(wd2_dispatcher_init(&dispatcher, &img), "initialize import dispatcher");
    CHECK(dispatcher.binding_count == 813u, "dispatcher has one binding per symbol");
    CHECK(dispatcher.plt_binding_count == 790u, "dispatcher covers all 790 PLT symbols");
    unsigned expected_resolved = 0;
    for (uint32_t i = 0; i < img.symbol_count; i++) {
        if (img.symbols[i].plt_refs > 0 && img.symbols[i].resolved_name) expected_resolved++;
    }
    CHECK(dispatcher.resolved_plt_count == expected_resolved,
          "dispatcher resolved-name count matches parsed table");
    printf("  INFO  %u/%u PLT symbols have resolved human names\n",
           dispatcher.resolved_plt_count, dispatcher.plt_binding_count);

    unsigned bound = 0;
    bound += wd2_dispatcher_register_name(&dispatcher, "strlen", stub_strlen, NULL);
    bound += wd2_dispatcher_register_name(&dispatcher, "memcpy", stub_memcpy, NULL);
    bound += wd2_dispatcher_register_name(&dispatcher, "sceKernelGetProcessTime",
                                          stub_get_process_time, NULL);
    CHECK(bound >= 3u, "registered handlers for strlen/memcpy/sceKernelGetProcessTime");
    Wd2ImportBinding* strlen_b = wd2_dispatcher_find_by_name(&dispatcher, "strlen");
    Wd2ImportBinding* memcpy_b = wd2_dispatcher_find_by_name(&dispatcher, "memcpy");
    Wd2ImportBinding* time_b = wd2_dispatcher_find_by_name(&dispatcher, "sceKernelGetProcessTime");
    CHECK(strlen_b && memcpy_b && time_b, "find handlers by resolved name");
    CHECK(strlen_b && strlen_b->category == WD2_IMPORT_CAT_LIBC, "strlen categorized as libc");
    CHECK(time_b && time_b->category == WD2_IMPORT_CAT_KERNEL,
          "sceKernelGetProcessTime categorized as kernel");

    bool handled = false;
    const char* sample = "watch_dogs_2";
    uint64_t args[8] = {0};
    args[0] = (uint64_t)(uintptr_t)sample;
    int64_t r = strlen_b ? wd2_dispatcher_invoke(&dispatcher, strlen_b->stub_addr, args, 1, &handled) : -1;
    CHECK(handled && r == (int64_t)strlen(sample), "dispatch strlen via synthetic stub");
    CHECK(strlen_b && strlen_b->call_count == 1u, "strlen binding call_count incremented");

    char dst[16] = {0};
    const char* src = "WD2";
    args[0] = (uint64_t)(uintptr_t)dst;
    args[1] = (uint64_t)(uintptr_t)src;
    args[2] = 4;
    handled = false;
    r = memcpy_b ? wd2_dispatcher_invoke(&dispatcher, memcpy_b->stub_addr, args, 3, &handled) : 0;
    CHECK(handled && r == (int64_t)(uintptr_t)dst && strcmp(dst, "WD2") == 0,
          "dispatch memcpy via synthetic stub and copy bytes");

    handled = false;
    r = time_b ? wd2_dispatcher_invoke(&dispatcher, time_b->stub_addr, NULL, 0, &handled) : 0;
    CHECK(handled && r == (int64_t)0x1122334455667788LL,
          "dispatch sceKernelGetProcessTime via synthetic stub");

    /* Every JMPREL slot must point at its stub and resolve in the dispatcher. */
    unsigned slot_failures = 0;
    for (uint32_t i = 0; i < img.import_slot_count; i++) {
        const Wd2ImportSlot* sl = &img.import_slots[i];
        uint64_t in_mem = 0;
        if ((uint64_t)sl->slot_va + 8 > (uint64_t)img.mapped_size) {
            slot_failures++;
            continue;
        }
        memcpy(&in_mem, img.mapped + (size_t)sl->slot_va, 8);
        Wd2ImportBinding* b = wd2_dispatcher_find_by_stub(&dispatcher, sl->stub_addr);
        if (in_mem != sl->stub_addr || !b || b->symbol_index != sl->sym_index) slot_failures++;
    }
    CHECK(slot_failures == 0u, "all 790 mapped JMPREL slots match their dispatcher binding");

    /* Unknown import: falls back, logs, counts call, returns placeholder 0. */
    Wd2ImportBinding* unknown = NULL;
    for (uint32_t i = 0; i < dispatcher.binding_count; i++) {
        Wd2ImportBinding* b = &dispatcher.bindings[i];
        if (b->has_plt_slot && img.symbols[b->symbol_index].resolved_name == NULL) {
            unknown = b;
            break;
        }
    }
    LogCapture cap = {0};
    wd2_dispatcher_set_logger(&dispatcher, capture_log, &cap);
    CHECK(unknown != NULL, "found an unresolved PLT import for fallback test");
    handled = true;
    args[0] = 0x1234;
    r = unknown ? wd2_dispatcher_invoke(&dispatcher, unknown->stub_addr, args, 1, &handled) : 0;
    CHECK(!handled && r == 0 && dispatcher.unhandled_calls == 1u,
          "unknown import uses logged placeholder fallback");
    CHECK(unknown && unknown->call_count == 1u, "unknown import call_count incremented");
    CHECK(cap.messages == 1u && strstr(cap.last, "unhandled import") != NULL,
          "unknown import produced structured log line");
    if (unknown) {
        printf("  INFO  fallback log: %s\n", cap.last);
    }

    handled = true;
    unsigned before_logs = cap.messages;
    r = wd2_dispatcher_invoke(&dispatcher, 0xdeadbeefULL, NULL, 0, &handled);
    CHECK(!handled && r == 0 && dispatcher.invalid_stub_calls == 1u,
          "invalid stub address rejected and counted");
    CHECK(cap.messages == before_logs + 1u && strstr(cap.last, "invalid import stub") != NULL,
          "invalid stub address logged");
    CHECK(wd2_dispatcher_find_by_stub(&dispatcher, WD2_IMPORT_STUB_BASE + 1u) == NULL,
          "misaligned stub address rejected by lookup");

    printf("\n%s: %d checks, %d failed\n", g_failures ? "FAILED" : "PASSED", g_checks, g_failures);

    wd2_dispatcher_shutdown(&dispatcher);
    wd2_image_free(&img);
    wd2_runtime_shutdown();
    return g_failures ? 1 : 0;
}
