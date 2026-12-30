#define _FILE_OFFSET_BITS 64
#include "wd2_split_file.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) && !defined(__SWITCH__)
#define WD2_FSEEK _fseeki64
#define WD2_FTELL _ftelli64
#else
#define WD2_FSEEK fseeko
#define WD2_FTELL ftello
#endif

static char* next_token(char** cursor) {
    char* p = *cursor;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p == '\0') {
        *cursor = p;
        return NULL;
    }
    char* start = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    if (*p) {
        *p = '\0';
        p++;
    }
    *cursor = p;
    return start;
}

static void split_dirname(const char* path, char* out, size_t cap) {
    const char* slash = NULL;
    const char* p;
    if (!path || cap == 0) return;
    for (p = path; *p; p++) {
        if (*p == '/' || *p == '\\') slash = p;
    }
    if (!slash) {
        out[0] = '.';
        out[1] = '\0';
        return;
    }
    size_t n = (size_t)(slash - path);
    if (n == 0) n = 1; /* root */
    if (n >= cap) n = cap - 1;
    memcpy(out, path, n);
    out[n] = '\0';
}

static bool split_join(const char* dir, const char* name, char* out, size_t cap) {
    int n;
    if (!dir || !dir[0] || strcmp(dir, ".") == 0) {
        n = snprintf(out, cap, "%s", name);
    } else {
        size_t dl = strlen(dir);
        if (dir[dl - 1] == '/' || dir[dl - 1] == '\\') {
            n = snprintf(out, cap, "%s%s", dir, name);
        } else {
            n = snprintf(out, cap, "%s/%s", dir, name);
        }
    }
    return n > 0 && (size_t)n < cap;
}

static bool split_valid_part_name(const char* name) {
    if (!name || !name[0]) return false;
    if (strstr(name, "..") != NULL) return false;
    for (const char* p = name; *p; p++) {
        if (*p == '/' || *p == '\\' || *p == ':') return false;
    }
    return true;
}

static bool split_manifest_path(const char* base_path, char* out, size_t cap) {
    int n = snprintf(out, cap, "%s%s", base_path, WD2_SPLIT_MANIFEST_SUFFIX);
    return n > 0 && (size_t)n < cap;
}

/* Parses and validates a manifest into *sf (without opening any parts).
 * Returns true only if the manifest is complete and self-consistent. */
static bool split_load_manifest(Wd2SplitFile* sf, const char* base_path) {
    char mpath[WD2_SPLIT_PATH_MAX + 32];
    if (!split_manifest_path(base_path, mpath, sizeof(mpath))) return false;
    FILE* f = fopen(mpath, "rb");
    if (!f) return false;

    char line[1400];
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return false;
    }
    {
        char* p = line;
        char* t0 = next_token(&p);
        char* t1 = next_token(&p);
        char* t2 = next_token(&p);
        if (!t0 || !t1 || strcmp(t0, "WD2SPLIT") != 0 || strcmp(t1, "1") != 0 || t2 != NULL) {
            fclose(f);
            return false;
        }
    }

    char dir[WD2_SPLIT_PATH_MAX];
    split_dirname(base_path, dir, sizeof(dir));

    bool ok = true;
    bool have_size = false;
    bool have_parts = false;
    uint64_t total_size = 0;
    uint64_t running = 0;
    uint32_t declared_parts = 0;
    uint32_t seen_parts = 0;

    while (ok && fgets(line, sizeof(line), f)) {
        char* p = line;
        char* key = next_token(&p);
        if (!key) continue;
        if (strcmp(key, "size") == 0) {
            char* v = next_token(&p);
            char* endp = NULL;
            if (!v) {
                ok = false;
                break;
            }
            total_size = strtoull(v, &endp, 10);
            if (!endp || *endp != '\0') {
                ok = false;
                break;
            }
            have_size = true;
        } else if (strcmp(key, "parts") == 0) {
            char* v = next_token(&p);
            char* endp = NULL;
            if (!v) {
                ok = false;
                break;
            }
            unsigned long n = strtoul(v, &endp, 10);
            if (!endp || *endp != '\0' || n == 0 || n > WD2_SPLIT_MAX_PARTS) {
                ok = false;
                break;
            }
            declared_parts = (uint32_t)n;
            have_parts = true;
        } else if (strcmp(key, "part") == 0) {
            char* idx_s = next_token(&p);
            char* name = next_token(&p);
            char* size_s = next_token(&p);
            char* endp = NULL;
            if (!idx_s || !name || !size_s) {
                ok = false;
                break;
            }
            if (seen_parts >= WD2_SPLIT_MAX_PARTS) {
                ok = false;
                break;
            }
            unsigned long idx = strtoul(idx_s, &endp, 10);
            if (!endp || *endp != '\0' || idx != (unsigned long)seen_parts) {
                ok = false;
                break;
            }
            if (!split_valid_part_name(name)) {
                ok = false;
                break;
            }
            uint64_t psize = strtoull(size_s, &endp, 10);
            if (!endp || *endp != '\0' || psize == 0) {
                ok = false;
                break;
            }
            Wd2SplitPart* part = &sf->parts[seen_parts];
            part->offset = running;
            part->size = psize;
            if (!split_join(dir, name, part->path, sizeof(part->path))) {
                ok = false;
                break;
            }
            running += psize;
            seen_parts++;
        }
        /* chunk_size and sha256 lines are informational for the runtime. */
    }
    fclose(f);

    if (!ok || !have_size || !have_parts || seen_parts == 0 || seen_parts != declared_parts ||
        running != total_size) {
        return false;
    }

    sf->is_open = true;
    sf->is_split = true;
    sf->size = total_size;
    sf->part_count = seen_parts;
    sf->pos = 0;
    sf->current_part = -1;
    sf->fp_pos = UINT64_MAX;
    sf->fp = NULL;
    sf->last_error = 0;
    return true;
}

