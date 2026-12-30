#include "wd2_savedata.h"
#include "wd2_runtime.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define ERROR_PARAMETER ((int32_t)0x809F0000)
#define ERROR_INTERNAL ((int32_t)0x809F000B)
#define ERROR_MEMORY_NOT_READY ((int32_t)0x809F0012)
#define MAX_SIZE (64u << 20)

typedef struct { uint64_t buffer, size; int64_t offset; } Piece;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t* g_memory;
static uint64_t g_size;
static bool g_dirty;

static uint64_t rd64(const void* p, size_t at) { uint64_t v; memcpy(&v, (const uint8_t*)p + at, 8); return v; }

static bool paths(char* file, char* fresh, size_t n) {
    char dir[1024];
    if (!wd2_vfs_resolve_write("/", dir, sizeof dir) || !wd2_vfs_resolve_write("/savedata_memory.bin", file, n) ||
        !wd2_vfs_resolve_write("/savedata_memory.new", fresh, n)) return false;
    size_t k = strlen(dir);
    while (k > 1 && dir[k - 1] == '/') dir[--k] = 0;
    mkdir(dir, 0777); /* usually exists */
    return true;
}

/* A file that ends early was cut off while it was written. A shorter block than the game
 * asks for is a save of an older setup: the rest stays zero, as on the console. */
static uint64_t load(const char* path) {
    uint64_t stored = 0;
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    if (fread(&stored, 8, 1, f) != 1 || !stored || stored > MAX_SIZE) stored = 0;
    if (stored) {
        const uint64_t n = stored < g_size ? stored : g_size;
        long end = 0;
        if (fseek(f, 0, SEEK_END) || (end = ftell(f)) < 0 || (uint64_t)end != stored + 8 || fseek(f, 8, SEEK_SET) ||
            fread(g_memory, 1, n, f) != n) {
            memset(g_memory, 0, g_size);
            stored = 0;
        }
    }
    fclose(f);
    return stored;
}

int32_t wd2_save_setup(const void* param, void* result) {
    char file[1024], fresh[1024];
    if (!param) return ERROR_PARAMETER;
    const uint64_t size = rd64(param, 8);
    if (!size || size > MAX_SIZE) return ERROR_PARAMETER;
    int32_t r = 0;
    pthread_mutex_lock(&g_lock);
    uint64_t existed = g_memory ? g_size : 0;
    if (size > g_size) {
        uint8_t* m = realloc(g_memory, size);
        if (!m) r = ERROR_INTERNAL;
        else {
            const bool first = !g_memory;
            memset(m + g_size, 0, size - g_size);
            g_memory = m;
            g_size = size;
            if (first && paths(file, fresh, sizeof file) && !(existed = load(file))) existed = load(fresh);
        }
    }
    pthread_mutex_unlock(&g_lock);
    if (!r && result) {
        memset(result, 0, 24);
        memcpy(result, &existed, 8);
    }
    printf("[save] setup of %llu bytes, %llu existed\n", (unsigned long long)size, (unsigned long long)existed);
    return r;
}

static bool inside(const Piece* p) {
    return p->buffer && p->offset >= 0 && (uint64_t)p->offset <= g_size && p->size <= g_size - (uint64_t)p->offset;
}

int32_t wd2_save_get(const void* param) {
    Piece p;
    if (!param) return ERROR_PARAMETER;
    const void* piece = (const void*)(uintptr_t)rd64(param, 8);
    int32_t r = 0;
    pthread_mutex_lock(&g_lock);
    if (!g_memory) r = ERROR_MEMORY_NOT_READY;
    else if (piece) {
        memcpy(&p, piece, sizeof p);
        if (!inside(&p)) r = ERROR_PARAMETER;
        else memcpy((void*)(uintptr_t)p.buffer, g_memory + p.offset, p.size);
    }
    pthread_mutex_unlock(&g_lock);
    return r;
}

/* The title texts and the icon that come along are only for the console's own menus. */
int32_t wd2_save_set(const void* param) {
    Piece p;
    uint32_t count;
    if (!param) return ERROR_PARAMETER;
    const uint8_t* pieces = (const uint8_t*)(uintptr_t)rd64(param, 8);
    memcpy(&count, (const uint8_t*)param + 0x20, 4);
    if (!count) count = 1;
    if (count > 5) return ERROR_PARAMETER;
    int32_t r = 0;
    pthread_mutex_lock(&g_lock);
    if (!g_memory) r = ERROR_MEMORY_NOT_READY;
    for (uint32_t i = 0; pieces && !r && i < count; i++) {
        memcpy(&p, pieces + i * 64, sizeof p);
        if (!inside(&p)) r = ERROR_PARAMETER;
        else {
            memcpy(g_memory + p.offset, (const void*)(uintptr_t)p.buffer, p.size);
            g_dirty = true;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return r;
}

/* The old file stays until the new one is complete. FAT cannot rename over a file. */
int32_t wd2_save_sync(void) {
    char file[1024], fresh[1024];
    int32_t r = 0;
    pthread_mutex_lock(&g_lock);
    if (!g_memory) r = ERROR_MEMORY_NOT_READY;
    else if (g_dirty) {
        FILE* f = paths(file, fresh, sizeof file) ? fopen(fresh, "wb") : NULL;
        bool ok = f && fwrite(&g_size, 8, 1, f) == 1 && fwrite(g_memory, 1, g_size, f) == g_size;
        if (f && fclose(f)) ok = false;
        if (ok) {
            remove(file);
            ok = !rename(fresh, file);
        }
        if (ok) g_dirty = false;
        else r = ERROR_INTERNAL;
        printf("[save] %s\n", ok ? "written" : "cannot write the file");
    }
    pthread_mutex_unlock(&g_lock);
    return r;
}
