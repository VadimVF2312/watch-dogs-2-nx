#include "orbis_gnm.h"
#include <stdio.h>

/* Graphics stub: logs calls. Real backend should translate GNM command buffers to NVN. */
SceResult wd2_gnm_init(void) { return SCE_OK; }
void wd2_gnm_shutdown(void) {}

SceResult wd2_gnm_submit_and_flip(void* ctx, uint32_t count, void* const* dcbGpuAddrs, const uint32_t* dcbSizesInBytes) {
    (void)ctx; (void)count; (void)dcbGpuAddrs; (void)dcbSizesInBytes;
    return SCE_OK;
}
