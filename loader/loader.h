#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WD2_MAX_SEGMENTS 32

/*
 * Synthetic address range for imported symbols.
 *
 * Imports are not executed by the loader/probe. Each SCE symbol gets a stable
 * synthetic address so relocated pointers and JMPREL slots resolve to a unique
 * address. A future runtime dispatcher can map stub address -> shim/handler.
 * Range: 512 GiB .. 512 GiB + 813*16, below AArch64 48-bit user VA limit and
 * well above the mapped PS4 image (which ends below 0x7000000 here).
 */
/* Just above the 2^40 guest user space: guest heaps own everything below it. */
#define WD2_IMPORT_STUB_DEFAULT 0x0000010000000000ULL
/* Changed before loading when the default is out of reach (39-bit space). */
extern uint64_t wd2_import_stub_base;
#define WD2_IMPORT_STUB_BASE   wd2_import_stub_base
#define WD2_IMPORT_STUB_STRIDE 16ULL

typedef struct Wd2MappedSegment {
    uint64_t va;
    uint64_t file_offset;
    uint64_t filesz;
    uint64_t memsz;
    uint32_t flags;
    uint32_t type;
    void* host_ptr; /* points into Wd2Image.mapped for readable segments */
} Wd2MappedSegment;

typedef struct Wd2ImportSymbol {
    char full_name[80]; /* e.g. "zlfEH8FmyUA#6#5" */
    char nid[24];       /* token before '#' */
    char suffix[32];    /* text after first '#', e.g. "6#5" */
    uint16_t import_lib;       /* import lib index decoded from suffix[0]; 0xffff if none */
    char import_lib_name[40];  /* e.g. "libc" */
    char category[16];         /* kernel/libc/filesystem/graphics/... */
    const char* resolved_name; /* human name from generated NID table, or NULL */
    uint64_t stub_addr; /* synthetic address = BASE + index * STRIDE */
    uint32_t reloc_refs; /* non-JMPREL RELA (type 1/6) references */
    uint32_t plt_refs;   /* JMPREL slot references */
    uint8_t sym_type;    /* ELF st_info low nibble: 2=FUNC, 1=OBJECT, ... */
    uint8_t sym_bind;    /* ELF st_info high nibble */
} Wd2ImportSymbol;

typedef struct Wd2ImportSlot {
    uint64_t slot_va;   /* guest VA of the GOT/PLT slot patched */
    uint32_t sym_index; /* index into Wd2Image.symbols */
    uint64_t stub_addr;
} Wd2ImportSlot;

typedef struct Wd2Image {
    /* File image */
    uint8_t* raw;
    size_t raw_size;

    /* Guest-image model: mapped[va] == byte at guest VA (load_bias = 0). */
    uint8_t* mapped;
    size_t mapped_size;
    uint64_t load_bias;
    uint64_t image_span;
    uint64_t entry_va;

    Wd2MappedSegment segments[WD2_MAX_SEGMENTS];
    size_t segment_count;

    /* SCE table locations (file offsets) discovered while binding imports. */
    uint64_t sce_dynlib_file_offset;
    uint64_t sce_dynlib_size;
    uint64_t sce_strtab_file_offset;
    uint64_t sce_symtab_file_offset;
    uint64_t sce_jmprel_file_offset;
    uint64_t sce_rela_file_offset;

    uint32_t symbol_count;
    Wd2ImportSymbol* symbols;

    uint32_t import_slot_count;
    Wd2ImportSlot* import_slots;

    uint64_t rela_count;
    uint64_t reloc_relative_applied;
    uint64_t reloc_import_applied;
    uint64_t reloc_unhandled;
    bool imports_bound;
    bool relocations_applied;
    bool external_memory; /* mapped belongs to the caller */
} Wd2Image;

/* Loads ELF file, maps PT_LOAD + PT_SCE_RELRO bytes into a zeroed guest image.
 * The memory model lives in a heap buffer; load_bias stays 0 and addresses
 * inside Wd2Image.mapped are guest VAs (for analysis/probing only). */
bool wd2_image_load(const char* elf_path, Wd2Image* out);

/*
 * Same as wd2_image_load, but when load_bias != 0 the image is allocated at
 * exactly load_bias in the host address space (VirtualAlloc on Windows/Cygwin,
 * mmap MAP_FIXED_NOREPLACE on POSIX) so relocated code can be executed
 * natively. Relative relocations receive load_bias; import references keep
 * their synthetic stub addresses. mapped[guest_va] is then live at the host
 * address load_bias + guest_va. load_bias must be page aligned.
 * Not available on Switch target builds (returns false for bias != 0).
 */
bool wd2_image_load_bias(const char* elf_path, uint64_t load_bias, Wd2Image* out);
/* Loads into zeroed memory of the caller, which becomes load_bias. Works everywhere. */
bool wd2_image_load_into(const char* elf_path, void* memory, size_t size, Wd2Image* out);
void wd2_image_free(Wd2Image* img);

/*
 * Parses SCE dynamic tables (symtab/strtab/jmprel), creates synthetic import
 * stub addresses and patches JMPREL slots to those addresses.
 */
bool wd2_image_bind_imports(Wd2Image* img);

/*
 * Applies SCE RELA table:
 *   type 8 R_X86_64_RELATIVE  -> load_bias + addend
 *   type 1 R_X86_64_64        -> import stub address + addend
 *   type 6 R_X86_64_GLOB_DAT  -> import stub address + addend
 * Requires imports bound first (calls bind_imports automatically if needed).
 */
bool wd2_image_apply_relocations(Wd2Image* img);

/* Resolve a synthetic stub address back to its SCE import symbol (or NULL). */
const Wd2ImportSymbol* wd2_image_symbol_for_stub(const Wd2Image* img, uint64_t stub_addr);

#ifdef __cplusplus
}
#endif