bool wd2_split_probe(const char* path, Wd2SplitInfo* out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!path || !path[0]) return false;

    char mpath[WD2_SPLIT_PATH_MAX + 32];
    if (split_manifest_path(path, mpath, sizeof(mpath))) {
        FILE* f = fopen(mpath, "rb");
        if (f) {
            char line[512];
            bool have_size = false, have_parts = false, ok = true;
            uint64_t total = 0, running = 0;
            uint32_t declared = 0, seen = 0;
            if (fgets(line, sizeof(line), f)) {
                char* p = line;
                char* t0 = next_token(&p);
                char* t1 = next_token(&p);
                if (!t0 || !t1 || strcmp(t0, "WD2SPLIT") != 0 || strcmp(t1, "1") != 0) ok = false;
                while (ok && fgets(line, sizeof(line), f)) {
                    p = line;
                    char* key = next_token(&p);
                    if (!key) continue;
                    if (strcmp(key, "size") == 0) {
                        char* v = next_token(&p);
                        if (!v) { ok = false; break; }
                        total = strtoull(v, NULL, 10);
                        have_size = true;
                    } else if (strcmp(key, "parts") == 0) {
                        char* v = next_token(&p);
                        unsigned long n = v ? strtoul(v, NULL, 10) : 0;
                        if (n == 0 || n > WD2_SPLIT_MAX_PARTS) { ok = false; break; }
                        declared = (uint32_t)n;
                        have_parts = true;
                    } else if (strcmp(key, "part") == 0) {
                        char* idx_s = next_token(&p);
                        char* name = next_token(&p);
                        char* size_s = next_token(&p);
                        if (!idx_s || !name || !size_s || !split_valid_part_name(name)) { ok = false; break; }
                        unsigned long idx = strtoul(idx_s, NULL, 10);
                        if (idx != (unsigned long)seen) { ok = false; break; }
                        uint64_t psize = strtoull(size_s, NULL, 10);
                        if (psize == 0) { ok = false; break; }
                        running += psize;
                        seen++;
                    }
                }
            } else {
                ok = false;
            }
            fclose(f);
            if (ok && have_size && have_parts && seen == declared && seen > 0 && running == total) {
                out->exists = true;
                out->is_split = true;
                out->size = total;
                out->part_count = seen;
                return true;
            }
        }
    }

    FILE* f = fopen(path, "rb");
    if (!f) return false;
    bool ok = true;
    uint64_t size = 0;
    if (WD2_FSEEK(f, 0, SEEK_END) == 0) {
        int64_t end = WD2_FTELL(f);
        if (end >= 0) size = (uint64_t)end;
        else ok = false;
    } else {
        ok = false;
    }
    fclose(f);
    if (!ok) return false;
    out->exists = true;
    out->is_split = false;
    out->size = size;
    out->part_count = 1;
    return true;
}

