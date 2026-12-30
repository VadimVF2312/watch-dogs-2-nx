#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int32_t  sce_int32;
typedef uint32_t sce_uint32;
typedef int64_t  sce_int64;
typedef uint64_t sce_uint64;
typedef int32_t  SceResult;

#define SCE_OK 0

/* Common placeholders (real layouts must be validated per module). */
typedef int32_t SceUserServiceUserId;
typedef int32_t ScePadHandle;

typedef struct Wd2RuntimeConfig {
    const char* host_data_orbis_dir; /* local path to extracted data_orbis */
    const char* log_path;
    int verbose;
} Wd2RuntimeConfig;

#ifdef __cplusplus
}
#endif
