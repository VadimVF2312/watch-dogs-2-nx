#include "loader.h"
#include "wd2_nid_names_generated.h"
#include "wd2_libc_data.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__CYGWIN__) || (defined(_WIN32) && !defined(__SWITCH__))
#include <windows.h>
#define WD2_VM_WINDOWS 1
#elif !defined(__SWITCH__)
#include <sys/mman.h>
#define WD2_VM_POSIX 1
#endif

#define PT_LOAD         1u
#define PT_DYNAMIC      2u
#define PT_SCE_RELRO    0x61000010u
#define PT_SCE_DYNLIB   0x61000000u

#define DT_SCE_STRTAB   0x61000035ull
#define DT_SCE_STRSZ    0x61000037ull
#define DT_SCE_SYMTAB   0x61000039ull
#define DT_SCE_SYMENT   0x6100003Bull
#define DT_SCE_SYMTABSZ 0x6100003Full
#define DT_SCE_JMPREL   0x61000029ull
#define DT_SCE_PLTRELSZ 0x6100002Dull
#define DT_SCE_RELA     0x6100002Full
#define DT_SCE_RELASZ   0x61000031ull
#define DT_SCE_RELAENT  0x61000033ull
#define DT_SCE_IMPORT_LIB 0x61000015ull

#define R_X86_64_64        1u
#define R_X86_64_GLOB_DAT  6u
#define R_X86_64_JUMP_SLOT 7u
#define R_X86_64_RELATIVE  8u

#define WD2_MAX_IMPORT_LIBS 128u

/* Backing storage for the imported libkernel __stack_chk_guard data symbol. */
uint64_t wd2_import_stack_chk_guard = 0x5A5A5A5A5A5A5A00ull;

typedef struct SceImportLib {
    uint16_t module_id;
    uint16_t version;
    uint32_t name_off;
} SceImportLib;

typedef struct SceTables {
    uint64_t dynlib_file_off;
    uint64_t dynlib_size;
    uint64_t strtab_off, strsz;
    uint64_t symtab_off, syment, symtabsz;
    uint64_t jmprel_off, pltrelsz;
    uint64_t rela_off, relasz, relaent;
    uint32_t import_lib_count;
    SceImportLib import_libs[WD2_MAX_IMPORT_LIBS];
} SceTables;

