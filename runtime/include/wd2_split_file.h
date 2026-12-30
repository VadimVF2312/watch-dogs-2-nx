#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * FAT32 split-file layer.
 *
 * FAT32 cannot store files larger than 4 GiB - 1 byte. tools/split_fat32.py
 * splits oversized game files into <name>.part000, <name>.part001, ... plus
 * a text manifest <name>.wd2split. This layer opens the manifest (or a plain
 * unsplit file) and presents the parts as one contiguous virtual file with
 * the original path, size and contents, so the runtime / Fios2 shim can hand
 * the game a single logical file.
 *
 * Manifest format (styles: LF or CRLF, names contain no spaces):
 *   WD2SPLIT 1
 *   size <total_bytes>
 *   chunk_size <bytes>
 *   sha256 <hex>
 *   parts <n>
 *   part <index> <part_filename> <part_bytes> <hex_sha256_optional>
 */

#define WD2_SPLIT_MANIFEST_SUFFIX ".wd2split"
#define WD2_SPLIT_MAX_PARTS 16
#define WD2_SPLIT_PATH_MAX 1024

typedef struct Wd2SplitPart {
    uint64_t offset; /* virtual offset of first byte in the merged file */
    uint64_t size;
    char path[WD2_SPLIT_PATH_MAX];
} Wd2SplitPart;

typedef struct Wd2SplitFile {
    bool is_open;
    bool is_split; /* true when backed by a manifest + parts */
    uint64_t size;
    uint32_t part_count;
    Wd2SplitPart parts[WD2_SPLIT_MAX_PARTS];
    uint64_t pos;
    int32_t current_part; /* -1 if no part FILE* is open */
    uint64_t fp_pos;      /* current offset of fp, UINT64_MAX if unknown */
    FILE* fp;
    int last_error;       /* 0 ok, -1 bad argument/seek, -2 open, -3 read */
} Wd2SplitFile;

typedef struct Wd2SplitInfo {
    bool exists;
    bool is_split;
    uint64_t size;
    uint32_t part_count;
} Wd2SplitInfo;

/* Stats a path. Recognizes <path>.wd2split manifests, otherwise stats a
 * regular file. Returns true if the path (split or single) exists. */
bool wd2_split_probe(const char* path, Wd2SplitInfo* out);

/* Opens a split file (if <path>.wd2split exists) or a regular file. */
bool wd2_split_open(Wd2SplitFile* sf, const char* path);
void wd2_split_close(Wd2SplitFile* sf);

/* Reads up to n bytes at the current position. Returns bytes read (0 at EOF)
 * or a negative value on error. Transparently crosses part boundaries. */
int64_t wd2_split_read(Wd2SplitFile* sf, void* buf, size_t n);

/* Seeks with whence 0/1/2 (SEEK_SET/CUR/END). Returns the new absolute offset
 * (>= 0) or -1 on error. */
int64_t wd2_split_seek(Wd2SplitFile* sf, int64_t offset, int whence);

int64_t wd2_split_tell(const Wd2SplitFile* sf);
uint64_t wd2_split_size(const Wd2SplitFile* sf);
bool wd2_split_is_split(const Wd2SplitFile* sf);

#ifdef __cplusplus
}
#endif