bool wd2_split_open(Wd2SplitFile* sf, const char* path) {
    if (!sf || !path || !path[0]) return false;
    memset(sf, 0, sizeof(*sf));
    sf->current_part = -1;
    sf->fp_pos = UINT64_MAX;

    if (split_load_manifest(sf, path)) return true;

    /* Not split (or invalid manifest): fall back to a regular file. */
    memset(sf, 0, sizeof(*sf));
    sf->current_part = -1;
    sf->fp_pos = UINT64_MAX;

    if (strlen(path) >= sizeof(sf->parts[0].path)) {
        sf->last_error = -1;
        return false;
    }
    FILE* f = fopen(path, "rb");
    if (!f) {
        sf->last_error = -2;
        return false;
    }
    if (WD2_FSEEK(f, 0, SEEK_END) != 0) {
        fclose(f);
        sf->last_error = -2;
        return false;
    }
    int64_t end = WD2_FTELL(f);
    fclose(f);
    if (end < 0) {
        sf->last_error = -2;
        return false;
    }

    strcpy(sf->parts[0].path, path);
    sf->parts[0].offset = 0;
    sf->parts[0].size = (uint64_t)end;
    sf->part_count = 1;
    sf->size = (uint64_t)end;
    sf->is_split = false;
    sf->is_open = true;
    sf->pos = 0;
    return true;
}

void wd2_split_close(Wd2SplitFile* sf) {
    if (!sf) return;
    if (sf->fp) {
        fclose(sf->fp);
        sf->fp = NULL;
    }
    sf->current_part = -1;
    sf->fp_pos = UINT64_MAX;
    sf->is_open = false;
}

static bool split_select_part(Wd2SplitFile* sf, uint32_t idx) {
    if (idx >= sf->part_count) return false;
    if (sf->fp && sf->current_part == (int32_t)idx) return true;
    if (sf->fp) {
        fclose(sf->fp);
        sf->fp = NULL;
        sf->current_part = -1;
        sf->fp_pos = UINT64_MAX;
    }
    sf->fp = fopen(sf->parts[idx].path, "rb");
    if (!sf->fp) {
        sf->last_error = -3;
        return false;
    }
    sf->current_part = (int32_t)idx;
    sf->fp_pos = UINT64_MAX;
    return true;
}

int64_t wd2_split_read(Wd2SplitFile* sf, void* buf, size_t n) {
    if (!sf || !sf->is_open || (!buf && n > 0)) return -1;
    if (sf->pos >= sf->size || n == 0) return 0;
    if ((uint64_t)n > sf->size - sf->pos) n = (size_t)(sf->size - sf->pos);

    uint8_t* out = (uint8_t*)buf;
    size_t total = 0;
    sf->last_error = 0;
    while (total < n) {
        uint32_t idx = 0;
        while (idx < sf->part_count && sf->pos >= sf->parts[idx].offset + sf->parts[idx].size) {
            idx++;
        }
        if (idx >= sf->part_count) break;
        const Wd2SplitPart* part = &sf->parts[idx];
        if (!split_select_part(sf, idx)) {
            return total > 0 ? (int64_t)total : -1;
        }
        uint64_t in_part = sf->pos - part->offset;
        uint64_t avail = part->size - in_part;
        size_t want = n - total;
        if ((uint64_t)want > avail) want = (size_t)avail;
        if (sf->fp_pos != in_part) {
            if (WD2_FSEEK(sf->fp, (int64_t)in_part, SEEK_SET) != 0) {
                sf->last_error = -3;
                return total > 0 ? (int64_t)total : -1;
            }
            sf->fp_pos = in_part;
        }
        size_t got = fread(out + total, 1, want, sf->fp);
        if (got == 0) {
            if (total == 0) sf->last_error = -3;
            break;
        }
        sf->fp_pos += got;
        sf->pos += got;
        total += got;
        if (got < want) break;
    }
    return (int64_t)total;
}

int64_t wd2_split_seek(Wd2SplitFile* sf, int64_t offset, int whence) {
    if (!sf || !sf->is_open) return -1;
    int64_t base;
    switch (whence) {
        case 0: base = 0; break;                  /* SEEK_SET */
        case 1: base = (int64_t)sf->pos; break;   /* SEEK_CUR */
        case 2: base = (int64_t)sf->size; break;  /* SEEK_END */
        default:
            sf->last_error = -1;
            return -1;
    }
    if ((offset > 0 && base > INT64_MAX - offset) || (offset < 0 && base < -offset)) {
        sf->last_error = -1;
        return -1;
    }
    int64_t new_pos = base + offset;
    if (new_pos < 0 || (uint64_t)new_pos > sf->size) {
        sf->last_error = -1;
        return -1;
    }
    sf->pos = (uint64_t)new_pos;
    sf->last_error = 0;
    return new_pos;
}

int64_t wd2_split_tell(const Wd2SplitFile* sf) {
    if (!sf || !sf->is_open) return -1;
    return (int64_t)sf->pos;
}

uint64_t wd2_split_size(const Wd2SplitFile* sf) {
    if (!sf || !sf->is_open) return 0;
    return sf->size;
}

bool wd2_split_is_split(const Wd2SplitFile* sf) {
    return sf && sf->is_open && sf->is_split;
}
