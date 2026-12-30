#pragma once
#include "import_dispatch.h"

/* Binds libSceGnmDriver and libSceVideoOut to the null GPU (runtime/wd2_gpu.h).
 * Returns the number of bindings updated. */
unsigned wd2_register_gnm_shims(Wd2ImportDispatcher* dispatcher);

/* Captures the frame after flip `flip` to `path` (see wd2_gpu_capture). */
void wd2_gnm_capture_frame(uint64_t flip, const char* path);

/* Next mapped, CPU-readable guest area at or after `from`; 0 = none. */
int wd2_gnm_next_area(uint64_t from, uint64_t* start, uint64_t* end);
/* Guest address of a registered display buffer, 0 if there is none. */
uint64_t wd2_gnm_display_buffer(int index);