static uint16_t rd_u16(const uint8_t* p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_u32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t rd_u64(const uint8_t* p) {
    return (uint64_t)rd_u32(p) | ((uint64_t)rd_u32(p + 4) << 32);
}

static uint64_t align_up_u64(uint64_t v, uint64_t a) {
    return (v + (a - 1)) & ~(a - 1);
}

static int range_ok(uint64_t off, uint64_t len, uint64_t total) {
    return off <= total && len <= total - off;
}

static void copy_cstr(char* dst, size_t dst_sz, const uint8_t* src, size_t src_avail) {
    if (!dst || dst_sz == 0) return;
    dst[0] = '\0';
    if (!src || src_avail == 0) return;
    size_t n = 0;
    while (n + 1 < dst_sz && n < src_avail && src[n] != 0) {
        dst[n] = (char)src[n];
        n++;
    }
    dst[n] = '\0';
}

static int write_u64_va(uint8_t* mem, size_t mem_size, uint64_t va, uint64_t value) {
    if (va > (uint64_t)mem_size || mem_size - (size_t)va < 8) return 0;
    memcpy(mem + (size_t)va, &value, sizeof(value));
    return 1;
}

/* Sony base64 alphabet: standard alphabet with '+'/'-' swapped for '+/'. */
static int sce_b64_index(char c) {
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    const char* p = strchr(alphabet, c);
    return (p && c) ? (int)(p - alphabet) : -1;
}

static int contains_ci(const char* haystack, const char* needle) {
    if (!haystack || !needle) return 0;
    size_t nlen = strlen(needle);
    if (nlen == 0) return 1;
    for (const char* p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

/* Mirrors categorize_module() in tools/analyze_eboot.py. */
static const char* classify_module(const char* name) {
    if (!name) return "misc";
    if (contains_ci(name, "gnm") || contains_ci(name, "videoout") ||
        contains_ci(name, "gpu")) {
        return "graphics";
    }
    if (contains_ci(name, "pad")) return "input";
    if (contains_ci(name, "audio") || contains_ci(name, "ajm")) return "audio";
    if (contains_ci(name, "save")) return "save";
    if (contains_ci(name, "net") || contains_ci(name, "http") ||
        contains_ci(name, "ssl") || contains_ci(name, "np")) {
        return "network_np";
    }
    if (contains_ci(name, "fios")) return "filesystem";
    if (contains_ci(name, "kernel")) return "kernel";
    if (strcmp(name, "libc") == 0 || contains_ci(name, "posix")) return "libc";
    if (contains_ci(name, "user") || contains_ci(name, "systemservice")) return "system";
    if (contains_ci(name, "dialog") || contains_ci(name, "ime") ||
        contains_ci(name, "msg") || contains_ci(name, "common") ||
        contains_ci(name, "signin")) {
        return "ui_dialog";
    }
    if (contains_ci(name, "playgo") || contains_ci(name, "appcontent")) return "content";
    if (contains_ci(name, "rtc")) return "time";
    return "misc";
}

/* Finds a segment by ELF p_type. */
static const Wd2MappedSegment* find_segment(const Wd2Image* img, uint32_t type) {
    for (size_t i = 0; i < img->segment_count; i++) {
        if (img->segments[i].type == type) return &img->segments[i];
    }
    return NULL;
}

/*
 * Parses PT_DYNAMIC SCE tags. For this Watch Dogs 2 SCE ELF, table tag values
 * are offsets inside the PT_SCE_DYNLIBDATA segment (verified: strtab 0x18,
 * symtab 0x3B48, jmprel 0x8780, rela 0xD190; all table ranges fit within
 * PT_SCE_DYNLIBDATA filesz 0xC15830).
 */
static bool parse_sce_tables(const Wd2Image* img, SceTables* t) {
    memset(t, 0, sizeof(*t));
    if (!img || !img->raw) return false;

    const Wd2MappedSegment* dyn = find_segment(img, PT_DYNAMIC);
    const Wd2MappedSegment* dllib = find_segment(img, PT_SCE_DYNLIB);
    if (!dyn || !dllib) return false;
    if (!range_ok(dyn->file_offset, dyn->filesz, img->raw_size)) return false;
    if (!range_ok(dllib->file_offset, dllib->filesz, img->raw_size)) return false;

    t->dynlib_file_off = dllib->file_offset;
    t->dynlib_size = dllib->filesz;

    const uint8_t* base = img->raw + (size_t)dyn->file_offset;
    for (uint64_t off = 0; off + 16 <= dyn->filesz; off += 16) {
        uint64_t tag = rd_u64(base + off);
        uint64_t val = rd_u64(base + off + 8);
        switch (tag) {
            case DT_SCE_STRTAB:   t->strtab_off = val; break;
            case DT_SCE_STRSZ:    t->strsz = val; break;
            case DT_SCE_SYMTAB:   t->symtab_off = val; break;
            case DT_SCE_SYMENT:   t->syment = val; break;
            case DT_SCE_SYMTABSZ: t->symtabsz = val; break;
            case DT_SCE_JMPREL:   t->jmprel_off = val; break;
            case DT_SCE_PLTRELSZ: t->pltrelsz = val; break;
            case DT_SCE_RELA:     t->rela_off = val; break;
            case DT_SCE_RELASZ:   t->relasz = val; break;
            case DT_SCE_RELAENT:  t->relaent = val; break;
            case DT_SCE_IMPORT_LIB:
                if (t->import_lib_count < WD2_MAX_IMPORT_LIBS) {
                    SceImportLib* lib = &t->import_libs[t->import_lib_count++];
                    lib->module_id = (uint16_t)((val >> 48) & 0xffffu);
                    lib->version = (uint16_t)((val >> 32) & 0xffffu);
                    lib->name_off = (uint32_t)(val & 0xffffu);
                }
                break;
            default: break;
        }
    }

    if (t->syment == 0) t->syment = 24;
    if (t->relaent == 0) t->relaent = 24;
    if (!range_ok(t->strtab_off, t->strsz, t->dynlib_size)) return false;
    if (!range_ok(t->symtab_off, t->symtabsz, t->dynlib_size)) return false;
    if (!range_ok(t->jmprel_off, t->pltrelsz, t->dynlib_size)) return false;
    if (!range_ok(t->rela_off, t->relasz, t->dynlib_size)) return false;
    for (uint32_t i = 0; i < t->import_lib_count; i++) {
        if (t->import_libs[i].name_off >= t->strsz) return false;
    }
    return true;
}

uint64_t wd2_import_stub_base = WD2_IMPORT_STUB_DEFAULT;

static bool image_load(const char* elf_path, uint64_t load_bias, size_t external_size, Wd2Image* out);

bool wd2_image_load(const char* elf_path, Wd2Image* out) {
    return wd2_image_load_bias(elf_path, 0, out);
}

bool wd2_image_load_bias(const char* elf_path, uint64_t load_bias, Wd2Image* out) {
    return image_load(elf_path, load_bias, 0, out);
}

bool wd2_image_load_into(const char* elf_path, void* memory, size_t size, Wd2Image* out) {
    return memory && size && image_load(elf_path, (uint64_t)(uintptr_t)memory, size, out);
}

static bool image_load(const char* elf_path, uint64_t load_bias, size_t external_size, Wd2Image* out) {
    if (!elf_path || !out) return false;
    if (load_bias != 0 && (load_bias & 0xfffu) != 0) return false;
    memset(out, 0, sizeof(*out));

    FILE* f = fopen(elf_path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long sz = ftell(f);
    if (sz <= 0) { fclose(f); return false; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return false; }

    out->raw = (uint8_t*)malloc((size_t)sz);
    if (!out->raw) { fclose(f); return false; }
    if (fread(out->raw, 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f);
        free(out->raw);
        memset(out, 0, sizeof(*out));
        return false;
    }
    fclose(f);
    out->raw_size = (size_t)sz;

    const uint8_t* e = out->raw;
    if (memcmp(e, "\x7f" "ELF", 4) != 0 || e[4] != 2 || e[5] != 1) {
        wd2_image_free(out);
        return false;
    }
    out->entry_va = rd_u64(e + 0x18);
    uint64_t e_phoff = rd_u64(e + 0x20);
    uint16_t e_phentsize = rd_u16(e + 0x36);
    uint16_t e_phnum = rd_u16(e + 0x38);
    if (e_phentsize < 56 || !range_ok(e_phoff, (uint64_t)e_phentsize * e_phnum, out->raw_size)) {
        wd2_image_free(out);
        return false;
    }

    for (uint16_t i = 0; i < e_phnum && out->segment_count < WD2_MAX_SEGMENTS; i++) {
        const uint8_t* p = e + e_phoff + (uint64_t)i * e_phentsize;
        Wd2MappedSegment* s = &out->segments[out->segment_count++];
        s->type = rd_u32(p + 0);
        s->flags = rd_u32(p + 4);
        s->file_offset = rd_u64(p + 8);
        s->va = rd_u64(p + 16);
        s->filesz = rd_u64(p + 32);
        s->memsz = rd_u64(p + 40);
        s->host_ptr = NULL;
    }

    /* Compute mapped span over PT_LOAD and PT_SCE_RELRO. */
    uint64_t span = 0;
    for (size_t i = 0; i < out->segment_count; i++) {
        const Wd2MappedSegment* s = &out->segments[i];
        if (s->type != PT_LOAD && s->type != PT_SCE_RELRO) continue;
        uint64_t end_mem = s->memsz > s->filesz ? s->memsz : s->filesz;
        if (end_mem == 0) continue;
        uint64_t end = s->va + end_mem;
        if (end > span) span = end;
    }
    if (span == 0) {
        wd2_image_free(out);
        return false;
    }

    out->mapped_size = (size_t)align_up_u64(span, 0x4000);
    if (external_size) {
        if (out->mapped_size > external_size) {
            wd2_image_free(out);
            return false;
        }
        out->mapped = (uint8_t*)(uintptr_t)load_bias;
        out->external_memory = true;
    } else if (load_bias != 0) {
#if defined(WD2_VM_WINDOWS)
        void* mem = VirtualAlloc((void*)(uintptr_t)load_bias, out->mapped_size,
                                 MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (mem != (void*)(uintptr_t)load_bias) {
            if (mem) VirtualFree(mem, 0, MEM_RELEASE);
            wd2_image_free(out);
            return false;
        }
        out->mapped = (uint8_t*)mem;
#elif defined(WD2_VM_POSIX)
        void* mem = mmap((void*)(uintptr_t)load_bias, out->mapped_size,
                         PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (mem == MAP_FAILED || mem != (void*)(uintptr_t)load_bias) {
            if (mem != MAP_FAILED) munmap(mem, out->mapped_size);
            wd2_image_free(out);
            return false;
        }
        out->mapped = (uint8_t*)mem;
#else
        (void)load_bias;
        wd2_image_free(out);
        return false;
#endif
    } else {
        out->mapped = (uint8_t*)calloc(1, out->mapped_size);
        if (!out->mapped) {
            wd2_image_free(out);
            return false;
        }
    }
    out->image_span = span;
    out->load_bias = load_bias;

    for (size_t i = 0; i < out->segment_count; i++) {
        Wd2MappedSegment* s = &out->segments[i];
        if (s->type != PT_LOAD && s->type != PT_SCE_RELRO) continue;
        if (s->filesz == 0) continue;
        if (!range_ok(s->file_offset, s->filesz, out->raw_size) ||
            !range_ok(s->va, s->filesz, out->mapped_size)) {
            wd2_image_free(out);
            return false;
        }
        memcpy(out->mapped + (size_t)s->va, out->raw + (size_t)s->file_offset,
               (size_t)s->filesz);
        s->host_ptr = out->mapped + (size_t)s->va;
    }

    return true;
}

void wd2_image_free(Wd2Image* img) {
    if (!img) return;
    free(img->raw);
    if (img->mapped && !img->external_memory) {
        if (img->load_bias != 0) {
#if defined(WD2_VM_WINDOWS)
            VirtualFree(img->mapped, 0, MEM_RELEASE);
#elif defined(WD2_VM_POSIX)
            munmap(img->mapped, img->mapped_size);
#else
            /* Bias loads are rejected on this platform. */
#endif
        } else {
            free(img->mapped);
        }
    }
    free(img->symbols);
    free(img->import_slots);
    memset(img, 0, sizeof(*img));
}

bool wd2_image_bind_imports(Wd2Image* img) {
    if (!img || !img->raw || !img->mapped) return false;
    if (img->imports_bound) return true;

    SceTables t;
    if (!parse_sce_tables(img, &t)) return false;

    img->sce_dynlib_file_offset = t.dynlib_file_off;
    img->sce_dynlib_size = t.dynlib_size;
    img->sce_strtab_file_offset = t.dynlib_file_off + t.strtab_off;
    img->sce_symtab_file_offset = t.dynlib_file_off + t.symtab_off;
    img->sce_jmprel_file_offset = t.dynlib_file_off + t.jmprel_off;
    img->sce_rela_file_offset = t.dynlib_file_off + t.rela_off;

    if (t.syment < 24 || t.syment > 64 || t.relaent < 24 || t.relaent > 64) return false;
    uint64_t sym_count64 = t.symtabsz / t.syment;
    if (sym_count64 == 0 || sym_count64 > 200000) return false;
    uint32_t sym_count = (uint32_t)sym_count64;

    Wd2ImportSymbol* symbols = (Wd2ImportSymbol*)calloc(sym_count, sizeof(Wd2ImportSymbol));
    if (!symbols) return false;

    const uint8_t* raw = img->raw;
    const uint8_t* str_base = raw + (size_t)(t.dynlib_file_off + t.strtab_off);
    for (uint32_t i = 0; i < sym_count; i++) {
        uint64_t o = t.dynlib_file_off + t.symtab_off + (uint64_t)i * t.syment;
        uint32_t name_off = rd_u32(raw + (size_t)o);
        uint8_t st_info = raw[(size_t)o + 4];
        Wd2ImportSymbol* s = &symbols[i];
        s->stub_addr = WD2_IMPORT_STUB_BASE + (uint64_t)i * WD2_IMPORT_STUB_STRIDE;
        s->sym_type = (uint8_t)(st_info & 0xf);
        s->sym_bind = (uint8_t)(st_info >> 4);
        s->import_lib = 0xffffu;
        strcpy(s->import_lib_name, "(unknown)");
        strcpy(s->category, "misc");
        if ((uint64_t)name_off < t.strsz) {
            copy_cstr(s->full_name, sizeof(s->full_name), str_base + name_off,
                      (size_t)(t.strsz - name_off));
            const char* hash = strchr(s->full_name, '#');
            if (hash) {
                size_t nlen = (size_t)(hash - s->full_name);
                if (nlen >= sizeof(s->nid)) nlen = sizeof(s->nid) - 1;
                memcpy(s->nid, s->full_name, nlen);
                s->nid[nlen] = '\0';
                copy_cstr(s->suffix, sizeof(s->suffix), (const uint8_t*)(hash + 1),
                          strlen(hash + 1));
            } else {
                copy_cstr(s->nid, sizeof(s->nid), (const uint8_t*)s->full_name,
                          strlen(s->full_name));
            }
            /* First suffix token is the base64 import-lib index. */
            if (s->suffix[0]) {
                int lib_idx = sce_b64_index(s->suffix[0]);
                if (lib_idx >= 0) {
                    for (uint32_t li = 0; li < t.import_lib_count; li++) {
                        if (t.import_libs[li].module_id == (uint16_t)lib_idx) {
                            s->import_lib = (uint16_t)lib_idx;
                            copy_cstr(s->import_lib_name, sizeof(s->import_lib_name),
                                      str_base + t.import_libs[li].name_off,
                                      (size_t)(t.strsz - t.import_libs[li].name_off));
                            const char* cat = classify_module(s->import_lib_name);
                            copy_cstr(s->category, sizeof(s->category),
                                      (const uint8_t*)cat, strlen(cat));
                            break;
                        }
                    }
                }
            }
            s->resolved_name = wd2_lookup_nid_name(s->nid);
        }
    }

    uint64_t slot_count64 = t.pltrelsz / 24;
    if (slot_count64 > 200000) { free(symbols); return false; }
    uint32_t slot_count = (uint32_t)slot_count64;
    Wd2ImportSlot* slots = NULL;
    if (slot_count) {
        slots = (Wd2ImportSlot*)calloc(slot_count, sizeof(Wd2ImportSlot));
        if (!slots) { free(symbols); return false; }
    }

    for (uint32_t i = 0; i < slot_count; i++) {
        uint64_t o = t.dynlib_file_off + t.jmprel_off + (uint64_t)i * 24;
        uint64_t r_offset = rd_u64(raw + (size_t)o);
        uint64_t r_info = rd_u64(raw + (size_t)o + 8);
        int64_t r_addend = (int64_t)rd_u64(raw + (size_t)o + 16);
        uint32_t sym = (uint32_t)(r_info >> 32);
        uint32_t typ = (uint32_t)(r_info & 0xffffffffull);
        if (typ != R_X86_64_JUMP_SLOT || sym >= sym_count) {
            free(symbols);
            free(slots);
            return false;
        }
        uint64_t stub = symbols[sym].stub_addr + (uint64_t)r_addend;
        if (!write_u64_va(img->mapped, img->mapped_size, r_offset, stub)) {
            free(symbols); free(slots); return false;
        }
        slots[i].slot_va = r_offset;
        slots[i].sym_index = sym;
        slots[i].stub_addr = stub;
        symbols[sym].plt_refs++;
    }

    img->symbols = symbols;
    img->symbol_count = sym_count;
    img->import_slots = slots;
    img->import_slot_count = slot_count;
    img->rela_count = t.relasz / t.relaent;
    img->imports_bound = true;
    return true;
}

bool wd2_image_apply_relocations(Wd2Image* img) {
    if (!img || !img->raw || !img->mapped) return false;
    if (!img->imports_bound && !wd2_image_bind_imports(img)) return false;

    SceTables t;
    if (!parse_sce_tables(img, &t)) return false;
    if (t.relaent < 24 || t.relaent > 64) return false;

    img->reloc_relative_applied = 0;
    img->reloc_import_applied = 0;
    img->reloc_unhandled = 0;

    uint64_t method[WD2_FACET_METHODS] = {0};
    for (uint32_t i = 0; i < img->symbol_count; i++)
        for (int m = 0; m < WD2_FACET_METHODS; m++)
            if (strcmp(img->symbols[i].nid, wd2_libc_data_method_nid((Wd2FacetMethod)m)) == 0)
                method[m] = img->symbols[i].stub_addr;
    wd2_libc_data_init(method);

    const uint8_t* raw = img->raw;
    uint64_t count = t.relasz / t.relaent;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t o = t.dynlib_file_off + t.rela_off + i * t.relaent;
        uint64_t r_offset = rd_u64(raw + (size_t)o);
        uint64_t r_info = rd_u64(raw + (size_t)o + 8);
        int64_t r_addend = (int64_t)rd_u64(raw + (size_t)o + 16);
        uint32_t sym = (uint32_t)(r_info >> 32);
        uint32_t typ = (uint32_t)(r_info & 0xffffffffull);

        if (typ == R_X86_64_RELATIVE && sym == 0) {
            uint64_t value = img->load_bias + (uint64_t)r_addend;
            if (write_u64_va(img->mapped, img->mapped_size, r_offset, value)) {
                img->reloc_relative_applied++;
            } else {
                img->reloc_unhandled++;
            }
        } else if (typ == R_X86_64_64 || typ == R_X86_64_GLOB_DAT) {
            if (sym > 0 && sym < img->symbol_count) {
                uint64_t value = img->symbols[sym].stub_addr + (uint64_t)r_addend;
                /* Imported data symbol: the guest expects a pointer to a real
                 * object, not to executable import stub code. Provide a host
                 * guard cell for libkernel's __stack_chk_guard. */
                if (img->symbols[sym].resolved_name &&
                    strcmp(img->symbols[sym].resolved_name, "__stack_chk_guard") == 0) {
                    value = (uint64_t)(uintptr_t)&wd2_import_stack_chk_guard;
                } else if (img->symbols[sym].sym_type == 1) {      /* STT_OBJECT */
                    value = wd2_libc_data_address(img->symbols[sym].nid) + (uint64_t)r_addend;
                }
                if (write_u64_va(img->mapped, img->mapped_size, r_offset, value)) {
                    img->reloc_import_applied++;
                    img->symbols[sym].reloc_refs++;
                } else {
                    img->reloc_unhandled++;
                }
            } else {
                img->reloc_unhandled++;
            }
        } else {
            img->reloc_unhandled++;
        }
    }

    img->relocations_applied = true;
    return img->reloc_unhandled == 0;
}

const Wd2ImportSymbol* wd2_image_symbol_for_stub(const Wd2Image* img, uint64_t stub_addr) {
    if (!img || !img->symbols || stub_addr < WD2_IMPORT_STUB_BASE) return NULL;
    uint64_t delta = stub_addr - WD2_IMPORT_STUB_BASE;
    if (delta % WD2_IMPORT_STUB_STRIDE != 0) return NULL;
    uint64_t idx = delta / WD2_IMPORT_STUB_STRIDE;
    if (idx >= img->symbol_count) return NULL;
    return &img->symbols[idx];
}
