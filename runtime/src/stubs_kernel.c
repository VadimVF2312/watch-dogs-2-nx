#define _GNU_SOURCE
#include "orbis_kernel.h"
#include "wd2_runtime.h"
#include "wd2_split_file.h"
#include "wd2_vmem.h"

#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#if defined(__CYGWIN__) || (defined(_WIN32) && !defined(__SWITCH__))
#include <windows.h>
#define WD2_KERNEL_WINDOWS 1
#endif

#if !defined(_WIN32) || defined(__CYGWIN__)
#include <unistd.h>
#endif

/*
 * Minimal host libkernel/libScePosix shim.
 *
 * - Memory APIs allocate real host memory (VirtualAlloc on Windows/Cygwin,
 *   malloc/aligned_alloc elsewhere) so guest code can dereference returned
 *   pointers directly.
 * - File APIs route all read-only opens/stats through wd2_split_file, so
 *   FAT32-split archives are also visible to libkernel/lseek/stat consumers.
 * - Thread/sync APIs are single-threaded approximations for boot tracing.
 */

static int g_errno_value = 0;

static void kernel_set_errno(int e) {
    g_errno_value = e;
#if !defined(WD2_KERNEL_WINDOWS) && !defined(__SWITCH__)
    errno = e;
#endif
}



/* ------------------------------------------------------------------ */
/* time                                                                */
/* ------------------------------------------------------------------ */

