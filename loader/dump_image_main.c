#include "loader.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Exports the loader's relocated guest-memory model as a flat file plus a
 * small text manifest. Used by the optional Unicorn boot-trace harness and by
 * external disassemblers/debuggers; contains no game code of its own.
 *
 *   wd2_image_dump <eboot.elf> <image.bin> [meta.txt]
 *
 * image.bin layout: byte at file offset N == guest VA N (load_bias = 0).
 * meta.txt:        entry, span, segments, full symbol table, import slots.
 */

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <eboot.elf> <image.bin> [meta.txt]\n", argv[0]);
        return 2;
    }

    Wd2Image img;
    if (!wd2_image_load(argv[1], &img)) {
        fprintf(stderr, "failed to load ELF: %s\n", argv[1]);
        return 1;
    }
    if (!wd2_image_bind_imports(&img)) {
        fprintf(stderr, "failed to bind SCE imports\n");
        wd2_image_free(&img);
        return 1;
    }
    if (!wd2_image_apply_relocations(&img)) {
        fprintf(stderr, "failed to apply relocations\n");
        wd2_image_free(&img);
        return 1;
    }

    FILE* out = fopen(argv[2], "wb");
    if (!out) {
        fprintf(stderr, "cannot write %s\n", argv[2]);
        wd2_image_free(&img);
        return 1;
    }
    size_t written = fwrite(img.mapped, 1, img.mapped_size, out);
    fclose(out);
    if (written != img.mapped_size) {
        fprintf(stderr, "short write: %zu of %zu bytes\n", written, img.mapped_size);
        wd2_image_free(&img);
        return 1;
    }

    if (argc >= 4) {
        FILE* meta = fopen(argv[3], "wb");
        if (!meta) {
            fprintf(stderr, "cannot write %s\n", argv[3]);
            wd2_image_free(&img);
            return 1;
        }
        fprintf(meta, "entry 0x%" PRIx64 "\n", img.entry_va);
        fprintf(meta, "mapped_size 0x%" PRIx64 "\n", (uint64_t)img.mapped_size);
        fprintf(meta, "image_span 0x%" PRIx64 "\n", img.image_span);
        fprintf(meta, "symbol_count %u\n", img.symbol_count);
        fprintf(meta, "import_slot_count %u\n", img.import_slot_count);
        fprintf(meta, "stub_base 0x%" PRIx64 "\n", (uint64_t)WD2_IMPORT_STUB_BASE);
        fprintf(meta, "stub_stride %" PRIu64 "\n", (uint64_t)WD2_IMPORT_STUB_STRIDE);
        for (size_t i = 0; i < img.segment_count; i++) {
            const Wd2MappedSegment* s = &img.segments[i];
            fprintf(meta, "segment 0x%" PRIx64 " 0x%" PRIx64 " 0x%" PRIx64 " 0x%x 0x%x\n",
                    s->va, s->filesz, s->memsz, s->flags, s->type);
        }
        for (uint32_t i = 0; i < img.symbol_count; i++) {
            const Wd2ImportSymbol* s = &img.symbols[i];
            fprintf(meta, "symbol %u 0x%" PRIx64 " %s %s %s\n",
                    i, s->stub_addr, s->import_lib_name,
                    s->resolved_name ? s->resolved_name : "-", s->full_name);
        }
        for (uint32_t i = 0; i < img.import_slot_count; i++) {
            fprintf(meta, "slot 0x%" PRIx64 " %u\n",
                    img.import_slots[i].slot_va, img.import_slots[i].sym_index);
        }
        fclose(meta);
    }

    printf("Dumped %zu bytes to %s (entry 0x%" PRIx64 ", %u symbols, %u import slots)\n",
           img.mapped_size, argv[2], img.entry_va, img.symbol_count, img.import_slot_count);
    wd2_image_free(&img);
    return 0;
}
