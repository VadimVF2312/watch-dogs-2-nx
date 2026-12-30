#include "wd2_vmem.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__CYGWIN__) || (defined(_WIN32) && !defined(__SWITCH__))
#include <windows.h>
#define VMEM_WINDOWS 1
#elif defined(__SWITCH__)
#include <sched.h>
#else
#include <sched.h>
#include <sys/mman.h>
#endif

enum { AREA_RESERVED = 0, AREA_DIRECT = 1, AREA_FLEXIBLE = 2 };

typedef struct Area {
    uint64_t start, end;
    int64_t phys;      /* direct only */
    int32_t prot;
    int32_t type;
    uint8_t kind;
    uint8_t in_reservation; /* mapped over a reserved range */
} Area;

#define DIRECT_MEMORY_LIMIT (5ULL << 30)
#define PHYS_BASE 0x100000000LL

static Area* g_area;
static size_t g_count, g_cap;
static uint64_t g_lo, g_hi;
static int64_t g_next_phys = PHYS_BASE;
static uint64_t g_phys_used;
static int g_lock;

/* Released direct memory, so a double release cannot corrupt the accounting. */
typedef struct PhysRange { int64_t start, end; int32_t type; } PhysRange;
static PhysRange* g_phys;
static size_t g_phys_count, g_phys_cap;

static void vm_lock(void) {
    while (__atomic_exchange_n(&g_lock, 1, __ATOMIC_ACQUIRE)) {
#if defined(VMEM_WINDOWS)
        SwitchToThread();
#else
        sched_yield();
#endif
    }
}
static void vm_unlock(void) { __atomic_store_n(&g_lock, 0, __ATOMIC_RELEASE); }

/* Around calls that may unmap pages, see wd2_vmem_set_pin_hooks(). */
static Wd2VmemPinHooks g_pin;
static int g_pin_held; /* guarded by the VM lock */
void wd2_vmem_set_pin_hooks(const Wd2VmemPinHooks* hooks) { g_pin = *hooks; }
static void vm_lock_unmap(void) {
    if (g_pin.hold) g_pin.hold();
    vm_lock();
    g_pin_held = g_pin.hold != NULL;
}
static void vm_unlock_unmap(void) {
    const int held = g_pin_held;
    g_pin_held = 0;
    vm_unlock();
    if (held) g_pin.resume();
}

static uint64_t up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

/* Set WD2_VMEM_LOG=1 to trace every map operation. */
static void vm_log(const char* op, uint64_t a, uint64_t len, int64_t phys, int flags, int r) {
    static int on = -1;
    if (on < 0) on = getenv("WD2_VMEM_LOG") != NULL;
    if (on) fprintf(stderr, "[vm] %s %#llx +%#llx phys=%#llx flags=%#x -> %#x\n", op, (unsigned long long)a,
                    (unsigned long long)len, (unsigned long long)phys, flags, (unsigned)r);
}

/* ---- host backend -------------------------------------------------------- */

#if defined(__SWITCH__)
#include "wd2_vmem_switch.h"
#endif

static int host_init(void) {
    if (g_lo) return 1;
#if defined(VMEM_WINDOWS)
    /* Orbis user memory ends at 2^40; the engine maps its heaps at fixed
     * addresses 0xB000000000..0xE07D000000, so the first size must cover them. */
    static const uint64_t sizes[] = { 0xEC00000000ULL, 0x2000000000ULL, 0x800000000ULL };
    for (int i = 0; i < 3 && !g_lo; i++) {
        void* p = VirtualAlloc((void*)(uintptr_t)0x1000000000ULL, sizes[i], MEM_RESERVE, PAGE_NOACCESS);
        if (!p) p = VirtualAlloc(NULL, sizes[i], MEM_RESERVE, PAGE_NOACCESS);
        if (p) { g_lo = (uint64_t)(uintptr_t)p; g_hi = g_lo + sizes[i]; }
    }
#elif defined(__SWITCH__)
    const uint64_t size = 0x800000000ULL;
    g_lo = sw_place(size);
    g_hi = g_lo + size;
#else
    void* p = mmap((void*)0x1000000000ULL, 0xEC00000000ULL, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p != MAP_FAILED) { g_lo = (uint64_t)(uintptr_t)p; g_hi = g_lo + 0xEC00000000ULL; }
#endif
    if (!g_lo) return 0;
    g_lo = up(g_lo, WD2_VMEM_PAGE);
    return 1;
}