static uint64_t kernel_monotonic_ns(void) {
#if defined(__SWITCH__)
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#elif defined(WD2_KERNEL_WINDOWS)
    static LONGLONG freq = 0;
    if (freq == 0) {
        LARGE_INTEGER f;
        if (QueryPerformanceFrequency(&f) && f.QuadPart > 0) freq = f.QuadPart;
        else freq = 1;
    }
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    if (freq == 1) return (uint64_t)c.QuadPart;
    return (uint64_t)(((unsigned __int128)(uint64_t)c.QuadPart * 1000000000ULL) /
                      (uint64_t)freq);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

static uint64_t g_process_start_ns;
static int g_process_start_init = 0;

uint64_t wd2_kernel_get_process_time(void) {
    if (!g_process_start_init) {
        g_process_start_ns = kernel_monotonic_ns();
        g_process_start_init = 1;
    }
    return (kernel_monotonic_ns() - g_process_start_ns) / 1000ULL;
}

int wd2_kernel_clock_gettime(int clock_id, void* ts_ptr) {
    if (!ts_ptr) return -1;
    int64_t* out = (int64_t*)ts_ptr;
    struct timespec ts;
    int host_clock = CLOCK_REALTIME;
    if (clock_id == 4 || clock_id == 5 || clock_id == 2) host_clock = CLOCK_MONOTONIC;
#if defined(WD2_KERNEL_WINDOWS)
    if (host_clock == CLOCK_MONOTONIC) {
        uint64_t ns = kernel_monotonic_ns();
        out[0] = (int64_t)(ns / 1000000000ULL);
        out[1] = (int64_t)(ns % 1000000000ULL);
        return 0;
    }
#endif
    if (clock_gettime(host_clock, &ts) != 0) return -1;
    out[0] = (int64_t)ts.tv_sec;
    out[1] = (int64_t)ts.tv_nsec;
    return 0;
}

int wd2_kernel_gettimeofday(void* tv_ptr) {
    if (!tv_ptr) return -1;
    int64_t* out = (int64_t*)tv_ptr;
#if defined(WD2_KERNEL_WINDOWS)
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t ticks = ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
    /* FILETIME: 100 ns intervals since 1601-01-01 (UTC). */
    ticks -= 116444736000000000ULL;
    uint64_t usec_total = ticks / 10ULL;
    out[0] = (int64_t)(usec_total / 1000000ULL);
    out[1] = (int64_t)(usec_total % 1000000ULL);
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return -1;
    out[0] = (int64_t)ts.tv_sec;
    out[1] = (int64_t)(ts.tv_nsec / 1000);
#endif
    return 0;
}

uint64_t wd2_kernel_get_tsc_frequency(void) {
    return 1600000000ULL;
}

uint64_t wd2_kernel_read_tsc(void) {
    return kernel_monotonic_ns() * 16ULL / 10ULL;
}

int wd2_kernel_usleep(uint32_t usec) {
    (void)usec;
    /*
     * Do not block the host thread here. This shim is used by the boot
     * tracer and by timeout loops (e.g. waiting for a worker flag); host
     * Sleep/usleep calls are slow and on Windows/Cygwin a host sleep may
     * clobber the guest FS base we keep active for TLS accesses. Callers
     * simply observe that the requested interval has elapsed immediately.
     */
    return 0;
}

/* ------------------------------------------------------------------ */
/* memory                                                              */
/* ------------------------------------------------------------------ */

static uint64_t kernel_page_up(size_t len) {
    return ((uint64_t)len + WD2_VMEM_PAGE - 1) & ~(uint64_t)(WD2_VMEM_PAGE - 1);
}

int wd2_kernel_allocate_direct_memory(int64_t search_start, int64_t search_len, size_t len,
                                      size_t alignment, int memory_type, int64_t* phys_addr_out) {
    (void)search_start; (void)search_len;
    return wd2_vmem_alloc_phys(len, alignment, memory_type, phys_addr_out);
}

int wd2_kernel_release_direct_memory(int64_t start, size_t len) {
    return wd2_vmem_release_phys(start, len);
}

int wd2_kernel_map_direct_memory(void** addr_out, size_t len, int prot, int flags,
                                 int64_t phys_addr, size_t alignment) {
    return wd2_vmem_map_direct((uint64_t*)addr_out, len, prot, flags, phys_addr, alignment);
}

int wd2_kernel_allocate_main_direct_memory(size_t len, size_t alignment, int memory_type,
                                           int64_t* phys_addr_out) {
    return wd2_vmem_alloc_phys(len, alignment, memory_type, phys_addr_out);
}

int wd2_kernel_map_flexible_memory(void** addr_out, size_t len, int prot, int flags) {
    return wd2_vmem_map_flexible((uint64_t*)addr_out, kernel_page_up(len), prot, flags);
}

int wd2_kernel_available_flexible_memory_size(size_t* out) {
    if (!out) return -1;
    *out = (size_t)2ULL * 1024ULL * 1024ULL * 1024ULL;
    return 0;
}

uint64_t wd2_kernel_get_direct_memory_size(void) {
    return 5ULL * 1024ULL * 1024ULL * 1024ULL;
}

int wd2_kernel_reserve_virtual_range(void** addr_out, size_t len, int flags, size_t alignment) {
    return wd2_vmem_reserve((uint64_t*)addr_out, len, flags, alignment);
}

int wd2_kernel_munmap(void* addr, size_t len) {
    return wd2_vmem_unmap((uint64_t)(uintptr_t)addr, len);
}

int wd2_kernel_mprotect(void* addr, size_t len, int prot) {
    if (!addr) return -1;
    if (wd2_vmem_contains((uint64_t)(uintptr_t)addr))
        return wd2_vmem_protect((uint64_t)(uintptr_t)addr, len, prot);
#if defined(WD2_KERNEL_WINDOWS)
    DWORD np = PAGE_EXECUTE_READWRITE;
    if (prot == 0) np = PAGE_NOACCESS;
    else if (prot == 1) np = PAGE_READONLY;
    else if (prot == 3) np = PAGE_READWRITE;
    DWORD oldp = 0;
    if (!VirtualProtect(addr, len, np, &oldp)) return -1;
#else
    (void)len; (void)prot;
#endif
    return 0;
}

int wd2_kernel_query_memory_protection(void* addr, void** start, void** end, int* prot) {
    if (!addr) return -1;
    if (wd2_vmem_contains((uint64_t)(uintptr_t)addr)) {
        Wd2VmemInfo vi;
        int r = wd2_vmem_query((uint64_t)(uintptr_t)addr, 0, &vi);
        if (r) return r;
        if (start) *start = (void*)(uintptr_t)vi.start;
        if (end) *end = (void*)(uintptr_t)vi.end;
        if (prot) *prot = vi.prot;
        return 0;
    }
#if defined(WD2_KERNEL_WINDOWS)
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(addr, &mbi, sizeof(mbi))) return -1;
    if (start) *start = mbi.BaseAddress;
    if (end) *end = (uint8_t*)mbi.BaseAddress + mbi.RegionSize;
    if (prot) {
        int p = 3;
        if (mbi.Protect == PAGE_READONLY) p = 1;
        else if (mbi.Protect == PAGE_NOACCESS) p = 0;
        *prot = p;
    }
    return 0;
#else
    (void)start; (void)end; (void)prot;
    return -1;
#endif
}

