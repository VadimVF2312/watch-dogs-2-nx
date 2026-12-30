/*
 * Runs lifted game functions on the console and compares them with the results
 * recorded on a PC (results.bin of tools/run_lift_test.py, copied to
 * sdmc:/switch/wd2/lift_results.bin). The original x86-64 code produced the same
 * results there.
 */
#include <switch.h>
#include <stdio.h>
#include <stdlib.h>
#include "loader.h"
#include "lift_seeds.h"
#include "lift_test.h"

extern uint64_t wd2_import_stack_chk_guard;      /* loader.c */

#define RESULTS "sdmc:/switch/wd2/lift_results.bin"

/* Returns 1 when every case agrees, 0 on a mismatch, -1 when it could not run. */
int wd2_switch_lift_test(const char* eboot) {
    static Wd2Image img;
    int rc = -1;
    CaseResult *want = NULL, got[LIFT_SEEDS];
    u8 *arena = NULL, *stubs = NULL;
    FILE* f = fopen(RESULTS, "rb");
    if (!f) { printf("Lifted code: %s not found, skipped\n", RESULTS); return -1; }
    const size_t n = (size_t)lift_entry_count * LIFT_SEEDS;
    want = malloc(n * sizeof(*want));
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    rewind(f);
    const int ok = want && size == (long)(n * sizeof(*want)) && fread(want, sizeof(*want), n, f) == n;
    fclose(f);
    if (!ok) { printf("Lifted code: %s does not match this build\n", RESULTS); goto out; }

    /* Guest pointers use the PC's image address; memory accesses translate them. */
    if (!wd2_image_load(eboot, &img)) { printf("Lifted code: cannot load the eboot\n"); goto out; }
    img.load_bias = WD2_IMAGE_BASE;
    arena = aligned_alloc(0x1000, ARENA_SIZE);
    stubs = calloc(1, STUBS_SIZE);
    if (!arena || !stubs || !wd2_image_bind_imports(&img) || !wd2_image_apply_relocations(&img) ||
        wd2_guest_guard(img.mapped, img.mapped_size, &wd2_import_stack_chk_guard) != 1) {
        printf("Lifted code: setup failed\n");
        goto out;
    }
    wd2_image_size = img.mapped_size;
    wd2_host_image = img.mapped;
    wd2_host_arena = arena;
    wd2_host_stubs = stubs;

    u64 fpcr;
    __asm__ __volatile__("mrs %0, fpcr" : "=r"(fpcr));
    printf("FPCR %#llx\n", (unsigned long long)fpcr);
    u32 same = 0, skipped = 0, bad = 0, bad_fns = 0;
    const u64 t0 = armGetSystemTick();
    for (u32 e = 0; e < lift_entry_count; e++) {
        wd2_run_cases(e, 1, LIFT_SEEDS, got);
        u32 fn_bad = 0, seeds = 0;
        for (u32 s = 0; s < LIFT_SEEDS; s++) {
            const CaseResult* w = &want[(size_t)e * LIFT_SEEDS + s];
            if (!wd2_case_same(e, &got[s], w)) {
                fn_bad++;
                seeds |= 1u << s;
            } else if (w->status == CASE_OK) same++;
            else skipped++;
        }
        bad += fn_bad;
        if (fn_bad && bad_fns++ < 40)
            printf("  mismatch: 0x%llx in %u cases (mask %x)\n", (unsigned long long)lift_entries[e].va, fn_bad, seeds);
    }
    printf("Lifted code: %u functions, %u cases agree with the PC, %u mismatches, %u skipped, %llu ms\n",
           lift_entry_count, same, bad, skipped, (unsigned long long)(armTicksToNs(armGetSystemTick() - t0) / 1000000));
    rc = bad == 0;
out:
    img.load_bias = 0;   /* heap memory: let wd2_image_free() use free() */
    wd2_image_free(&img);
    free(want);
    free(arena);
    free(stubs);
    return rc;
}
