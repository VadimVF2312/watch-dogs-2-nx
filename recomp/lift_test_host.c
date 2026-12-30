/*
 * PC side of the lifter test (Windows x64 only: it executes guest code).
 *   lift_test_host EBOOT SEEDS RESULTS.bin COVERAGE.bin IMAGE_OUT.bin INSTRUCTIONS.bin
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "loader.h"
#include "lift_test.h"

extern uint64_t wd2_import_stack_chk_guard;      /* loader.c */
extern int wd2_native_run(void);
extern const u8 wd2_native_recover[];
extern u8 wd2_native_state[];
extern u64 wd2_native_target, wd2_native_host_rsp;
static volatile int in_native;
static volatile LONG progress;
static volatile u64 fault_rip;

static LONG CALLBACK on_exception(PEXCEPTION_POINTERS e) {
    if (!in_native) return EXCEPTION_CONTINUE_SEARCH;
    in_native = 0;
    fault_rip = e->ContextRecord->Rip;
    e->ContextRecord->Rip = (DWORD64)(uintptr_t)wd2_native_recover;
    e->ContextRecord->Rsp = wd2_native_host_rsp;
    return EXCEPTION_CONTINUE_EXECUTION;
}

/* The lifted run ended, so a native run that does not is a lifter bug. */
static DWORD WINAPI watchdog(LPVOID arg) {
    (void)arg;
    for (LONG last = -1;;) {
        Sleep(5000);
        if (in_native && progress == last) {
            fprintf(stderr, "native run hangs in 0x%llx\n", (unsigned long long)(wd2_native_target - WD2_IMAGE_BASE));
            ExitProcess(3);
        }
        last = progress;
    }
}

static int dump(const char* path, const void* p, size_t n) {
    FILE* f = fopen(path, "wb");
    const int ok = f && fwrite(p, 1, n, f) == n;
    if (f) fclose(f);
    if (!ok) fprintf(stderr, "cannot write %s\n", path);
    return ok;
}

static void describe(const Wd2Cpu* a, const Wd2Cpu* b, const u8* mem, u32 data, u32 stack) {
    for (int i = 0; i < 16; i++)
        if (a->r[i] != b->r[i])
            fprintf(stderr, "    r%d lifted %llx native %llx\n", i, (unsigned long long)a->r[i], (unsigned long long)b->r[i]);
    for (int i = 0; i < 16; i++)
        for (int k = 0; k < 4; k++) {
            const u64 x = k < 2 ? a->v[i].lo.q[k] : a->v[i].hi.q[k - 2], y = k < 2 ? b->v[i].lo.q[k] : b->v[i].hi.q[k - 2];
            if (x != y) fprintf(stderr, "    v%d.q%d lifted %016llx native %016llx\n", i, k, (unsigned long long)x, (unsigned long long)y);
        }
    int shown = 0;
    for (u32 i = 0; i < data + stack && shown < 4; i += 8) {
        const u64 at = i < data ? ARENA + i : STACK_TOP - stack + (i - data);
        if (memcmp(mem + i, (void*)(uintptr_t)at, 8)) {
            fprintf(stderr, "    [%llx] lifted %016llx native %016llx\n", (unsigned long long)at,
                    (unsigned long long)*(const u64*)(mem + i), (unsigned long long)*(u64*)(uintptr_t)at);
            shown++;
        }
    }
}