int wd2_kernel_is_stack(void* addr, void** start, void** end) {
    (void)addr; (void)start; (void)end;
    return 0;
}

int wd2_kernel_batch_map(const void* entries, size_t count, void* done) {
    return wd2_vmem_batch((const Wd2VmemBatchEntry*)entries, (int)count, (int*)done);
}

int wd2_kernel_virtual_query(const void* addr, int flags, void* info, size_t info_size) {
    if (!info || info_size < 8) return WD2_VMEM_EINVAL;
    Wd2VmemInfo vi;
    int r = wd2_vmem_query((uint64_t)(uintptr_t)addr, flags & 1, &vi);
    if (r && !wd2_vmem_contains((uint64_t)(uintptr_t)addr)) {
        /* Image, thread stacks and TLS are host allocations. */
        void *s = NULL, *e = NULL;
        int prot = 0;
        if (wd2_kernel_query_memory_protection((void*)(uintptr_t)addr, &s, &e, &prot) == 0) {
            memset(&vi, 0, sizeof(vi));
            vi.start = (uint64_t)(uintptr_t)s;
            vi.end = (uint64_t)(uintptr_t)e;
            vi.prot = prot;
            vi.flags = 1 | 16;
            r = 0;
        }
    }
    if (r) return r;
    memcpy(info, &vi, info_size < sizeof(vi) ? info_size : sizeof(vi));
    return 0;
}

int wd2_kernel_is_neo_mode(void) { return 0; }
int wd2_kernel_get_module_info(const void* id, void* out, size_t out_size) {
    (void)id;
    if (out && out_size) memset(out, 0, out_size);
    return -1;
}
int wd2_kernel_get_module_list(int* out, size_t count, size_t* out_count) {
    if (out_count) *out_count = 0;
    (void)out; (void)count;
    return 0;
}

/* ------------------------------------------------------------------ */
/* files                                                               */
/* ------------------------------------------------------------------ */

#define KERNEL_MAX_FDS 128

typedef struct KernelFd {
    int used;
    int is_split;
    int host_fd;
    Wd2SplitFile sf;
} KernelFd;

static KernelFd g_fds[KERNEL_MAX_FDS];

/* PS4/FreeBSD-like open flags used by games. */
#define KERNEL_O_RDONLY    0x0000
#define KERNEL_O_WRONLY    0x0001
#define KERNEL_O_RDWR      0x0002
#define KERNEL_O_NONBLOCK  0x0004
#define KERNEL_O_APPEND    0x0008
#define KERNEL_O_CREAT     0x0200
#define KERNEL_O_TRUNC     0x0400
#define KERNEL_O_EXCL      0x0800

/* FreeBSD 9 / Orbis struct stat (120 bytes). The engine reads st_size at +72. */
typedef struct OrbisKernelStat {
    uint32_t st_dev;
    uint32_t st_ino;
    uint16_t st_mode;
    uint16_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t st_rdev;
    int64_t st_atim[2];
    int64_t st_mtim[2];
    int64_t st_ctim[2];
    int64_t st_size;
    int64_t st_blocks;
    uint32_t st_blksize;
    uint32_t st_flags;
    uint32_t st_gen;
    int32_t st_lspare;
    int64_t st_birthtim[2];
} OrbisKernelStat;
_Static_assert(sizeof(Wd2VmemInfo) == 72 && sizeof(Wd2VmemBatchEntry) == 32, "Orbis memory ABI");
_Static_assert(sizeof(OrbisKernelStat) == 120, "OrbisKernelStat size");
_Static_assert(offsetof(OrbisKernelStat, st_size) == 72, "OrbisKernelStat st_size");

