#pragma once
#include "orbis_types.h"

/*
 * Host-side libSceFios2 shim (subset used by Watch Dogs 2).
 *
 * Signatures follow public Orbis Fios2 ABI notes (OpAttr passed by pointer,
 * 64-bit sizes/offsets; PS4 SysV x86-64). All file opens go through
 * wd2_split_open(), so files split for FAT32 (<name>.wd2split + <name>.partNNN)
 * appear to the game as one contiguous file under the original name.
 *
 * Not yet implemented: RAM cache, overlays, PSARC mounting, decompression
 * threads. Async-style entry points do their I/O before returning; completion
 * callbacks (SceFiosOpAttr.pCallback) are handed to the poster installed with
 * wd2_fios_set_callback_poster(), which must run them on another guest thread.
 */
#ifdef __cplusplus
extern "C" {
#endif

typedef int32_t SceFiosOp;
typedef int32_t SceFiosFH;
typedef int32_t SceFiosDH;
typedef int64_t SceFiosOffset;
typedef int64_t SceFiosSize;
typedef int64_t SceFiosTime;
typedef uint64_t SceFiosDate;

typedef enum SceFiosWhence {
    SCE_FIOS_SEEK_SET = 0,
    SCE_FIOS_SEEK_CUR = 1,
    SCE_FIOS_SEEK_END = 2
} SceFiosWhence;

#define SCE_FIOS_O_RDONLY 0x0001u
#define SCE_FIOS_O_WRITE  0x0002u
#define SCE_FIOS_O_APPEND 0x0004u
#define SCE_FIOS_O_CREAT  0x0008u
#define SCE_FIOS_O_TRUNC  0x0010u

#define SCE_FIOS_ERROR_INVALID_ARGUMENT (-1)
#define SCE_FIOS_ERROR_NOT_FOUND        (-2)
#define SCE_FIOS_ERROR_BAD_HANDLE       (-3)
#define SCE_FIOS_ERROR_IO               (-4)
#define SCE_FIOS_ERROR_NOT_SUPPORTED    (-5)
#define SCE_FIOS_ERROR_END_OF_DIR       (-6)

typedef struct SceFiosOpAttr {
    SceFiosTime deadline;
    void* pCallback;
    void* pCallbackContext;
    uint32_t priority_opflags; /* priority:8, opflags:24 */
    uint32_t userTag;
    void* userPtr;
    void* pReserved;
} SceFiosOpAttr;

/* Event passed as the third argument of an op callback. */
#define SCE_FIOS_OPEVENT_COMPLETE 1

/* Queues callback(context, op, event, err). It must not run it in place: the
 * caller may hold guest locks and has not seen the op handle yet. */
typedef void (*Wd2FiosCallbackPoster)(void* callback, void* context, SceFiosOp op, int32_t event,
                                      int32_t err);
void wd2_fios_set_callback_poster(Wd2FiosCallbackPoster poster);

typedef struct SceFiosBuffer {
    void* pPtr;
    uint64_t length;
} SceFiosBuffer;

typedef struct SceFiosOpenParams {
    uint32_t flagsPacked; /* openFlags:16, opFlags:16 */
    uint32_t reserved;
    SceFiosBuffer buffer;
} SceFiosOpenParams;

typedef struct SceFiosStat {
    SceFiosSize fileSize;
    SceFiosDate accessDate;
    SceFiosDate modificationDate;
    SceFiosDate creationDate;
    uint32_t statFlags;
    uint32_t reserved;
    int64_t uid;
    int64_t gid;
    int64_t dev;
    int64_t ino;
    int64_t mode;
} SceFiosStat;

typedef struct SceFiosDirEntry {
    SceFiosSize fileSize;
    uint32_t statFlags;
    uint16_t nameLength;
    uint16_t fullPathLength;
    uint16_t offsetToName;
    uint16_t reserved[3];
    char fullPath[1024];
} SceFiosDirEntry;

int32_t sceFiosInitialize(const void* params);
int32_t sceFiosTerminate(void);

int32_t sceFiosFHOpenSync(const SceFiosOpAttr* attr, SceFiosFH* out_fh, const char* path,
                          const SceFiosOpenParams* open_params);
int32_t sceFiosFHCloseSync(const SceFiosOpAttr* attr, SceFiosFH fh);
int32_t sceFiosFHClose(const SceFiosOpAttr* attr, SceFiosFH fh);
SceFiosSize sceFiosFHReadSync(const SceFiosOpAttr* attr, SceFiosFH fh, void* buf, SceFiosSize size);
int32_t sceFiosFHWriteSync(const SceFiosOpAttr* attr, SceFiosFH fh, const void* buf, SceFiosSize size);
SceFiosOffset sceFiosFHSeek(SceFiosFH fh, SceFiosOffset offset, SceFiosWhence whence);
SceFiosOffset sceFiosFHTell(SceFiosFH fh);
SceFiosSize sceFiosFHGetSize(SceFiosFH fh);
int32_t sceFiosFHSyncSync(const SceFiosOpAttr* attr, SceFiosFH fh);

SceFiosOp sceFiosFHPread(const SceFiosOpAttr* attr, SceFiosFH fh, void* buf, SceFiosSize size,
                         SceFiosOffset offset);
SceFiosOp sceFiosFHPwrite(const SceFiosOpAttr* attr, SceFiosFH fh, const void* buf, SceFiosSize size,
                          SceFiosOffset offset);

int32_t sceFiosOpWait(SceFiosOp op);
int32_t sceFiosOpDelete(SceFiosOp op);
SceFiosSize sceFiosOpGetActualCount(SceFiosOp op);
int32_t sceFiosOpCancel(SceFiosOp op);

int32_t sceFiosStatSync(const SceFiosOpAttr* attr, const char* path, SceFiosStat* out_stat);
int32_t sceFiosDirectoryCreate(const SceFiosOpAttr* attr, const char* path);
int32_t sceFiosFileDeleteSync(const SceFiosOpAttr* attr, const char* path);

SceFiosOp sceFiosDHOpen(const SceFiosOpAttr* attr, SceFiosDH* out_dh, const char* path, SceFiosBuffer buf);
int32_t sceFiosDHOpenSync(const SceFiosOpAttr* attr, SceFiosDH* out_dh, const char* path, SceFiosBuffer buf);
int32_t sceFiosDHCloseSync(const SceFiosOpAttr* attr, SceFiosDH dh);
int32_t sceFiosDHReadSync(const SceFiosOpAttr* attr, SceFiosDH dh, SceFiosDirEntry* out_entry);

#ifdef __cplusplus
}
#endif
