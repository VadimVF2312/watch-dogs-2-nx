#include "loader.h"
#include "import_dispatch.h"
#include "wd2_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* seg_name(uint32_t type) {
    switch (type) {
        case 1: return "PT_LOAD";
        case 2: return "PT_DYNAMIC";
        case 3: return "PT_INTERP";
        case 7: return "PT_TLS";
        case 0x61000000: return "PT_SCE_DYNLIBDATA";
        case 0x61000001: return "PT_SCE_PROCPARAM";
        case 0x61000010: return "PT_SCE_RELRO";
        case 0x6474E550: return "PT_GNU_EH_FRAME";
        case 0x6FFFFF00: return "PT_SCE_VERSION";
        case 0x6FFFFF01: return "PT_SCE_COMMENT";
        default: return "UNKNOWN";
    }
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <path-to-eboot.elf> [data_orbis_dir]\n", argv[0]);
        return 2;
    }

    Wd2RuntimeConfig cfg = {0};
    cfg.log_path = "wd2_runtime.log";
    cfg.verbose = 1;
    if (argc >= 3) cfg.host_data_orbis_dir = argv[2];
    wd2_runtime_init(&cfg);
    if (cfg.host_data_orbis_dir) {
        wd2_vfs_mount("/app0", cfg.host_data_orbis_dir);
    }

    Wd2Image img;
    if (!wd2_image_load(argv[1], &img)) {
        fprintf(stderr, "failed to load ELF: %s\n", argv[1]);
        wd2_runtime_shutdown();
        return 1;
    }

    printf("Loaded: %s\n", argv[1]);
    printf("File size: %zu\n", img.raw_size);
    printf("Entry VA: 0x%llx\n", (unsigned long long)img.entry_va);
    printf("Mapped guest image: %zu bytes (span 0x%llx, load_bias 0x%llx)\n",
           img.mapped_size,
           (unsigned long long)img.image_span,
           (unsigned long long)img.load_bias);
    printf("Segments: %zu\n", img.segment_count);
    for (size_t i = 0; i < img.segment_count; i++) {
        const Wd2MappedSegment* s = &img.segments[i];
        printf("  [%zu] %-18s type=0x%08x flags=0x%x va=0x%llx off=0x%llx filesz=%llu memsz=%llu\n",
               i, seg_name(s->type), s->type, s->flags,
               (unsigned long long)s->va,
               (unsigned long long)s->file_offset,
               (unsigned long long)s->filesz,
               (unsigned long long)s->memsz);
    }

    if (!wd2_image_bind_imports(&img)) {
        fprintf(stderr, "failed to bind SCE imports\n");
        wd2_image_free(&img);
        wd2_runtime_shutdown();
        return 1;
    }

    printf("\nSCE tables:\n");
    printf("  dynlibdata file off: 0x%llx size %llu\n",
           (unsigned long long)img.sce_dynlib_file_offset,
           (unsigned long long)img.sce_dynlib_size);
    printf("  symbols: %u (stub range 0x%llx .. 0x%llx, stride %llu)\n",
           img.symbol_count,
           (unsigned long long)WD2_IMPORT_STUB_BASE,
           (unsigned long long)(WD2_IMPORT_STUB_BASE +
                                (uint64_t)(img.symbol_count - 1) * WD2_IMPORT_STUB_STRIDE),
           (unsigned long long)WD2_IMPORT_STUB_STRIDE);
    printf("  JMPREL import slots patched: %u\n", img.import_slot_count);
    printf("  RELA entries: %llu\n", (unsigned long long)img.rela_count);

    int reloc_ok = wd2_image_apply_relocations(&img) ? 1 : 0;
    printf("\nRelocations applied in host guest-memory model:\n");
    printf("  R_X86_64_RELATIVE: %llu\n", (unsigned long long)img.reloc_relative_applied);
    printf("  import references (types 1/6): %llu\n", (unsigned long long)img.reloc_import_applied);
    printf("  unhandled/out-of-range: %llu\n", (unsigned long long)img.reloc_unhandled);

    Wd2ImportDispatcher dispatcher;
    int dispatcher_ok = wd2_dispatcher_init(&dispatcher, &img) ? 1 : 0;
    if (dispatcher_ok) {
        printf("\nImport dispatcher:\n");
        printf("  bindings: %u total, %u PLT symbols, %u with resolved human names (%.1f%%)\n",
               dispatcher.binding_count, dispatcher.plt_binding_count,
               dispatcher.resolved_plt_count,
               dispatcher.plt_binding_count
                   ? 100.0 * (double)dispatcher.resolved_plt_count /
                         (double)dispatcher.plt_binding_count
                   : 0.0);
        printf("  by category (resolved/slots):\n");
        for (int c = 0; c < WD2_IMPORT_CAT_COUNT; c++) {
            if (dispatcher.category_slots[c] == 0) continue;
            printf("    %-12s %3llu/%-3llu\n",
                   wd2_import_category_name((Wd2ImportCategory)c),
                   (unsigned long long)dispatcher.category_resolved[c],
                   (unsigned long long)dispatcher.category_slots[c]);
        }
    }

    printf("\nFirst import slots (guest VA -> synthetic stub -> library / resolved name):\n");
    unsigned shown = img.import_slot_count < 16 ? img.import_slot_count : 16;
    for (unsigned i = 0; i < shown; i++) {
        const Wd2ImportSlot* sl = &img.import_slots[i];
        const Wd2ImportSymbol* sym =
            sl->sym_index < img.symbol_count ? &img.symbols[sl->sym_index] : NULL;
        printf("  [%2u] slot=0x%llx stub=0x%llx %-10s %-28s %s\n",
               i,
               (unsigned long long)sl->slot_va,
               (unsigned long long)sl->stub_addr,
               sym ? sym->category : "?",
               sym ? sym->import_lib_name : "?",
               sym ? (sym->resolved_name ? sym->resolved_name : sym->full_name) : "<invalid>");
    }

    /* Verify every JMPREL slot in mapped memory carries its synthetic stub
       address and that the dispatcher resolves that address back correctly. */
    unsigned integrity_failures = 0;
    for (uint32_t i = 0; i < img.import_slot_count; i++) {
        const Wd2ImportSlot* sl = &img.import_slots[i];
        uint64_t in_mem = 0;
        if ((uint64_t)sl->slot_va + 8 > (uint64_t)img.mapped_size) {
            integrity_failures++;
            continue;
        }
        memcpy(&in_mem, img.mapped + (size_t)sl->slot_va, 8);
        const Wd2ImportSymbol* sym = wd2_image_symbol_for_stub(&img, sl->stub_addr);
        Wd2ImportBinding* binding =
            dispatcher_ok ? wd2_dispatcher_find_by_stub(&dispatcher, sl->stub_addr) : NULL;
        if (in_mem != sl->stub_addr || !sym || sym != &img.symbols[sl->sym_index] ||
            !binding || binding->symbol_index != sl->sym_index) {
            integrity_failures++;
        }
    }
    printf("\nSlot integrity: %u/%u JMPREL slots verified "
           "(mapped value == stub, dispatcher lookup matches symbol)\n",
           img.import_slot_count - integrity_failures, img.import_slot_count);
    if (integrity_failures) reloc_ok = 0;

    printf("\nNOTE: game code is NOT executed here. Imports are bound to synthetic\n");
    printf("inspection addresses; a recompiled AArch64 backend/runtime dispatcher is still required.\n");

    if (dispatcher_ok) wd2_dispatcher_shutdown(&dispatcher);
    wd2_image_free(&img);
    wd2_runtime_shutdown();
    return (reloc_ok && dispatcher_ok && integrity_failures == 0) ? 0 : 1;
}