static bool kernel_resolve(const char* path, char* out, size_t out_sz) {
    if (!path || !path[0]) return false;
    return wd2_vfs_resolve(path, out, out_sz) != NULL;
}

static bool kernel_resolve_write(const char* path, char* out, size_t out_sz) {
    return path && path[0] && wd2_vfs_resolve_write(path, out, out_sz) != NULL;
}

static int kernel_translate_flags(int flags) {
    int out = 0;
    int acc = flags & 3;
    if (acc == KERNEL_O_RDONLY) out |= O_RDONLY;
    else if (acc == KERNEL_O_WRONLY) out |= O_WRONLY;
    else out |= O_RDWR;
    if (flags & KERNEL_O_APPEND) out |= O_APPEND;
    if (flags & KERNEL_O_CREAT) out |= O_CREAT;
    if (flags & KERNEL_O_TRUNC) out |= O_TRUNC;
    if (flags & KERNEL_O_EXCL) out |= O_EXCL;
    if (flags & KERNEL_O_NONBLOCK) out |= O_NONBLOCK;
    return out;
}

int wd2_kernel_open(const char* path, int flags, uint32_t mode) {
    char resolved[WD2_SPLIT_PATH_MAX];
    bool writes = (flags & (3 | KERNEL_O_CREAT | KERNEL_O_TRUNC)) != 0;
    if (!(writes ? kernel_resolve_write : kernel_resolve)(path, resolved, sizeof(resolved))) {
        fprintf(stderr, "[kern] open resolve-failed path=%s flags=%#x\n",
                path ? path : "(null)", flags);
        return -1;
    }
    int access = flags & 3;
    int slot = -1;
    for (int i = 3; i < KERNEL_MAX_FDS; i++) {
        if (!__atomic_exchange_n(&g_fds[i].used, 1, __ATOMIC_ACQUIRE)) { slot = i; break; }
    }
    if (slot < 0) return -1;
    KernelFd* fd = &g_fds[slot];
    memset(&fd->sf, 0, sizeof(fd->sf));
    if (access == KERNEL_O_RDONLY) {
        if (!wd2_split_open(&fd->sf, resolved)) {
            fprintf(stderr, "[kern] open not-found path=%s resolved=%s flags=%#x\n", path, resolved, flags);
            kernel_set_errno(ENOENT);
            __atomic_store_n(&fd->used, 0, __ATOMIC_RELEASE);
            return -1;
        }
        fd->is_split = 1;
        fd->host_fd = -1;
        fprintf(stderr, "[kern] open path=%s resolved=%s flags=%#x -> fd=%d size=%lld\n", path, resolved,
                flags, slot, (long long)wd2_split_size(&fd->sf));
        return slot;
    }
    int hflags = kernel_translate_flags(flags);
    int hfd = open(resolved, hflags, (int)mode);
    if (hfd < 0) {
        fprintf(stderr, "[kern] open(w) not-found path=%s resolved=%s flags=%#x\n", path, resolved, flags);
        kernel_set_errno(ENOENT);
        __atomic_store_n(&fd->used, 0, __ATOMIC_RELEASE);
        return -1;
    }
    fd->is_split = 0;
    fd->host_fd = hfd;
    fprintf(stderr, "[kern] open(w) path=%s resolved=%s flags=%#x -> fd=%d\n", path, resolved, flags, slot);
    return slot;
}

