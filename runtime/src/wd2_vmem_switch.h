/*
 * Horizon backend of wd2_vmem.c.
 *
 * Homebrew receives all its memory as one heap, so nothing is left for
 * svcMapPhysicalMemory. Instead a pool is taken from the heap and its pages are
 * mapped at the guest's addresses with svcMapProcessCodeMemory, which accepts any
 * address of the process; svcSetProcessMemoryPermission then makes them ordinary
 * read-write memory. While mapped, the pool page itself is inaccessible.
 */
#include <malloc.h>
#include <sched.h>
#include <switch.h>

#define PAGE WD2_VMEM_PAGE
#define POOL_MAX (3ull << 30)
#define POOL_MIN (64ull << 20)
#define HOST_RESERVE (640ull << 20) /* left to malloc: thread stacks, file buffers, tables */

static u8* g_pool;
static u32 g_pool_pages, g_pool_used, g_pool_peak, g_pool_next;
static u8* g_pool_busy; /* one byte per pool page */
static u32* g_backing;  /* per arena page: pool page + 1, 0 when not mapped */
static Handle g_process;

static void sw_report(const char* what, Result r, u64 a, u64 len) {
    fprintf(stderr, "[vmem] %s failed: %#x at %#llx +%#llx\n", what, r, (unsigned long long)a, (unsigned long long)len);
}

static int sw_take_pool(void) {
    u64 total = 0, used = 0;
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    for (u64 size = POOL_MAX; size >= POOL_MIN; size -= 32ull << 20) {
        void* spare = malloc(HOST_RESERVE);
        void* p = spare ? memalign(0x200000, size) : NULL;
        free(spare);
        if (!p && size < 2 * HOST_RESERVE) p = memalign(0x200000, size); /* applet mode: share what there is */
        if (!p) continue;
        g_pool = p;
        g_pool_pages = (u32)(size / PAGE);
        g_pool_busy = calloc(g_pool_pages, 1);
        fprintf(stderr, "[vmem] pool %llu MB; process memory %llu MB, used %llu MB\n", (unsigned long long)(size >> 20),
                (unsigned long long)(total >> 20), (unsigned long long)(used >> 20));
        return g_pool_busy != NULL;
    }
    fprintf(stderr, "[vmem] no memory for the pool: %llu MB in total\n", (unsigned long long)(total >> 20));
    return 0;
}

/* Picks a free range of addresses, 2 MiB aligned, and keeps libnx out of it. */
static u64 sw_place(u64 size) {
    if (!sw_take_pool()) return 0;
    g_backing = calloc(size / PAGE, sizeof *g_backing);
    if (!g_backing) return 0;
    g_process = envGetOwnProcessHandle();
    if (g_process == INVALID_HANDLE) g_process = CUR_PROCESS_HANDLE;
    virtmemLock();
    void* p = virtmemFindAslr(size + 0x200000, 0x200000);
    u64 at = p ? up((u64)p, 0x200000) : 0;
    if (at && !virtmemAddReservation((void*)at, size)) at = 0;
    virtmemUnlock();
    if (!at) fprintf(stderr, "[vmem] no free range of %llu MB\n", (unsigned long long)(size >> 20));
    return at;
}

static void sw_unmap(u64 a, u64 len) {
    u32* b = &g_backing[(a - g_lo) / PAGE];
    const u32 n = (u32)(len / PAGE);
    for (u32 i = 0; i < n;) {
        if (!b[i]) { i++; continue; }
        u32 k = 1;
        while (i + k < n && b[i + k] == b[i] + k) k++;
        const u32 page = b[i] - 1;
        const Result r = svcUnmapProcessCodeMemory(g_process, a + i * PAGE, (u64)g_pool + page * PAGE, k * PAGE);
        if (R_FAILED(r)) sw_report("unmap", r, a + i * PAGE, k * PAGE); /* the pages stay lost */
        else {
            memset(&g_pool_busy[page], 0, k);
            g_pool_used -= k;
        }
        memset(&b[i], 0, k * sizeof *b);
        i += k;
    }
}

/* Next free run of at most want pages, searching from g_pool_next. */
static u32 sw_run(u32 want, u32* page) {
    for (u32 seen = 0; seen < g_pool_pages;) {
        if (g_pool_next >= g_pool_pages) g_pool_next = 0;
        const u8* p = g_pool_busy + g_pool_next;
        const u8* end = g_pool_busy + g_pool_pages;
        const u8* q = memchr(p, 0, (size_t)(end - p));
        if (!q) { seen += (u32)(end - p); g_pool_next = 0; continue; }
        const u32 room = (u32)(end - q) < want ? (u32)(end - q) : want;
        const u8* e = memchr(q, 1, room);
        const u32 n = e ? (u32)(e - q) : room;
        *page = (u32)(q - g_pool_busy);
        g_pool_next = *page + n;
        return n;
    }
    return 0;
}

static int sw_map(u64 a, u64 len) {
    const u32 n = (u32)(len / PAGE);
    if (n > g_pool_pages - g_pool_used) {
        fprintf(stderr, "[vmem] pool is full: %u of %u MB in use, %u KB wanted\n", g_pool_used / 64, g_pool_pages / 64, n * 16);
        return 0;
    }
    for (u32 i = 0; i < n;) {
        u32 page = 0;
        const u32 k = sw_run(n - i, &page);
        if (!k) return 0;
        const u64 at = a + i * PAGE;
        Result r = svcMapProcessCodeMemory(g_process, at, (u64)g_pool + page * PAGE, k * PAGE);
        if (R_FAILED(r)) { sw_report("map", r, at, k * PAGE); return 0; }
        memset(&g_pool_busy[page], 1, k);
        g_pool_used += k;
        for (u32 j = 0; j < k; j++) g_backing[(at - g_lo) / PAGE + j] = page + j + 1;
        r = svcSetProcessMemoryPermission(g_process, at, k * PAGE, Perm_Rw);
        if (R_FAILED(r)) { sw_report("set permission", r, at, k * PAGE); return 0; }
        i += k;
    }
    if (g_pool_used > g_pool_peak) g_pool_peak = g_pool_used;
    memset((void*)a, 0, len);
    return 1; /* on failure the caller unmaps the range */
}
#undef PAGE