int wd2_vmem_set_arena(uint64_t base, uint64_t size) {
    if (g_lo || !base || (base & (WD2_VMEM_PAGE - 1))) return 0;
#if defined(VMEM_WINDOWS)
    if (!VirtualAlloc((void*)(uintptr_t)base, size, MEM_RESERVE, PAGE_NOACCESS)) return 0;
#elif defined(__SWITCH__)
    return 0; /* Horizon chooses: wd2_vmem_place_arena() */
#else
    void* p = mmap((void*)(uintptr_t)base, size, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return 0;
    if (p != (void*)(uintptr_t)base) { munmap(p, size); return 0; }
#endif
    g_lo = base;
    g_hi = base + size;
    return 1;
}

#if defined(__SWITCH__)
uint64_t wd2_vmem_place_arena(uint64_t size) {
    if (g_lo) return 0;
    g_lo = sw_place(size);
    g_hi = g_lo + size;
    return g_lo;
}
void wd2_vmem_dump(FILE* out) {
    fprintf(out, "[vmem] pool: %u MB, in use %u MB, peak %u MB\n", g_pool_pages / 64, g_pool_used / 64, g_pool_peak / 64);
}
#else
static uint64_t g_mapped_peak;
static uint64_t mapped_now(void) {
    uint64_t sum = 0;
    for (size_t i = 0; i < g_count; i++) if (g_area[i].kind != AREA_RESERVED) sum += g_area[i].end - g_area[i].start;
    if (sum > g_mapped_peak) g_mapped_peak = sum;
    return sum;
}
/* The Switch needs a pool of this size. */
void wd2_vmem_dump(FILE* out) {
    vm_lock();
    const uint64_t now = mapped_now();
    vm_unlock();
    fprintf(out, "[vmem] mapped %llu MB, highest seen %llu MB\n", (unsigned long long)(now >> 20), (unsigned long long)(g_mapped_peak >> 20));
}
#endif

static int host_protect(uint64_t a, uint64_t len, int prot) {
#if defined(VMEM_WINDOWS)
    /* The null GPU writes through the CPU mapping, so GPU-writable ranges are
     * writable here even if the guest CPU may only read them. */
    DWORD np = (prot & 4) ? PAGE_EXECUTE_READWRITE : (prot & 0x22) ? PAGE_READWRITE
             : (prot & 1) ? PAGE_READONLY : (prot & 0x30) ? PAGE_READWRITE : PAGE_NOACCESS;
    DWORD old;
    return VirtualProtect((void*)(uintptr_t)a, len, np, &old) != 0;
#elif defined(__SWITCH__)
    (void)a; (void)len; (void)prot; /* always read-write; nothing here relies on faults */
    return 1;
#else
    int np = (prot & 7) ? ((prot & 1 ? PROT_READ : 0) | (prot & 2 ? PROT_READ | PROT_WRITE : 0) |
                           (prot & 4 ? PROT_READ | PROT_EXEC : 0))
                        : (prot & 0x30) ? PROT_READ | PROT_WRITE : PROT_NONE;
    return mprotect((void*)(uintptr_t)a, len, np) == 0;
#endif
}

static int host_commit(uint64_t a, uint64_t len, int prot) {
#if defined(VMEM_WINDOWS)
    if (!VirtualAlloc((void*)(uintptr_t)a, len, MEM_COMMIT, PAGE_READWRITE)) return 0;
#elif defined(__SWITCH__)
    if (!sw_map(a, len)) return 0;
#endif
    return host_protect(a, len, prot);
}

/* Log of released ranges, see wd2_vmem_next_freed(). Guarded by the VM lock. */
#define FREED_LOG 1024
static struct { uint64_t start, end; } g_freed[FREED_LOG];
static uint64_t g_freed_count;

static void host_decommit(uint64_t a, uint64_t len) {
    if (g_pin_held) g_pin.release(a, a + len);
    g_freed[g_freed_count % FREED_LOG].start = a;
    g_freed[g_freed_count++ % FREED_LOG].end = a + len;
#if defined(VMEM_WINDOWS)
    VirtualFree((void*)(uintptr_t)a, len, MEM_DECOMMIT);
#elif defined(__SWITCH__)
    sw_unmap(a, len);
#else
    mmap((void*)(uintptr_t)a, len, PROT_NONE,
         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
#endif
}

/* ---- area list ------------------------------------------------------------ */

/* First area with end > addr. */
static size_t area_find(uint64_t addr) {
    size_t lo = 0, hi = g_count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (g_area[mid].end > addr) hi = mid; else lo = mid + 1;
    }
    return lo;
}

static int area_room(size_t extra) {
    if (g_count + extra <= g_cap) return 1;
    size_t cap = g_cap ? g_cap * 2 : 1024;
    Area* n = (Area*)realloc(g_area, cap * sizeof(*n));
    if (!n) return 0;
    g_area = n;
    g_cap = cap;
    return 1;
}

static void area_insert(size_t i, Area a) {
    memmove(&g_area[i + 1], &g_area[i], (g_count - i) * sizeof(Area));
    g_area[i] = a;
    g_count++;
}

/* Split so that addr is an area boundary. Needs one free slot. */
static void area_split(uint64_t addr) {
    size_t i = area_find(addr);
    if (i == g_count || g_area[i].start >= addr) return;
    Area tail = g_area[i];
    if (tail.kind == AREA_DIRECT) tail.phys += (int64_t)(addr - tail.start);
    tail.start = addr;
    g_area[i].end = addr;
    area_insert(i + 1, tail);
}

/* Drop [a,e). With keep_reserved, parts of a reservation revert to reserved. */
static void area_clear(uint64_t a, uint64_t e, int keep_reserved) {
    area_split(a);
    area_split(e);
    size_t i = area_find(a), w = i;
    for (; i < g_count && g_area[i].start < e; i++) {
        Area x = g_area[i];
        if (x.kind != AREA_RESERVED) host_decommit(x.start, x.end - x.start);
        if (keep_reserved && (x.kind == AREA_RESERVED || x.in_reservation)) {
            Area r = { x.start, x.end, 0, 0, 0, AREA_RESERVED, 1 };
            g_area[w++] = r;
        }
    }
    memmove(&g_area[w], &g_area[i], (g_count - i) * sizeof(Area));
    g_count -= i - w;
}

static uint64_t find_gap(uint64_t hint, uint64_t len, uint64_t align) {
    for (int pass = 0; pass < 2; pass++) {
        uint64_t a = up(pass == 0 && hint >= g_lo && hint < g_hi ? hint : g_lo, align);
        for (size_t i = area_find(a); i < g_count; i++) {
            if (g_area[i].start >= a && g_area[i].start - a >= len) return a;
            a = up(g_area[i].end, align);
        }
        if (a < g_hi && g_hi - a >= len) return a;
    }
    return 0;
}

/* ---- API ------------------------------------------------------------------ */

static int map_locked(uint64_t* addr, uint64_t len, int prot, int flags, int kind,
                      int64_t phys, uint64_t align) {
    if (!addr || !len || (len & (WD2_VMEM_PAGE - 1))) return WD2_VMEM_EINVAL;
    if (align < WD2_VMEM_PAGE) align = WD2_VMEM_PAGE;
    if (align & (align - 1)) return WD2_VMEM_EINVAL;
    if (!host_init() || !area_room(4)) return WD2_VMEM_ENOMEM;
    uint64_t a = *addr;
    uint8_t in_res = kind == AREA_RESERVED;
    if (flags & WD2_VMEM_FIXED) {
        if (a & (WD2_VMEM_PAGE - 1)) return WD2_VMEM_EINVAL;
        if (a < g_lo || a >= g_hi || g_hi - a < len) {
            fprintf(stderr, "[vmem] fixed map outside the arena: %#llx len=%#llx\n",
                    (unsigned long long)a, (unsigned long long)len);
            return WD2_VMEM_ENOMEM;
        }
        size_t i = area_find(a);
        if (i < g_count && g_area[i].start <= a && (g_area[i].kind == AREA_RESERVED || g_area[i].in_reservation))
            in_res = 1;
        area_clear(a, a + len, 0);
    } else {
        a = find_gap(a, len, align);
        if (!a) return WD2_VMEM_ENOMEM;
    }
    if (kind != AREA_RESERVED && !host_commit(a, len, prot)) {
        host_decommit(a, len);
        fprintf(stderr, "[vmem] host commit failed: %#llx len=%#llx\n",
                (unsigned long long)a, (unsigned long long)len);
        return WD2_VMEM_ENOMEM;
    }
    int type = 0;
    if (kind == AREA_DIRECT) {
        for (size_t i = 0; i < g_phys_count; i++)
            if (phys >= g_phys[i].start && phys < g_phys[i].end) { type = g_phys[i].type; break; }
        static int warned;
        for (size_t i = 0; i < g_count && !warned; i++) {
            if (g_area[i].kind == AREA_DIRECT && g_area[i].phys < phys + (int64_t)len &&
                phys < g_area[i].phys + (int64_t)(g_area[i].end - g_area[i].start)) {
                warned = 1;
                fprintf(stderr, "[vmem] physical range %#llx mapped twice: contents are not shared\n",
                        (unsigned long long)phys);
            }
        }
    }
    Area n = { a, a + len, kind == AREA_DIRECT ? phys : 0, prot, type, (uint8_t)kind, in_res };
    area_insert(area_find(a), n);
    *addr = a;
    return 0;
}

int wd2_vmem_next_freed(uint64_t* cursor, uint64_t* start, uint64_t* end) {
    int r = 1;
    vm_lock();
    if (*cursor == g_freed_count) {
        r = 0;
    } else if (g_freed_count - *cursor > FREED_LOG) {
        *cursor = g_freed_count;
        *start = 0;
        *end = ~0ULL;
    } else {
        *start = g_freed[*cursor % FREED_LOG].start;
        *end = g_freed[(*cursor)++ % FREED_LOG].end;
    }
    vm_unlock();
    return r;
}

int wd2_vmem_reserve(uint64_t* addr, uint64_t len, int flags, uint64_t align) {
    const int may_unmap = flags & WD2_VMEM_FIXED;
    if (may_unmap) vm_lock_unmap(); else vm_lock();
    int r = map_locked(addr, len, 0, flags, AREA_RESERVED, 0, align);
    vm_log("reserve", addr ? *addr : 0, len, 0, flags, r);
    if (may_unmap) vm_unlock_unmap(); else vm_unlock();
    return r;
}

int wd2_vmem_map_direct(uint64_t* addr, uint64_t len, int prot, int flags, int64_t phys, uint64_t align) {
    const int may_unmap = flags & WD2_VMEM_FIXED;
    if (may_unmap) vm_lock_unmap(); else vm_lock();
    int r = map_locked(addr, len, prot, flags, AREA_DIRECT, phys, align);
    vm_log("direct", addr ? *addr : 0, len, phys, flags, r);
    if (may_unmap) vm_unlock_unmap(); else vm_unlock();
    return r;
}

int wd2_vmem_map_flexible(uint64_t* addr, uint64_t len, int prot, int flags) {
    const int may_unmap = flags & WD2_VMEM_FIXED;
    if (may_unmap) vm_lock_unmap(); else vm_lock();
    int r = map_locked(addr, len, prot, flags, AREA_FLEXIBLE, 0, 0);
    vm_log("flexible", addr ? *addr : 0, len, 0, flags, r);
    if (may_unmap) vm_unlock_unmap(); else vm_unlock();
    return r;
}

int wd2_vmem_alloc_phys(uint64_t len, uint64_t align, int memory_type, int64_t* phys_out) {
    if (!phys_out || !len || (len & (WD2_VMEM_PAGE - 1))) return WD2_VMEM_EINVAL;
    if (align < WD2_VMEM_PAGE) align = WD2_VMEM_PAGE;
    if (align & (align - 1)) return WD2_VMEM_EINVAL;
    vm_lock();
    int r = WD2_VMEM_EAGAIN;
    if (len <= DIRECT_MEMORY_LIMIT - g_phys_used) {
        if (g_phys_count == g_phys_cap) {
            size_t cap = g_phys_cap ? g_phys_cap * 2 : 1024;
            PhysRange* n = (PhysRange*)realloc(g_phys, cap * sizeof(*n));
            if (n) { g_phys = n; g_phys_cap = cap; }
        }
        if (g_phys_count < g_phys_cap) {
            int64_t p = (int64_t)up((uint64_t)g_next_phys, align);
            g_next_phys = p + (int64_t)len;
            g_phys_used += len;
            PhysRange pr = { p, p + (int64_t)len, memory_type };
            g_phys[g_phys_count++] = pr;
            *phys_out = p;
            r = 0;
        }
    }
    vm_unlock();
    return r;
}

/* As on Orbis, releasing direct memory also removes every mapping of it. */
int wd2_vmem_release_phys(int64_t phys, uint64_t len) {
    if (!len) return 0;
    int64_t pe = phys + (int64_t)len;
    vm_lock_unmap();
    vm_log("release", 0, len, phys, 0, 0);
    if (!area_room(4)) { vm_unlock_unmap(); return WD2_VMEM_ENOMEM; }
    for (size_t i = 0; i < g_phys_count; i++) {
        PhysRange x = g_phys[i];
        int64_t s = x.start > phys ? x.start : phys, e = x.end < pe ? x.end : pe;
        if (s >= e) continue;
        g_phys_used -= (uint64_t)(e - s);
        PhysRange tail = { e, x.end, x.type };
        g_phys[i].end = s;
        if (tail.start < tail.end) {
            if (g_phys[i].start == g_phys[i].end) g_phys[i] = tail;
            else {
                if (g_phys_count == g_phys_cap) {
                    PhysRange* n = (PhysRange*)realloc(g_phys, g_phys_cap * 2 * sizeof(*n));
                    if (!n) continue;
                    g_phys = n;
                    g_phys_cap *= 2;
                }
                g_phys[g_phys_count++] = tail;
            }
        } else if (g_phys[i].start == g_phys[i].end) {
            g_phys[i--] = g_phys[--g_phys_count];
        }
    }
    for (size_t i = 0; i < g_count; i++) {
        Area x = g_area[i];
        if (x.kind != AREA_DIRECT) continue;
        int64_t xe = x.phys + (int64_t)(x.end - x.start);
        int64_t s = x.phys > phys ? x.phys : phys, e = xe < pe ? xe : pe;
        if (s >= e) continue;
        if (!area_room(4)) break;
        area_clear(x.start + (uint64_t)(s - x.phys), x.start + (uint64_t)(e - x.phys), 1);
        i = area_find(x.start);
        if (i) i--;
    }
    vm_unlock_unmap();
    return 0;
}

int wd2_vmem_contains(uint64_t addr) { return g_lo && addr >= g_lo && addr < g_hi; }

int wd2_vmem_unmap(uint64_t addr, uint64_t len) {
    if (!len || (addr & (WD2_VMEM_PAGE - 1)) || !wd2_vmem_contains(addr)) return WD2_VMEM_EINVAL;
    len = up(len, WD2_VMEM_PAGE);
    if (g_hi - addr < len) return WD2_VMEM_EINVAL;
    vm_lock_unmap();
    int r = area_room(4) ? 0 : WD2_VMEM_ENOMEM;
    if (!r) area_clear(addr, addr + len, 0);
    vm_log("unmap", addr, len, 0, 0, r);
    vm_unlock_unmap();
    return r;
}

int wd2_vmem_protect(uint64_t addr, uint64_t len, int prot) {
    if (!wd2_vmem_contains(addr) || !len) return WD2_VMEM_EINVAL;
    uint64_t a = addr & ~(WD2_VMEM_PAGE - 1), e = up(addr + len, WD2_VMEM_PAGE);
    vm_lock();
    int r = 0;
    if (!area_room(4)) r = WD2_VMEM_ENOMEM;
    else {
        area_split(a);
        area_split(e);
        uint64_t next = a;
        for (size_t i = area_find(a); i < g_count && g_area[i].start < e; i++) {
            if (g_area[i].start != next || g_area[i].kind == AREA_RESERVED) break;
            if (!host_protect(g_area[i].start, g_area[i].end - g_area[i].start, prot)) break;
            g_area[i].prot = prot;
            next = g_area[i].end;
        }
        if (next < e) r = WD2_VMEM_EACCES;
    }
    vm_unlock();
    return r;
}

int wd2_vmem_query(uint64_t addr, int find_next, Wd2VmemInfo* out) {
    int r = WD2_VMEM_EACCES;
    vm_lock();
    size_t i = area_find(addr);
    if (i < g_count && (g_area[i].start <= addr || find_next)) {
        Area x = g_area[i];
        memset(out, 0, sizeof(*out));
        /* Report the whole contiguous mapping, as the kernel merges neighbours. */
        while (i > 0 && g_area[i - 1].end == x.start && g_area[i - 1].kind == x.kind &&
               g_area[i - 1].prot == x.prot && g_area[i - 1].type == x.type &&
               (x.kind != AREA_DIRECT ||
                g_area[i - 1].phys + (int64_t)(g_area[i - 1].end - g_area[i - 1].start) == x.phys)) {
            i--;
            x.start = g_area[i].start;
            x.phys = g_area[i].phys;
        }
        for (size_t j = area_find(x.end); j < g_count && g_area[j].start == x.end && g_area[j].kind == x.kind &&
                           g_area[j].prot == x.prot && g_area[j].type == x.type &&
                           (x.kind != AREA_DIRECT || g_area[j].phys == x.phys + (int64_t)(x.end - x.start)); j++)
            x.end = g_area[j].end;
        out->start = x.start;
        out->end = x.end;
        out->offset = x.phys;
        out->prot = x.prot;
        out->memory_type = x.type;
        out->flags = x.kind == AREA_DIRECT ? 2 | 16 : x.kind == AREA_FLEXIBLE ? 1 | 16 : 0;
        r = 0;
    }
    vm_unlock();
    return r;
}

int wd2_vmem_batch(const Wd2VmemBatchEntry* e, int count, int* done) {
    int i = 0, r = 0;
    if (count < 0 || (count && !e)) r = WD2_VMEM_EINVAL;
    for (; !r && i < count; i++) {
        uint64_t a = e[i].start;
        switch (e[i].operation) {
            case 0: r = wd2_vmem_map_direct(&a, e[i].length, e[i].prot, WD2_VMEM_FIXED, e[i].offset, 0); break;
            case 1: r = wd2_vmem_unmap(a, e[i].length); break;
            case 2: case 4: r = wd2_vmem_protect(a, e[i].length, e[i].prot); break;
            case 3: r = wd2_vmem_map_flexible(&a, e[i].length, e[i].prot, WD2_VMEM_FIXED); break;
            default: r = WD2_VMEM_EINVAL;
        }
        if (r) break;
    }
    if (done) *done = i;
    return r;
}