int64_t wd2_kernel_read(int fdno, void* buf, size_t n) {
    if (fdno < 0 || fdno >= KERNEL_MAX_FDS || !g_fds[fdno].used) return -1;
    KernelFd* fd = &g_fds[fdno];
    if (fd->is_split) {
        int64_t r = wd2_split_read(&fd->sf, buf, n);
        if (r < 0) return -1;
        static int kread_logs = 0;
        if (kread_logs < 48) {
            kread_logs++;
            fprintf(stderr, "[kern] read fd=%d buf=%p n=%zu -> %lld pos=%lld\n", fdno, buf, n,
                    (long long)r, (long long)wd2_split_tell(&fd->sf));
        }
        return r;
    }
    return (int64_t)read(fd->host_fd, buf, n);
}

int64_t wd2_kernel_write(int fdno, const void* buf, size_t n) {
    if (fdno < 0 || fdno >= KERNEL_MAX_FDS || !g_fds[fdno].used) return -1;
    KernelFd* fd = &g_fds[fdno];
    if (fd->is_split) return -1;
    if (fd->host_fd == 1 || fd->host_fd == 2) return (int64_t)n;
    return (int64_t)write(fd->host_fd, buf, n);
}

int64_t wd2_kernel_lseek(int fdno, int64_t offset, int whence) {
    if (fdno < 0 || fdno >= KERNEL_MAX_FDS || !g_fds[fdno].used) return -1;
    KernelFd* fd = &g_fds[fdno];
    if (fd->is_split) {
        int64_t r = wd2_split_seek(&fd->sf, offset, whence);
        return r < 0 ? -1 : r;
    }
    return (int64_t)lseek(fd->host_fd, (off_t)offset, whence);
}

int wd2_kernel_close(int fdno) {
    if (fdno < 0 || fdno >= KERNEL_MAX_FDS || !g_fds[fdno].used) return -1;
    KernelFd* fd = &g_fds[fdno];
    if (fd->is_split) wd2_split_close(&fd->sf);
    else if (fd->host_fd >= 0) close(fd->host_fd);
    __atomic_store_n(&fd->used, 0, __ATOMIC_RELEASE);
    return 0;
}

static void kernel_fill_stat(OrbisKernelStat* st, int64_t size, uint32_t mode, int64_t mtime) {
    memset(st, 0, sizeof(*st));
    st->st_dev = 1;
    st->st_ino = 1;
    if (!(mode & 0170000u)) mode |= 0100000u; /* default to S_IFREG */
    st->st_mode = (uint16_t)mode;
    st->st_nlink = 1;
    st->st_uid = 1000;
    st->st_gid = 1000;
    st->st_size = size;
    st->st_atim[0] = st->st_mtim[0] = st->st_ctim[0] = st->st_birthtim[0] = mtime;
    st->st_blksize = 16384;
    st->st_blocks = (size + 511) / 512;
}

int wd2_kernel_fstat(int fdno, void* stat_out) {
    if (!stat_out || fdno < 0 || fdno >= KERNEL_MAX_FDS || !g_fds[fdno].used) return -1;
    KernelFd* fd = &g_fds[fdno];
    OrbisKernelStat* st = (OrbisKernelStat*)stat_out;
    if (fd->is_split) {
        kernel_fill_stat(st, (int64_t)wd2_split_size(&fd->sf), 0644, (int64_t)time(NULL));
        st->st_ino = (uint32_t)fdno + 10;
        return 0;
    }
    struct stat hst;
    if (fstat(fd->host_fd, &hst) != 0) return -1;
    kernel_fill_stat(st, (int64_t)hst.st_size, (uint32_t)hst.st_mode, (int64_t)hst.st_mtime);
    st->st_ino = (uint32_t)hst.st_ino;
    return 0;
}

int wd2_kernel_stat(const char* path, void* stat_out) {
    if (!path || !stat_out) return -1;
    char resolved[WD2_SPLIT_PATH_MAX];
    if (!kernel_resolve(path, resolved, sizeof(resolved))) return -1;
    OrbisKernelStat* st = (OrbisKernelStat*)stat_out;
    Wd2SplitInfo info;
    if (wd2_split_probe(resolved, &info) && info.exists) {
        kernel_fill_stat(st, (int64_t)info.size, info.is_split ? 0644 : 0755, (int64_t)time(NULL));
        fprintf(stderr, "[kern] stat path=%s size=%lld\n", path, (long long)info.size);
        return 0;
    }
    struct stat hst;
    if (stat(resolved, &hst) != 0) {
        fprintf(stderr, "[kern] stat not-found path=%s resolved=%s\n", path, resolved);
        return -1;
    }
    kernel_fill_stat(st, (int64_t)hst.st_size, (uint32_t)hst.st_mode, (int64_t)hst.st_mtime);
    fprintf(stderr, "[kern] stat path=%s size=%lld\n", path, (long long)hst.st_size);
    return 0;
}

