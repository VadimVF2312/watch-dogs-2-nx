#define _FILE_OFFSET_BITS 64
#include "orbis_fios2.h"
#include "wd2_runtime.h"
#include "wd2_split_file.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

static void fios_log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("[fios] ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

#if defined(_WIN32) && !defined(__SWITCH__)
#include <direct.h>
#define WD2_MKDIR(p) _mkdir(p)
#else
#define WD2_MKDIR(p) mkdir((p), 0777)
#endif

/*
 * Host-side Fios2 shim backed by wd2_split_file.
 *
 * Handles are small integers (>= 3). Every open goes through wd2_split_open,
 * so a FAT32-split game archive (<name>.wd2split + <name>.partNNN) behaves
 * like a single regular file for sceFiosFHOpenSync / ReadSync / Seek / Tell /
 * GetSize / Pread / StatSync.
 *
 * Limitations: read-only, I/O of async entry points happens before they return
 * (only the completion callback is asynchronous), no RAM cache/overlays/PSARC.
 *
 * Many guest threads stream at once, so g_fios_lock covers the handle tables
 * and the shared position of each split file.
 */

#define FIOS_MAX_FH 256
#define FIOS_MAX_DH 64
#define FIOS_MAX_OPS 256
#define FIOS_HANDLE_BASE 3
#define FIOS_OP_BASE 0x1000

typedef struct FiosFhSlot {
    bool used;
    Wd2SplitFile* file;
} FiosFhSlot;

typedef struct FiosDhSlot {
    bool used;
    DIR* dir;
    char path[WD2_SPLIT_PATH_MAX];
} FiosDhSlot;

typedef struct FiosOpSlot {
    bool used;
    int32_t status;
    int64_t actual_count;
} FiosOpSlot;

static FiosFhSlot g_fh[FIOS_MAX_FH];
static FiosDhSlot g_dh[FIOS_MAX_DH];
static FiosOpSlot g_ops[FIOS_MAX_OPS];
static pthread_mutex_t g_fios_lock = PTHREAD_MUTEX_INITIALIZER;
static Wd2FiosCallbackPoster g_callback_poster;

void wd2_fios_set_callback_poster(Wd2FiosCallbackPoster poster) { g_callback_poster = poster; }

static Wd2SplitFile* fios_lookup_fh(SceFiosFH fh) {
    if (fh < FIOS_HANDLE_BASE || fh >= FIOS_MAX_FH) return NULL;
    if (!g_fh[fh].used) return NULL;
    return g_fh[fh].file;
}

static int fios_alloc_fh(Wd2SplitFile* sf) {
    for (int i = FIOS_HANDLE_BASE; i < FIOS_MAX_FH; i++) {
        if (!g_fh[i].used) {
            g_fh[i].used = true;
            g_fh[i].file = sf;
            return i;
        }
    }
    return -1;
}

static void fios_free_fh(int idx) {
    if (idx < FIOS_HANDLE_BASE || idx >= FIOS_MAX_FH) return;
    if (g_fh[idx].file) {
        wd2_split_close(g_fh[idx].file);
        free(g_fh[idx].file);
    }
    g_fh[idx].file = NULL;
    g_fh[idx].used = false;
}

static SceFiosOp fios_op_create(int32_t status, int64_t actual_count) {
    for (int i = 0; i < FIOS_MAX_OPS; i++) {
        if (!g_ops[i].used) {
            g_ops[i].used = true;
            g_ops[i].status = status;
            g_ops[i].actual_count = actual_count;
            return FIOS_OP_BASE + i;
        }
    }
    return SCE_FIOS_ERROR_IO;
}

static FiosOpSlot* fios_op_lookup(SceFiosOp op) {
    int idx = op - FIOS_OP_BASE;
    if (idx < 0 || idx >= FIOS_MAX_OPS || !g_ops[idx].used) return NULL;
    return &g_ops[idx];
}

/* Queues the op's completion callback, if any. Call without g_fios_lock. */
static void fios_op_notify(const SceFiosOpAttr* attr, SceFiosOp op, int32_t err) {
    if (op < 0 || !attr || !attr->pCallback) return;
    if (g_callback_poster) {
        g_callback_poster(attr->pCallback, attr->pCallbackContext, op, SCE_FIOS_OPEVENT_COMPLETE, err);
        return;
    }
    static bool warned = false;
    if (!warned) fios_log("op callback dropped: no callback poster installed");
    warned = true;
}

static int64_t fios_stat_size(const char* path) {
#if defined(_WIN32) && !defined(__SWITCH__)
    struct _stat64 st;
    if (_stat64(path, &st) == 0) return (int64_t)st.st_size;
#else
    struct stat st;
    if (stat(path, &st) == 0) return (int64_t)st.st_size;
#endif
    return -1;
}

static bool fios_resolve(const char* path, char* out, size_t out_sz) {
    if (!path || !path[0]) return false;
    return wd2_vfs_resolve(path, out, out_sz) != NULL;
}

int32_t sceFiosInitialize(const void* params) {
    (void)params;
    return SCE_OK;
}

static int32_t fios_Terminate_locked(void) {
    for (int i = FIOS_HANDLE_BASE; i < FIOS_MAX_FH; i++) {
        if (g_fh[i].used) fios_free_fh(i);
    }
    for (int i = FIOS_HANDLE_BASE; i < FIOS_MAX_DH; i++) {
        if (g_dh[i].used) {
            if (g_dh[i].dir) closedir(g_dh[i].dir);
            g_dh[i].dir = NULL;
            g_dh[i].used = false;
        }
    }
    memset(g_ops, 0, sizeof(g_ops));
    return SCE_OK;
}

static int32_t fios_FHOpenSync_locked(const SceFiosOpAttr* attr, SceFiosFH* out_fh, const char* path,
                          const SceFiosOpenParams* open_params) {
    (void)attr;
    if (!out_fh || !path || !path[0]) {
        fios_log("FHOpenSync invalid args path=%s", path ? path : "(null)");
        return SCE_FIOS_ERROR_INVALID_ARGUMENT;
    }
    if (open_params) {
        uint32_t flags = open_params->flagsPacked & 0xFFFFu;
        if (flags & (SCE_FIOS_O_WRITE | SCE_FIOS_O_APPEND | SCE_FIOS_O_CREAT | SCE_FIOS_O_TRUNC)) {
            fios_log("FHOpenSync write flags=%#x path=%s", flags, path);
            return SCE_FIOS_ERROR_NOT_SUPPORTED;
        }
    }
    char resolved[WD2_SPLIT_PATH_MAX];
    if (!fios_resolve(path, resolved, sizeof(resolved))) {
        fios_log("FHOpenSync resolve-fail path=%s", path);
        return SCE_FIOS_ERROR_INVALID_ARGUMENT;
    }
    Wd2SplitFile* sf = (Wd2SplitFile*)calloc(1, sizeof(*sf));
    if (!sf) return SCE_FIOS_ERROR_IO;
    if (!wd2_split_open(sf, resolved)) {
        fios_log("FHOpenSync not-found path=%s resolved=%s", path, resolved);
        free(sf);
        return SCE_FIOS_ERROR_NOT_FOUND;
    }
    int idx = fios_alloc_fh(sf);
    if (idx < 0) {
        wd2_split_close(sf);
        free(sf);
        return SCE_FIOS_ERROR_IO;
    }
    *out_fh = idx;
    fios_log("FHOpenSync path=%s resolved=%s -> fh=%d size=%lld", path, resolved, idx,
             (long long)wd2_split_size(sf));
    return SCE_OK;
}

static int32_t fios_FHCloseSync_locked(const SceFiosOpAttr* attr, SceFiosFH fh) {
    (void)attr;
    if (!fios_lookup_fh(fh)) return SCE_FIOS_ERROR_BAD_HANDLE;
    fios_free_fh(fh);
    return SCE_OK;
}

int32_t sceFiosFHClose(const SceFiosOpAttr* attr, SceFiosFH fh) {
    return sceFiosFHCloseSync(attr, fh);
}

static SceFiosSize fios_FHReadSync_locked(const SceFiosOpAttr* attr, SceFiosFH fh, void* buf, SceFiosSize size) {
    (void)attr;
    Wd2SplitFile* sf = fios_lookup_fh(fh);
    if (!sf || size < 0 || (!buf && size > 0)) return SCE_FIOS_ERROR_INVALID_ARGUMENT;
    int64_t r = wd2_split_read(sf, buf, (size_t)size);
    if (r < 0) return SCE_FIOS_ERROR_IO;
    static int read_logs = 0;
    if (read_logs < 64) {
        read_logs++;
        fios_log("FHReadSync fh=%d buf=%p size=%lld -> %lld pos=%lld", fh, buf, (long long)size,
                 (long long)r, (long long)wd2_split_tell(sf));
    }
    return r;
}

int32_t sceFiosFHWriteSync(const SceFiosOpAttr* attr, SceFiosFH fh, const void* buf, SceFiosSize size) {
    (void)attr;
    (void)fh;
    (void)buf;
    (void)size;
    return SCE_FIOS_ERROR_NOT_SUPPORTED;
}

static SceFiosOffset fios_FHSeek_locked(SceFiosFH fh, SceFiosOffset offset, SceFiosWhence whence) {
    Wd2SplitFile* sf = fios_lookup_fh(fh);
    if (!sf) return SCE_FIOS_ERROR_BAD_HANDLE;
    int64_t r = wd2_split_seek(sf, offset, (int)whence);
    if (r < 0) return SCE_FIOS_ERROR_INVALID_ARGUMENT;
    return r;
}

static SceFiosOffset fios_FHTell_locked(SceFiosFH fh) {
    Wd2SplitFile* sf = fios_lookup_fh(fh);
    if (!sf) return SCE_FIOS_ERROR_BAD_HANDLE;
    return wd2_split_tell(sf);
}

static SceFiosSize fios_FHGetSize_locked(SceFiosFH fh) {
    Wd2SplitFile* sf = fios_lookup_fh(fh);
    if (!sf) return SCE_FIOS_ERROR_BAD_HANDLE;
    return (SceFiosSize)wd2_split_size(sf);
}

static int32_t fios_FHSyncSync_locked(const SceFiosOpAttr* attr, SceFiosFH fh) {
    (void)attr;
    return fios_lookup_fh(fh) ? SCE_OK : SCE_FIOS_ERROR_BAD_HANDLE;
}

static SceFiosOp fios_FHPread_locked(const SceFiosOpAttr* attr, SceFiosFH fh, void* buf, SceFiosSize size,
                         SceFiosOffset offset) {
    (void)attr;
    Wd2SplitFile* sf = fios_lookup_fh(fh);
    if (!sf || size < 0 || offset < 0 || (!buf && size > 0)) return SCE_FIOS_ERROR_INVALID_ARGUMENT;
    uint64_t saved_pos = sf->pos;
    int64_t r = wd2_split_seek(sf, offset, 0);
    if (r >= 0) r = wd2_split_read(sf, buf, (size_t)size);
    sf->pos = saved_pos;
    static int pread_logs = 0;
    if (pread_logs < 64) {
        pread_logs++;
        fios_log("FHPread fh=%d offset=%lld size=%lld -> %lld", fh, (long long)offset, (long long)size,
                 (long long)r);
    }
    if (r < 0) return fios_op_create(SCE_FIOS_ERROR_IO, 0);
    return fios_op_create(SCE_OK, r);
}

SceFiosOp sceFiosFHPwrite(const SceFiosOpAttr* attr, SceFiosFH fh, const void* buf, SceFiosSize size,
                          SceFiosOffset offset) {
    (void)attr;
    (void)fh;
    (void)buf;
    (void)size;
    (void)offset;
    return SCE_FIOS_ERROR_NOT_SUPPORTED;
}

static int32_t fios_OpWait_locked(SceFiosOp op) {
    FiosOpSlot* slot = fios_op_lookup(op);
    if (!slot) return SCE_FIOS_ERROR_BAD_HANDLE;
    return slot->status;
}

static int32_t fios_OpDelete_locked(SceFiosOp op) {
    FiosOpSlot* slot = fios_op_lookup(op);
    if (!slot) return SCE_FIOS_ERROR_BAD_HANDLE;
    memset(slot, 0, sizeof(*slot));
    return SCE_OK;
}

static SceFiosSize fios_OpGetActualCount_locked(SceFiosOp op) {
    FiosOpSlot* slot = fios_op_lookup(op);
    if (!slot) return SCE_FIOS_ERROR_BAD_HANDLE;
    return (SceFiosSize)slot->actual_count;
}

static int32_t fios_OpCancel_locked(SceFiosOp op) {
    FiosOpSlot* slot = fios_op_lookup(op);
    if (!slot) return SCE_FIOS_ERROR_BAD_HANDLE;
    slot->status = SCE_FIOS_ERROR_NOT_SUPPORTED;
    slot->actual_count = 0;
    return SCE_OK;
}

int32_t sceFiosStatSync(const SceFiosOpAttr* attr, const char* path, SceFiosStat* out_stat) {
    (void)attr;
    if (!path || !out_stat) return SCE_FIOS_ERROR_INVALID_ARGUMENT;
    char resolved[WD2_SPLIT_PATH_MAX];
    if (!fios_resolve(path, resolved, sizeof(resolved))) return SCE_FIOS_ERROR_INVALID_ARGUMENT;
    Wd2SplitInfo info;
    if (!wd2_split_probe(resolved, &info) || !info.exists) {
        fios_log("StatSync not-found path=%s resolved=%s", path, resolved);
        return SCE_FIOS_ERROR_NOT_FOUND;
    }
    memset(out_stat, 0, sizeof(*out_stat));
    out_stat->fileSize = (SceFiosSize)info.size;
    out_stat->mode = 0100644;
    fios_log("StatSync path=%s size=%lld", path, (long long)info.size);
    return SCE_OK;
}

int32_t sceFiosDirectoryCreate(const SceFiosOpAttr* attr, const char* path) {
    (void)attr;
    if (!path) return SCE_FIOS_ERROR_INVALID_ARGUMENT;
    char resolved[WD2_SPLIT_PATH_MAX];
    if (!fios_resolve(path, resolved, sizeof(resolved))) return SCE_FIOS_ERROR_INVALID_ARGUMENT;
    if (WD2_MKDIR(resolved) == 0) return SCE_OK;
    return errno == EEXIST ? SCE_OK : SCE_FIOS_ERROR_IO;
}

int32_t sceFiosFileDeleteSync(const SceFiosOpAttr* attr, const char* path) {
    (void)attr;
    if (!path) return SCE_FIOS_ERROR_INVALID_ARGUMENT;
    char resolved[WD2_SPLIT_PATH_MAX];
    if (!fios_resolve(path, resolved, sizeof(resolved))) return SCE_FIOS_ERROR_INVALID_ARGUMENT;
    return remove(resolved) == 0 ? SCE_OK : SCE_FIOS_ERROR_NOT_FOUND;
}

static int32_t fios_dh_open_impl(SceFiosDH* out_dh, const char* path) {
    if (!out_dh || !path || !path[0]) return SCE_FIOS_ERROR_INVALID_ARGUMENT;
    char resolved[WD2_SPLIT_PATH_MAX];
    if (!fios_resolve(path, resolved, sizeof(resolved))) return SCE_FIOS_ERROR_INVALID_ARGUMENT;
    DIR* dir = opendir(resolved);
    if (!dir) {
        fios_log("DHOpenSync not-found path=%s resolved=%s", path, resolved);
        return SCE_FIOS_ERROR_NOT_FOUND;
    }
    for (int i = FIOS_HANDLE_BASE; i < FIOS_MAX_DH; i++) {
        if (!g_dh[i].used) {
            g_dh[i].used = true;
            g_dh[i].dir = dir;
            if (strlen(resolved) >= sizeof(g_dh[i].path)) {
                closedir(dir);
                g_dh[i].dir = NULL;
                g_dh[i].used = false;
                return SCE_FIOS_ERROR_INVALID_ARGUMENT;
            }
            strcpy(g_dh[i].path, resolved);
            *out_dh = i;
            fios_log("DHOpenSync path=%s resolved=%s -> dh=%d", path, resolved, i);
            return SCE_OK;
        }
    }
    closedir(dir);
    return SCE_FIOS_ERROR_IO;
}

static int32_t fios_DHOpenSync_locked(const SceFiosOpAttr* attr, SceFiosDH* out_dh, const char* path, SceFiosBuffer buf) {
    (void)attr;
    (void)buf;
    return fios_dh_open_impl(out_dh, path);
}

SceFiosOp sceFiosDHOpen(const SceFiosOpAttr* attr, SceFiosDH* out_dh, const char* path, SceFiosBuffer buf) {
    int32_t r = sceFiosDHOpenSync(attr, out_dh, path, buf);
    if (r < 0) return r;
    pthread_mutex_lock(&g_fios_lock);
    SceFiosOp op = fios_op_create(SCE_OK, 0);
    pthread_mutex_unlock(&g_fios_lock);
    fios_op_notify(attr, op, SCE_OK);
    return op;
}

static int32_t fios_DHCloseSync_locked(const SceFiosOpAttr* attr, SceFiosDH dh) {
    (void)attr;
    if (dh < FIOS_HANDLE_BASE || dh >= FIOS_MAX_DH || !g_dh[dh].used) return SCE_FIOS_ERROR_BAD_HANDLE;
    if (g_dh[dh].dir) closedir(g_dh[dh].dir);
    g_dh[dh].dir = NULL;
    g_dh[dh].used = false;
    return SCE_OK;
}

static int32_t fios_DHReadSync_locked(const SceFiosOpAttr* attr, SceFiosDH dh, SceFiosDirEntry* out_entry) {
    (void)attr;
    if (!out_entry) return SCE_FIOS_ERROR_INVALID_ARGUMENT;
    if (dh < FIOS_HANDLE_BASE || dh >= FIOS_MAX_DH || !g_dh[dh].used || !g_dh[dh].dir) {
        return SCE_FIOS_ERROR_BAD_HANDLE;
    }
    struct dirent* de = NULL;
    do {
        de = readdir(g_dh[dh].dir);
        if (!de) return SCE_FIOS_ERROR_END_OF_DIR;
    } while (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0);

    fios_log("DHReadSync dh=%d entry=%s/%s", dh, g_dh[dh].path, de->d_name);
    memset(out_entry, 0, sizeof(*out_entry));
    int n = snprintf(out_entry->fullPath, sizeof(out_entry->fullPath), "%s/%s", g_dh[dh].path, de->d_name);
    if (n <= 0 || (size_t)n >= sizeof(out_entry->fullPath)) return SCE_FIOS_ERROR_IO;
    size_t name_len = strlen(de->d_name);
    out_entry->fullPathLength = (uint16_t)n;
    out_entry->nameLength = (uint16_t)name_len;
    out_entry->offsetToName = (uint16_t)((size_t)n - name_len);
    int64_t size = fios_stat_size(out_entry->fullPath);
    out_entry->fileSize = size >= 0 ? (SceFiosSize)size : 0;
    return SCE_OK;
}

/* ---- public entry points: the *_locked bodies above under g_fios_lock ---- */

int32_t sceFiosTerminate(void) {
    pthread_mutex_lock(&g_fios_lock);
    int32_t r = fios_Terminate_locked();
    pthread_mutex_unlock(&g_fios_lock);
    return r;
}

int32_t sceFiosFHOpenSync(const SceFiosOpAttr* attr, SceFiosFH* out_fh, const char* path,
                          const SceFiosOpenParams* open_params) {
    pthread_mutex_lock(&g_fios_lock);
    int32_t r = fios_FHOpenSync_locked(attr, out_fh, path, open_params);
    pthread_mutex_unlock(&g_fios_lock);
    return r;
}

int32_t sceFiosFHCloseSync(const SceFiosOpAttr* attr, SceFiosFH fh) {
    pthread_mutex_lock(&g_fios_lock);
    int32_t r = fios_FHCloseSync_locked(attr, fh);
    pthread_mutex_unlock(&g_fios_lock);
    return r;
}

SceFiosSize sceFiosFHReadSync(const SceFiosOpAttr* attr, SceFiosFH fh, void* buf, SceFiosSize size) {
    pthread_mutex_lock(&g_fios_lock);
    SceFiosSize r = fios_FHReadSync_locked(attr, fh, buf, size);
    pthread_mutex_unlock(&g_fios_lock);
    return r;
}

SceFiosOffset sceFiosFHSeek(SceFiosFH fh, SceFiosOffset offset, SceFiosWhence whence) {
    pthread_mutex_lock(&g_fios_lock);
    SceFiosOffset r = fios_FHSeek_locked(fh, offset, whence);
    pthread_mutex_unlock(&g_fios_lock);
    return r;
}

SceFiosOffset sceFiosFHTell(SceFiosFH fh) {
    pthread_mutex_lock(&g_fios_lock);
    SceFiosOffset r = fios_FHTell_locked(fh);
    pthread_mutex_unlock(&g_fios_lock);
    return r;
}

SceFiosSize sceFiosFHGetSize(SceFiosFH fh) {
    pthread_mutex_lock(&g_fios_lock);
    SceFiosSize r = fios_FHGetSize_locked(fh);
    pthread_mutex_unlock(&g_fios_lock);
    return r;
}

int32_t sceFiosFHSyncSync(const SceFiosOpAttr* attr, SceFiosFH fh) {
    pthread_mutex_lock(&g_fios_lock);
    int32_t r = fios_FHSyncSync_locked(attr, fh);
    pthread_mutex_unlock(&g_fios_lock);
    return r;
}

SceFiosOp sceFiosFHPread(const SceFiosOpAttr* attr, SceFiosFH fh, void* buf, SceFiosSize size,
                         SceFiosOffset offset) {
    pthread_mutex_lock(&g_fios_lock);
    SceFiosOp op = fios_FHPread_locked(attr, fh, buf, size, offset);
    int32_t err = op >= 0 ? fios_OpWait_locked(op) : SCE_OK;
    pthread_mutex_unlock(&g_fios_lock);
    fios_op_notify(attr, op, err);
    return op;
}

int32_t sceFiosOpWait(SceFiosOp op) {
    pthread_mutex_lock(&g_fios_lock);
    int32_t r = fios_OpWait_locked(op);
    pthread_mutex_unlock(&g_fios_lock);
    return r;
}

int32_t sceFiosOpDelete(SceFiosOp op) {
    pthread_mutex_lock(&g_fios_lock);
    int32_t r = fios_OpDelete_locked(op);
    pthread_mutex_unlock(&g_fios_lock);
    return r;
}

SceFiosSize sceFiosOpGetActualCount(SceFiosOp op) {
    pthread_mutex_lock(&g_fios_lock);
    SceFiosSize r = fios_OpGetActualCount_locked(op);
    pthread_mutex_unlock(&g_fios_lock);
    return r;
}

int32_t sceFiosOpCancel(SceFiosOp op) {
    pthread_mutex_lock(&g_fios_lock);
    int32_t r = fios_OpCancel_locked(op);
    pthread_mutex_unlock(&g_fios_lock);
    return r;
}

int32_t sceFiosDHOpenSync(const SceFiosOpAttr* attr, SceFiosDH* out_dh, const char* path, SceFiosBuffer buf) {
    pthread_mutex_lock(&g_fios_lock);
    int32_t r = fios_DHOpenSync_locked(attr, out_dh, path, buf);
    pthread_mutex_unlock(&g_fios_lock);
    return r;
}

int32_t sceFiosDHCloseSync(const SceFiosOpAttr* attr, SceFiosDH dh) {
    pthread_mutex_lock(&g_fios_lock);
    int32_t r = fios_DHCloseSync_locked(attr, dh);
    pthread_mutex_unlock(&g_fios_lock);
    return r;
}

int32_t sceFiosDHReadSync(const SceFiosOpAttr* attr, SceFiosDH dh, SceFiosDirEntry* out_entry) {
    pthread_mutex_lock(&g_fios_lock);
    int32_t r = fios_DHReadSync_locked(attr, dh, out_entry);
    pthread_mutex_unlock(&g_fios_lock);
    return r;
}
