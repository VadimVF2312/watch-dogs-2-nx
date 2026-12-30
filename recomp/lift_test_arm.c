/* AArch64 side: tools/run_lift_test.py calls this inside an emulator. */
#include "lift_test.h"

typedef struct { u64 image, image_size, arena, stubs; } ArmMemory;

void wd2_arm_run(u32 first, u32 count, u32 seeds, CaseResult* out, const ArmMemory* m) {
    wd2_image_size = m->image_size;
    wd2_host_image = (u8*)m->image;
    wd2_host_arena = (u8*)m->arena;
    wd2_host_stubs = (u8*)m->stubs;
    wd2_run_cases(first, count, seeds, out);
}