int wd2_kernel_getdents(int fd, void* buf, size_t n) {
    (void)fd; (void)buf; (void)n;
    return -1;
}

int wd2_kernel_mkdir(const char* path, uint32_t mode) {
    char resolved[WD2_SPLIT_PATH_MAX];
    if (!kernel_resolve_write(path, resolved, sizeof(resolved))) return -1;
#if defined(_WIN32) && !defined(__CYGWIN__)
    (void)mode;
    return _mkdir(resolved) == 0 ? 0 : -1;
#else
    return mkdir(resolved, (mode_t)mode) == 0 ? 0 : -1;
#endif
}

int wd2_kernel_rmdir(const char* path) {
    char resolved[WD2_SPLIT_PATH_MAX];
    if (!kernel_resolve_write(path, resolved, sizeof(resolved))) return -1;
    return rmdir(resolved) == 0 ? 0 : -1;
}

int wd2_kernel_unlink(const char* path) {
    char resolved[WD2_SPLIT_PATH_MAX];
    if (!kernel_resolve_write(path, resolved, sizeof(resolved))) return -1;
    return unlink(resolved) == 0 ? 0 : -1;
}

int wd2_kernel_rename(const char* from, const char* to) {
    char a[WD2_SPLIT_PATH_MAX], b[WD2_SPLIT_PATH_MAX];
    if (!kernel_resolve_write(from, a, sizeof(a)) || !kernel_resolve_write(to, b, sizeof(b))) return -1;
    return rename(a, b) == 0 ? 0 : -1;
}

int wd2_kernel_fsync(int fdno) {
    if (fdno < 0 || fdno >= KERNEL_MAX_FDS || !g_fds[fdno].used) return -1;
    if (g_fds[fdno].is_split) return 0;
    return fsync(g_fds[fdno].host_fd) == 0 ? 0 : 0;
}

