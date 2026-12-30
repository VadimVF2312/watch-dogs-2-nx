#pragma once
#include "orbis_types.h"

/*
 * GNM/GNMX are the main PS4 graphics blockers. This header defines the seam
 * where captured calls can be forwarded to a host Vulkan backend first, then NVN.
 */
#ifdef __cplusplus
extern "C" {
#endif

typedef struct Wd2GnmContext Wd2GnmContext;

SceResult wd2_gnm_init(void);
void wd2_gnm_shutdown(void);

/* Placeholder for command-buffer submission / flip hooks. */
SceResult wd2_gnm_submit_and_flip(void* ctx, uint32_t count, void* const* dcbGpuAddrs, const uint32_t* dcbSizesInBytes);

#ifdef __cplusplus
}
#endif