int main(int argc, char** argv) {
    if (argc != 7) { fprintf(stderr, "usage: %s EBOOT SEEDS RESULTS COVERAGE IMAGE_OUT INSTRUCTIONS\n", argv[0]); return 2; }
    const u32 seeds = (u32)atoi(argv[2]);
    static Wd2Image img;
    if (!wd2_image_load_bias(argv[1], WD2_IMAGE_BASE, &img) || !wd2_image_bind_imports(&img) ||
        !wd2_image_apply_relocations(&img) ||
        wd2_guest_guard(img.mapped, img.mapped_size, &wd2_import_stack_chk_guard) != 1) { fprintf(stderr, "cannot load the image\n"); return 1; }
    if (!dump(argv[5], img.mapped, img.mapped_size)) return 1;
    wd2_image_size = img.mapped_size;
    DWORD old;
    if (!VirtualProtect(img.mapped, img.mapped_size, PAGE_EXECUTE_READWRITE, &old) ||
        VirtualAlloc((void*)(uintptr_t)ARENA, ARENA_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) != (void*)(uintptr_t)ARENA ||
        VirtualAlloc((void*)(uintptr_t)STUBS, STUBS_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) != (void*)(uintptr_t)STUBS) {
        fprintf(stderr, "cannot map test memory\n"); return 1;
    }
    /* Single-instruction entries live in their own page range behind the image. */
    u8* code = VirtualAlloc((void*)(uintptr_t)IMG(0x7000000), 0x400000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    FILE* cf = fopen(argv[6], "rb");
    if (code != (u8*)(uintptr_t)IMG(0x7000000) || !cf) { fprintf(stderr, "cannot map instructions\n"); return 1; }
    fread(code, 1, 0x400000, cf);
    fclose(cf);
    AddVectoredExceptionHandler(1, on_exception);
    CreateThread(NULL, 0, watchdog, NULL, 0, NULL);

    CaseResult* results = calloc((size_t)lift_entry_count * seeds, sizeof(*results));
    static u8 mem[DATA_SIZE + STACK_SIZE];
    u32 insn_entries = 0, insn_cases = 0;
    static Wd2Cpu start, c, n;
    u32 count[6] = {0}, mismatches = 0, nan_only = 0, covered = 0, bad_fn = 0;
    for (u32 e = 0; e < lift_entry_count; e++) {
        int compared = 0, bad = 0;
        u32 data, stack;
        wd2_case_window(e, &data, &stack);
        insn_entries += data != DATA_SIZE;
        for (u32 s = 0; s < seeds; s++) {
            CaseResult* r = &results[(size_t)e * seeds + s];
            wd2_case_init(&start, e, s);
            c = start;
            r->status = wd2_case_run(&c, e);
            count[r->status]++;
            wd2_undo_capture();
            wd2_undo_rollback();
            if (r->status != CASE_OK) continue;
            compared = 1;
            insn_cases += data != DATA_SIZE;
            wd2_case_digest(e, &c, r);
            memcpy(mem, (void*)(uintptr_t)ARENA, data);
            memcpy(mem + data, (void*)(uintptr_t)(STACK_TOP - stack), stack);

            const u32 logged = wd2_undo_count;
            wd2_case_init(&n, e, s);
            wd2_undo_count = logged;
            memcpy(wd2_native_state, &n, 640);
            wd2_native_target = IMG(lift_entries[e].va);
            progress++;
            in_native = 1;
            const int fault = wd2_native_run();
            in_native = 0;
            memcpy(&n, wd2_native_state, 640);
            *(u64*)(uintptr_t)start.r[4] = RET_MARK;
            wd2_undo_capture();
            wd2_undo_rollback();
            CaseResult nr;
            wd2_case_digest(e, &n, &nr);
            if (fault || nr.canon != r->canon) {
                mismatches++;
                if (!bad && bad_fn < 40) {
                    fprintf(stderr, "MISMATCH 0x%llx seed %u%s", (unsigned long long)lift_entries[e].va, s, fault ? " native fault" : "\n");
                    if (fault) fprintf(stderr, " at 0x%llx\n", (unsigned long long)(fault_rip - WD2_IMAGE_BASE));
                    else describe(&c, &n, mem, data, stack);
                }
                bad = 1;
            } else {
                nan_only += nr.strict != r->strict;
                wd2_cov_commit();
            }
        }
        covered += compared;
        bad_fn += bad;
    }
    printf("%u single instructions (%u cases) and %u functions\n", insn_entries, insn_cases, lift_entry_count - insn_entries);
    printf("entries: %u, compared at least once: %u, with mismatches: %u\n", lift_entry_count, covered, bad_fn);
    printf("cases: %u compared (%u differ only in NaN bits), %u mismatches; skipped: %u bad pointer, %u long loop, "
           "%u import/indirect call, %u trap, %u log full\n",
           count[CASE_OK], nan_only, mismatches, count[CASE_FAULT], count[CASE_LOOP], count[CASE_CALL], count[CASE_TRAP], count[CASE_LOG]);
    if (!dump(argv[3], results, sizeof(*results) * lift_entry_count * seeds) || !dump(argv[4], wd2_cov_total, lift_cov_count)) return 1;
    fflush(stdout);
    ExitProcess(mismatches ? 1 : 0);
}