int wd2_kernel_ftruncate(int fdno, int64_t len) {
    if (fdno < 0 || fdno >= KERNEL_MAX_FDS || !g_fds[fdno].used) return -1;
    if (g_fds[fdno].is_split) return -1;
    return ftruncate(g_fds[fdno].host_fd, (off_t)len) == 0 ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* synchronisation                                                     */
/* ------------------------------------------------------------------ */

#define KERNEL_MAX_SEMA 128
#define KERNEL_MAX_EF 128
typedef struct KernelSema { int used; int count; int max; } KernelSema;
typedef struct KernelEf { int used; uint64_t bits; } KernelEf;
static KernelSema g_semas[KERNEL_MAX_SEMA];
static KernelEf g_efs[KERNEL_MAX_EF];

int wd2_kernel_create_sema(const void* opt, int init_count, int max_count, const char* name) {
    (void)opt; (void)name;
    for (int i = 0; i < KERNEL_MAX_SEMA; i++) {
        if (!g_semas[i].used) {
            g_semas[i].used = 1;
            g_semas[i].count = init_count;
            g_semas[i].max = max_count;
            return i;
        }
    }
    return -1;
}
int wd2_kernel_delete_sema(int sema) {
    if (sema < 0 || sema >= KERNEL_MAX_SEMA || !g_semas[sema].used) return -1;
    g_semas[sema].used = 0;
    return 0;
}
int wd2_kernel_signal_sema(int sema, int count) {
    if (sema < 0 || sema >= KERNEL_MAX_SEMA || !g_semas[sema].used) return -1;
    g_semas[sema].count += count;
    if (g_semas[sema].max > 0 && g_semas[sema].count > g_semas[sema].max) g_semas[sema].count = g_semas[sema].max;
    return 0;
}
int wd2_kernel_wait_sema(int sema, int need, const void* timeout) {
    if (sema < 0 || sema >= KERNEL_MAX_SEMA || !g_semas[sema].used) return -1;
    (void)timeout;
    if (g_semas[sema].count >= need) {
        g_semas[sema].count -= need;
    } else {
        /* Single-threaded approximation: do not block forever. */
        g_semas[sema].count = 0;
    }
    return 0;
}
int wd2_kernel_poll_sema(int sema, int need) {
    if (sema < 0 || sema >= KERNEL_MAX_SEMA || !g_semas[sema].used) return -1;
    return g_semas[sema].count >= need ? 0 : 0x8002003A;
}

int wd2_kernel_create_event_flag(const void* opt, const char* name) {
    (void)opt; (void)name;
    for (int i = 0; i < KERNEL_MAX_EF; i++) {
        if (!g_efs[i].used) {
            g_efs[i].used = 1;
            g_efs[i].bits = 0;
            return i;
        }
    }
    return -1;
}
int wd2_kernel_delete_event_flag(int ef) {
    if (ef < 0 || ef >= KERNEL_MAX_EF || !g_efs[ef].used) return -1;
    g_efs[ef].used = 0;
    return 0;
}
int wd2_kernel_set_event_flag(int ef, uint64_t bits, int mode) {
    if (ef < 0 || ef >= KERNEL_MAX_EF || !g_efs[ef].used) return -1;
    (void)mode;
    g_efs[ef].bits |= bits;
    return 0;
}
int wd2_kernel_clear_event_flag(int ef, uint64_t bits) {
    if (ef < 0 || ef >= KERNEL_MAX_EF || !g_efs[ef].used) return -1;
    g_efs[ef].bits &= ~bits;
    return 0;
}
int wd2_kernel_wait_event_flag(int ef, uint64_t bits, int mode, uint64_t* out_bits, const void* timeout) {
    if (ef < 0 || ef >= KERNEL_MAX_EF || !g_efs[ef].used) return -1;
    (void)timeout;
    uint64_t match = (mode & 1) ? ((g_efs[ef].bits & bits) != 0) : ((g_efs[ef].bits & bits) == bits);
    if (!match) g_efs[ef].bits |= bits;
    if (out_bits) *out_bits = g_efs[ef].bits;
    if (mode & 0x10) g_efs[ef].bits = 0; /* CLEAR_ALL */
    else if (mode & 0x20) g_efs[ef].bits &= ~bits; /* CLEAR_PAT */
    return 0;
}
int wd2_kernel_poll_event_flag(int ef, uint64_t bits, int mode, uint64_t* out_bits) {
    return wd2_kernel_wait_event_flag(ef, bits, mode, out_bits, NULL);
}

int wd2_kernel_create_equeue(const char* name, uint32_t attr, int* out_eq) {
    (void)name; (void)attr;
    if (!out_eq) return -1;
    *out_eq = 1;
    return 0;
}
int wd2_kernel_delete_equeue(int eq) { (void)eq; return 0; }
int wd2_kernel_wait_equeue(int eq, void* events, int count, int* out_count, void* timeout) {
    (void)eq; (void)events; (void)count; (void)timeout;
    if (out_count) *out_count = 0;
    return 0;
}

/* ------------------------------------------------------------------ */
/* pthread / sem single-thread no-ops                                  */
/* ------------------------------------------------------------------ */

/*
 * Orbis pthread objects are small: mutex/cond attributes are only 8 bytes on
 * the guest stack (the stack canary sits immediately after them), so shims
 * must never clear large fixed-size blocks. Single-threaded emulation only
 * needs the first word initialised; lock/unlock are no-ops.
 */
int wd2_posix_pthread_attr_init(void* attr) { if (attr) memset(attr, 0, 8); return 0; }
int wd2_posix_pthread_attr_destroy(void* attr) { (void)attr; return 0; }
int wd2_posix_pthread_attr_setdetachstate(void* attr, int state) { (void)attr; (void)state; return 0; }
int wd2_posix_pthread_attr_setstacksize(void* attr, size_t size) { (void)attr; (void)size; return 0; }
int wd2_posix_pthread_mutexattr_init(void* attr) { if (attr) memset(attr, 0, 8); return 0; }
int wd2_posix_pthread_mutexattr_destroy(void* attr) { (void)attr; return 0; }
int wd2_posix_pthread_mutexattr_settype(void* attr, int type) { (void)attr; (void)type; return 0; }
int wd2_posix_pthread_mutex_init(void* mutex, const void* attr) { (void)attr; if (mutex) memset(mutex, 0, 8); return 0; }
int wd2_posix_pthread_mutex_destroy(void* mutex) { (void)mutex; return 0; }
int wd2_posix_pthread_mutex_lock(void* mutex) { (void)mutex; return 0; }
int wd2_posix_pthread_mutex_trylock(void* mutex) { (void)mutex; return 0; }
int wd2_posix_pthread_mutex_unlock(void* mutex) { (void)mutex; return 0; }
uint64_t wd2_posix_pthread_self(void) { return 0x1001; }
int wd2_posix_pthread_join(uint64_t thread, void** retval) { (void)thread; if (retval) *retval = NULL; return 0; }
int wd2_posix_pthread_setschedparam(uint64_t thread, int policy, const void* param) { (void)thread; (void)policy; (void)param; return 0; }
int wd2_sce_pthread_cond_init(void* cond, const void* attr) { (void)attr; if (cond) memset(cond, 0, 8); return 0; }
int wd2_sce_pthread_mutex_init(void* mutex, const void* attr) { return wd2_posix_pthread_mutex_init(mutex, attr); }
int wd2_posix_sem_init(void* sem, int pshared, unsigned value) { (void)pshared; if (sem) memset(sem, 0, 32), *(unsigned*)sem = value; return 0; }
int wd2_posix_sem_destroy(void* sem) { (void)sem; return 0; }
int wd2_posix_sem_post(void* sem) { if (sem) (*(unsigned*)sem)++; return 0; }
int wd2_posix_sem_wait(void* sem) { if (sem && *(unsigned*)sem > 0) (*(unsigned*)sem)--; return 0; }
int wd2_posix_sem_timedwait(void* sem, const void* abs_timeout) { (void)abs_timeout; return wd2_posix_sem_wait(sem); }

/* ------------------------------------------------------------------ */
/* libkernel TLS slots: allocate/get/set/free a per-index pointer.     */
/* Used by Gear's G4::Tls (engine::AllocateThreadLocalStorage path).   */
/* ------------------------------------------------------------------ */

#define WD2_KERNEL_TLS_SLOTS 128
static void* g_tls_values[WD2_KERNEL_TLS_SLOTS];
static uint8_t g_tls_used[WD2_KERNEL_TLS_SLOTS];

int wd2_kernel_tls_alloc(int32_t* out_index, int32_t flags) {
    (void)flags;
    if (!out_index) return 0x80020001; /* SCE_KERNEL_ERROR_EINVAL */
    for (int i = 0; i < WD2_KERNEL_TLS_SLOTS; i++) {
        if (!g_tls_used[i]) {
            g_tls_used[i] = 1;
            g_tls_values[i] = NULL;
            *out_index = i;
            return 0;
        }
    }
    return 0x80020003; /* no free TLS slots */
}

void* wd2_kernel_tls_get(int32_t index) {
    if (index < 0 || index >= WD2_KERNEL_TLS_SLOTS) return NULL;
    return g_tls_values[index];
}

int wd2_kernel_tls_set(int32_t index, void* value) {
    if (index < 0 || index >= WD2_KERNEL_TLS_SLOTS) return 0x80020001;
    g_tls_values[index] = value;
    return 0;
}

int wd2_kernel_tls_free(int32_t index) {
    if (index < 0 || index >= WD2_KERNEL_TLS_SLOTS) return 0x80020001;
    g_tls_used[index] = 0;
    g_tls_values[index] = NULL;
    return 0;
}
