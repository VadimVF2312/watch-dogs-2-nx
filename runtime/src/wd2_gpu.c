#include "wd2_gpu.h"

#include <pthread.h>
#include <string.h>
#include <time.h>

#define MAX_COMPUTE 64
#define MAX_ITEMS 1024
#define MAX_IB_DEPTH 8
#define MAX_BUFFERS 16
#define VBLANK_NS 16683350ULL /* 59.94 Hz */
/* Packets run before other queues get a turn. */
#define SLICE 4096

enum {
    OP_NOP = 0x10, OP_COND_EXEC = 0x22, OP_IB_CONST = 0x33, OP_WRITE_DATA = 0x37,
    OP_MEM_SEMAPHORE = 0x39, OP_WAIT_REG_MEM = 0x3C, OP_IB = 0x3F, OP_COPY_DATA = 0x40,
    OP_EVENT_WRITE = 0x46, OP_EOP = 0x47, OP_EOS = 0x48, OP_RELEASE_MEM = 0x49,
    OP_DMA_DATA = 0x50, OP_REWIND = 0x59
};
/* Driver markers left by Gnm::prepareFlip*(). */
#define FLIP_MARK_LABEL 0x68750778u
#define FLIP_MARK_LABEL_INTERRUPT 0x68750781u

typedef struct Range { uint64_t base; uint32_t pos, end; } Range; /* dwords */

typedef struct Item { int is_flip; Range r; int32_t buffer; int64_t arg; } Item;

typedef struct Queue {
    int used, compute;
    Range stack[MAX_IB_DEPTH];
    int depth;
    /* compute ring */
    uint64_t ring, read_ptr;
    uint32_t ring_dw, rptr, wptr;
    /* what the queue is blocked on, for the dump */
    const char* wait;
    uint64_t wait_addr, wait_have, wait_want, wait_since;
} Queue;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static int g_started;
static Queue g_q[1 + MAX_COMPUTE]; /* 0 = graphics */
static Item g_items[MAX_ITEMS];
static uint32_t g_head, g_tail;
static Item g_flips[MAX_ITEMS];
static uint32_t g_fhead, g_ftail;
static uint32_t g_buffer_refs[MAX_BUFFERS]; /* queued or on screen */
static int32_t g_shown = -1;
static int g_flip_rate, g_fps_limit = -1; /* -1: as the game wants */
static uint64_t g_next_flip;
static Wd2GpuStats g_stats;
static uint64_t g_op_count[256];
static Wd2GpuMemoryCheck g_check;
static Wd2GpuBackend g_backend;

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

/* ---- frame capture ---- */
typedef struct CapRange { uint64_t address; uint32_t dwords, queue; } CapRange;
static CapRange g_cap[4096];
static uint32_t g_cap_count;
static uint64_t g_cap_flip, g_flips_reached;
static const char* g_cap_path;
static Wd2GpuNextArea g_cap_area;

void wd2_gpu_capture(uint64_t flip, const char* path, Wd2GpuNextArea next_area) {
    pthread_mutex_lock(&g_lock);
    g_cap_flip = flip;
    g_cap_path = path;
    g_cap_area = next_area;
    pthread_mutex_unlock(&g_lock);
}

static void cap_range(uint64_t base, uint32_t pos, uint32_t end, uint32_t queue) {
    if (g_cap_path && g_flips_reached == g_cap_flip && end > pos && g_cap_count < 4096)
        g_cap[g_cap_count++] = (CapRange){ base + 4ull * pos, end - pos, queue };
}

static void cap_write(int32_t buffer) {
    FILE* f = fopen(g_cap_path, "wb");
    uint64_t total = 0, end_mark[2] = { 0, 0 };
    if (f) {
        fwrite("WD2CAP1", 1, 8, f);
        fwrite(&g_cap_count, 4, 1, f);
        fwrite(&buffer, 4, 1, f);
        fwrite(g_cap, sizeof g_cap[0], g_cap_count, f);
        uint64_t at = 0, lo, hi;
        while (g_cap_area(at, &lo, &hi)) {
            const uint64_t step = 0x10000;
            uint64_t run = 0;
            for (uint64_t a = lo; a <= hi; a += step) {
                uint64_t n = a < hi ? (hi - a < step ? hi - a : step) : 0, used = 0;
                for (uint64_t i = 0; i < n && !used; i += 8) used = *(volatile uint64_t*)(uintptr_t)(a + i);
                if (used && !run) run = a;
                if (!used && run) {
                    uint64_t block[2] = { run, (a < hi ? a : hi) - run };
                    fwrite(block, 8, 2, f);
                    fwrite((void*)(uintptr_t)run, 1, block[1], f);
                    total += block[1];
                    run = 0;
                }
                if (!n) break;
                if (n < step && run) {
                    uint64_t block[2] = { run, hi - run };
                    fwrite(block, 8, 2, f);
                    fwrite((void*)(uintptr_t)run, 1, block[1], f);
                    total += block[1];
                    break;
                }
            }
            at = hi;
        }
        fwrite(end_mark, 8, 2, f);
    }
    int ok = f && !ferror(f);
    if (f && fclose(f) != 0) ok = 0;
    fprintf(stderr, "[gpu] capture %s: %u ranges, %llu MB -> %s\n", ok ? "written" : "FAILED", g_cap_count,
            (unsigned long long)(total >> 20), g_cap_path);
    g_cap_path = NULL;
}

void wd2_gpu_set_backend(const Wd2GpuBackend* b) { g_backend = *b; }
void wd2_gpu_set_memory_check(Wd2GpuMemoryCheck check) { g_check = check; }

static int mem_ok(uint64_t a, uint64_t n) {
    if (a && !(a & 3) && (!g_check || g_check(a, n))) return 1;
    if (g_stats.bad++ < 16)
        fprintf(stderr, "[gpu] refused access to %#llx (%llu bytes)\n", (unsigned long long)a,
                (unsigned long long)n);
    return 0;
}
static uint32_t load32(uint64_t a) { return __atomic_load_n((uint32_t*)(uintptr_t)a, __ATOMIC_ACQUIRE); }
static void store32(uint64_t a, uint32_t v) {
    if (mem_ok(a, 4)) __atomic_store_n((uint32_t*)(uintptr_t)a, v, __ATOMIC_RELEASE);
}
static void store64(uint64_t a, uint64_t v) {
    if (!mem_ok(a, 8)) return;
    if (a & 7) { store32(a, (uint32_t)v); store32(a + 4, (uint32_t)(v >> 32)); }
    else __atomic_store_n((uint64_t*)(uintptr_t)a, v, __ATOMIC_RELEASE);
}
static uint64_t addr48(uint32_t lo, uint32_t hi) { return lo | (uint64_t)(hi & 0xFFFF) << 32; }

/* End-of-pipe style write shared by EVENT_WRITE_EOP and RELEASE_MEM. */
static void write_label(uint64_t a, uint32_t sel, uint32_t lo, uint32_t hi) {
    g_stats.labels++;
    switch (sel) {
    case 0: break;                                            /* interrupt only */
    case 1: store32(a, lo); break;
    case 2: store64(a, lo | (uint64_t)hi << 32); break;
    case 3: store64(a, now_ns() / 10); break;                 /* 100 MHz reference clock */
    case 4: store64(a, now_ns() * 4 / 5); break;              /* 800 MHz core clock */
    default: g_stats.unknown++; break;
    }
}

static int block(Queue* q, const char* why, uint64_t a, uint64_t have, uint64_t want) {
    if (!q->wait || q->wait_addr != a) q->wait_since = now_ns();
    q->wait = why;
    q->wait_addr = a;
    q->wait_have = have;
    q->wait_want = want;
    return 0;
}

static int compare(uint32_t f, uint32_t v, uint32_t ref) {
    switch (f & 7) {
    case 1: return v < ref;
    case 2: return v <= ref;
    case 3: return v == ref;
    case 4: return v != ref;
    case 5: return v >= ref;
    case 6: return v > ref;
    default: return 1;
    }
}

static void copy_mem(uint64_t dst, uint64_t src, uint32_t n) {
    if (n && mem_ok(dst, n) && mem_ok(src, n)) memmove((void*)(uintptr_t)dst, (void*)(uintptr_t)src, n);
}

static void dma_data(const uint32_t* p) {
    uint32_t src_sel = p[0] >> 29 & 3, dst_sel = p[0] >> 20 & 3, n = p[5] & 0x1FFFFF;
    uint64_t src = p[1] | (uint64_t)p[2] << 32, dst = p[3] | (uint64_t)p[4] << 32;
    int src_mem = (src_sel == 0 || src_sel == 3) && !(p[5] >> 26 & 1);
    int dst_mem = (dst_sel == 0 || dst_sel == 3) && !(p[5] >> 27 & 1);
    if (!dst_mem || !n) return;
    if (src_mem) { copy_mem(dst, src, n); return; }
    /* Immediate fill; GDS and registers read as zero. */
    uint32_t v = src_sel == 2 ? p[1] : 0;
    if (!mem_ok(dst, n)) return;
    for (uint32_t i = 0; i + 4 <= n; i += 4) memcpy((void*)(uintptr_t)(dst + i), &v, 4);
}

static void copy_data(const uint32_t* p) {
    uint32_t src_sel = p[0] & 15, dst_sel = p[0] >> 8 & 15, wide = p[0] >> 16 & 1;
    uint64_t src = p[1] | (uint64_t)p[2] << 32, dst = p[3] | (uint64_t)p[4] << 32, v = 0;
    if (dst_sel != 1 && dst_sel != 2 && dst_sel != 5) return;
    if (src_sel == 1 || src_sel == 2) {
        if (!mem_ok(src, wide ? 8 : 4)) return;
        memcpy(&v, (void*)(uintptr_t)src, wide ? 8 : 4);
    } else if (src_sel == 5) {
        v = src;
    } else if (src_sel == 9) {
        v = now_ns() / 10;
    }
    if (wide) store64(dst, v); else store32(dst, (uint32_t)v);
}

/* Runs one type-3 packet: p = payload, n = its dwords. Returns 0 to retry later;
 * *skip receives extra dwords to jump over. */
static int run_packet(Queue* q, uint32_t op, const uint32_t* p, uint32_t n, uint32_t* skip) {
#define NEED(k) do { if (n < (k)) { g_stats.bad++; return 1; } } while (0)
    switch (op) {
    case OP_NOP:
        if (n >= 4 && (p[0] == FLIP_MARK_LABEL || p[0] == FLIP_MARK_LABEL_INTERRUPT)) {
            g_stats.labels++;
            store32(addr48(p[1], p[2]), p[3]);
        } else if (n && (p[0] & WD2_GNM_MAGIC_MASK) == WD2_GNM_MAGIC) {
            uint32_t id = p[0] & 0xFFFF;
            if (id == WD2_GNM_DRAW) g_stats.draws++;
            else if (id == WD2_GNM_DISPATCH) g_stats.dispatches++;
            else if (id == WD2_GNM_WAIT_FLIP_DONE && n >= 3 && p[2] < MAX_BUFFERS && g_buffer_refs[p[2]])
                return block(q, "flip-done", p[2], g_buffer_refs[p[2]], 0);
        }
        return 1;
    case OP_WAIT_REG_MEM: {
        NEED(5);
        if (!(p[0] >> 4 & 1)) return 1; /* register poll: the null GPU is always idle */
        uint64_t a = addr48(p[1] & ~3u, p[2]);
        if (!mem_ok(a, 4)) return 1;
        uint32_t v = load32(a);
        return compare(p[0], v & p[4], p[3]) ? 1 : block(q, "memory", a, v & p[4], p[3]);
    }
    case OP_REWIND:
        NEED(1);
        return __atomic_load_n(p, __ATOMIC_ACQUIRE) >> 31 ? 1
               : block(q, "rewind", (uint64_t)(uintptr_t)p, 0, 1);
    case OP_MEM_SEMAPHORE: {
        NEED(2);
        uint64_t a = addr48(p[0] & ~7u, p[1] & 0xFF);
        uint32_t sel = p[1] >> 29;
        if (!mem_ok(a, 8)) return 1;
        uint64_t* s = (uint64_t*)(uintptr_t)a;
        if (sel == 6) {
            if (p[1] >> 20 & 1) __atomic_store_n(s, 1, __ATOMIC_RELEASE);
            else __atomic_add_fetch(s, 1, __ATOMIC_ACQ_REL);
        } else if (sel == 7) {
            if (!__atomic_load_n(s, __ATOMIC_ACQUIRE)) return block(q, "semaphore", a, 0, 1);
            __atomic_sub_fetch(s, 1, __ATOMIC_ACQ_REL);
        }
        return 1;
    }
    case OP_EOP: {
        NEED(5);
        write_label(addr48(p[1] & ~3u, p[2]), p[2] >> 29, p[3], p[4]);
        return 1;
    }
    case OP_RELEASE_MEM: {
        NEED(6);
        write_label(addr48(p[2] & ~3u, p[3]), p[1] >> 29, p[4], p[5]);
        return 1;
    }
    case OP_EOS: {
        NEED(4);
        uint32_t cmd = p[2] >> 29;
        uint64_t a = addr48(p[1] & ~3u, p[2]);
        g_stats.labels++;
        if (cmd == 2) store32(a, p[3]);
        else for (uint32_t i = 0; i < p[3] >> 16; i++) store32(a + 4 * i, 0); /* GDS */
        return 1;
    }
    case OP_EVENT_WRITE:
        NEED(1);
        /* Occlusion counters: one per render backend, bit 63 = result valid. Nothing
         * is counted: the counters grow with every dump, so every query says
         * "visible", the safe answer. Event 0x38 has the same form, but its payload
         * is a setting and not an address. */
        if (((p[0] & 63) == 0x15 || (p[0] & 63) == 0x39) && n >= 3) {
            static uint64_t samples;
            samples += 4096;
            for (int i = 0; i < 8; i++) store64(addr48(p[1] & ~7u, p[2]) + 16u * (unsigned)i, 1ULL << 63 | samples);
        }
        return 1;
    case OP_WRITE_DATA: {
        NEED(3);
        uint32_t dst = p[0] >> 8 & 15;
        if (dst != 1 && dst != 2 && dst != 5) return 1; /* registers, GDS */
        uint64_t a = addr48(p[1] & ~3u, p[2]);
        g_stats.labels++;
        for (uint32_t i = 3; i < n; i++, a += (p[0] >> 16 & 1) ? 0 : 4) store32(a, p[i]);
        return 1;
    }
    case OP_DMA_DATA: NEED(6); dma_data(p); return 1;
    case OP_COPY_DATA: NEED(5); copy_data(p); return 1;
    case OP_COND_EXEC: {
        NEED(3);
        uint64_t a = addr48(p[0] & ~3u, p[1]);
        if (mem_ok(a, 4) && !load32(a)) *skip = p[n - 1] & 0x3FFF;
        return 1;
    }
    case OP_IB: case OP_IB_CONST: {
        NEED(3);
        uint64_t a = addr48(p[0] & ~3u, p[1]);
        uint32_t dw = p[2] & 0xFFFFF;
        if (op == OP_IB_CONST || !dw) return 1; /* constant engine: no visible effect */
        if (q->depth >= MAX_IB_DEPTH) { g_stats.bad++; return 1; }
        if (mem_ok(a, 4ull * dw)) q->stack[q->depth++] = (Range){ a, 0, dw };
        return 1;
    }
    default:
        /* State and cache packets have no CPU-visible effect. */
        return 1;
    }
#undef NEED
}

/* Runs the innermost range of q. Returns the number of packets executed;
 * stops at a block or at the end of the range. */
static void sync_backend(void) {
    if (!g_backend.sync) return;
    pthread_mutex_unlock(&g_lock);
    g_backend.sync();
    pthread_mutex_lock(&g_lock);
}

/* Labels tell the CPU, or a later wait, that the work before them is done. With
 * a renderer that means waiting for the real GPU, which is slow after every
 * draw. So they are held back, in order, until somebody can notice. */
enum { MAX_HELD = 64, HELD_DWORDS = 16 };
#define HELD_NS 3000000ull
static struct Held { Queue* q; uint32_t op, n, p[HELD_DWORDS]; bool data; } g_held[MAX_HELD];
static uint32_t g_held_count;
static uint64_t g_held_since;

static void release_labels(void) {
    if (!g_held_count) return;
    sync_backend();
    uint32_t skip = 0;
    for (uint32_t i = 0; i < g_held_count; i++) run_packet(g_held[i].q, g_held[i].op, g_held[i].p, g_held[i].n, &skip);
    g_held_count = 0;
}
static bool is_marker(uint32_t op, const uint32_t* p, uint32_t n, uint32_t id) {
    return op == OP_NOP && n && (p[0] & WD2_GNM_MAGIC_MASK) == WD2_GNM_MAGIC && (p[0] & 0xFFFF) == id;
}
static bool hold_label(Queue* q, uint32_t op, const uint32_t* p, uint32_t n) {
    const bool flip = op == OP_NOP && n >= 4 && (p[0] == FLIP_MARK_LABEL || p[0] == FLIP_MARK_LABEL_INTERRUPT);
    if (!g_backend.sync || n > HELD_DWORDS || (!flip && op != OP_EOP && op != OP_EOS && op != OP_RELEASE_MEM && op != OP_WRITE_DATA)) return false;
    if (g_held_count == MAX_HELD) release_labels();
    if (!g_held_count) g_held_since = now_ns();
    struct Held* h = &g_held[g_held_count++];
    h->q = q;
    h->op = op;
    h->n = n;
    h->data = op == OP_WRITE_DATA; /* shaders may read it */
    memcpy(h->p, p, 4ull * n);
    return true;
}
/* A wait for a held label: the renderer runs everything in order, so whatever
 * comes next sees the work before the label. */
static bool wait_is_held(const uint32_t* p, uint32_t n) {
    if (n < 5 || !(p[0] >> 4 & 1)) return false;
    const uint64_t a = addr48(p[1] & ~3u, p[2]);
    for (uint32_t i = g_held_count; i--;) {
        const struct Held* h = &g_held[i];
        uint32_t v;
        if (h->op == OP_EOP && h->n >= 5 && addr48(h->p[1] & ~3u, h->p[2]) == a && (h->p[2] >> 29 == 1 || h->p[2] >> 29 == 2)) v = h->p[3];
        else if (h->op == OP_RELEASE_MEM && h->n >= 6 && addr48(h->p[2] & ~3u, h->p[3]) == a && (h->p[1] >> 29 == 1 || h->p[1] >> 29 == 2)) v = h->p[4];
        else if (h->op == OP_EOS && h->n >= 4 && addr48(h->p[1] & ~3u, h->p[2]) == a && h->p[2] >> 29 == 2) v = h->p[3];
        else if (h->op == OP_WRITE_DATA && h->n == 4 && addr48(h->p[1] & ~3u, h->p[2]) == a) v = h->p[3];
        else continue;
        return compare(p[0], v & p[4], p[3]);
    }
    return false;
}
/* Before a packet that is not held itself. */
static void settle_labels(uint32_t op, const uint32_t* p, uint32_t n) {
    if (!g_backend.sync) return;
    switch (op) {
    case OP_COND_EXEC: case OP_MEM_SEMAPHORE: case OP_COPY_DATA: case OP_DMA_DATA: break;
    case OP_EVENT_WRITE: if (!n || (p[0] >> 8 & 15) != 1) return; break;
    case OP_NOP: {
        if (!is_marker(op, p, n, WD2_GNM_DRAW) && !is_marker(op, p, n, WD2_GNM_DISPATCH)) return;
        bool data = false;
        for (uint32_t i = 0; i < g_held_count; i++) data |= g_held[i].data;
        if (data) release_labels();
        return;
    }
    default: return;
    }
    if (g_held_count) release_labels(); else sync_backend();
}

static int run_range(Queue* q) {
    int ran = 0;
    while (q->depth && ran < SLICE) {
        int level = q->depth - 1;
        Range* r = &q->stack[level];
        if (r->pos >= r->end) { q->depth--; continue; }
        const uint32_t* c = (const uint32_t*)(uintptr_t)r->base + r->pos;
        uint32_t h = *c, type = h >> 30, len = 1, skip = 0;
        if (type == 3) {
            len = 2 + (h >> 16 & 0x3FFF);
        } else if (type == 0) {
            len = 2 + (h >> 16 & 0x3FFF); /* register writes */
        }
        if (type == 1 || !h || len > r->end - r->pos) {
            if (g_stats.bad++ < 16)
                fprintf(stderr, "[gpu] bad packet %#010x at %#llx+%#x/%#x, rest dropped\n", h,
                        (unsigned long long)r->base, r->pos * 4, r->end * 4);
            r->pos = r->end;
            continue;
        }
        if (type == 3) {
            uint32_t op = h >> 8 & 0xFF;
            if (g_held_count && now_ns() - g_held_since > HELD_NS) release_labels();
            settle_labels(op, c + 1, len - 1);
            if (!hold_label(q, op, c + 1, len - 1) && !(op == OP_WAIT_REG_MEM && wait_is_held(c + 1, len - 1)) &&
                !run_packet(q, op, c + 1, len - 1, &skip)) {
                if (!g_backend.sync) return ran;
                /* Finish what the CPU may be waiting for in turn. */
                if (g_held_count) release_labels(); else sync_backend();
                if (!run_packet(q, op, c + 1, len - 1, &skip)) return ran;
            }
            g_op_count[op]++;
            if (g_backend.packet) {
                /* Drawing takes long: let the game submit meanwhile. */
                pthread_mutex_unlock(&g_lock);
                g_backend.packet((int)(q - g_q), op, c + 1, len - 1);
                pthread_mutex_lock(&g_lock);
            }
        }
        q->wait = NULL;
        g_stats.packets++;
        ran++;
        uint32_t left = r->end - r->pos - len;
        r->pos += len + (skip < left ? skip : left);
    }
    return ran;
}

static int run_graphics(void) {
    Queue* q = &g_q[0];
    int ran = 0;
    for (;;) {
        ran += run_range(q);
        if (q->depth || g_head == g_tail) return ran;
        Item it = g_items[g_head++ % MAX_ITEMS];
        ran++;
        if (it.is_flip) {
            /* Counted here, not at submission: the frame that ends with this
             * flip first waits for the same buffer to leave the screen. */
            if (it.buffer >= 0 && it.buffer < MAX_BUFFERS) g_buffer_refs[it.buffer]++;
            g_flips[g_ftail++ % MAX_ITEMS] = it;
            if (g_cap_path && g_flips_reached == g_cap_flip) {
                sync_backend();
                cap_write(it.buffer);
            }
            g_flips_reached++;
            if (g_backend.flip) {
                pthread_mutex_unlock(&g_lock);
                g_backend.flip(it.buffer);
                pthread_mutex_lock(&g_lock);
                release_labels();
            }
        } else {
            cap_range(it.r.base, it.r.pos, it.r.end, 0);
            q->stack[q->depth++] = it.r;
        }
    }
}

static int run_compute(Queue* q) {
    int ran = 0;
    for (;;) {
        if (q->depth) {
            ran += run_range(q);
            uint32_t at = q->depth ? q->stack[0].pos : q->stack[0].end;
            release_labels();
            q->rptr = at;
            if (at >= q->ring_dw) {
                q->rptr = 0;
                if (q->wptr == q->ring_dw) q->wptr = 0;
            }
            if (q->read_ptr) store32(q->read_ptr, q->rptr);
        }
        if (q->depth || q->rptr == q->wptr) return ran;
        q->stack[0] = (Range){ q->ring, q->rptr, q->wptr > q->rptr ? q->wptr : q->ring_dw };
        q->depth = 1;
        cap_range(q->ring, q->rptr, q->stack[0].end, (uint32_t)(q - g_q));
    }
}

static int run_flip(uint64_t now) {
    if (g_fhead == g_ftail || now < g_next_flip) return 0;
    int32_t b = g_flips[g_fhead++ % MAX_ITEMS].buffer;
    if (g_shown >= 0 && g_shown < MAX_BUFFERS) g_buffer_refs[g_shown]--;
    g_shown = b;
    g_stats.flips++;
    uint64_t step = VBLANK_NS * (uint64_t)(g_fps_limit < 0 ? g_flip_rate + 1 : g_fps_limit == 30 ? 2 : g_fps_limit ? 1 : 0);
    g_next_flip = g_next_flip + step > now ? g_next_flip + step : now + step;
    return 1;
}

static void* gpu_main(void* unused) {
    (void)unused;
    pthread_mutex_lock(&g_lock);
    for (;;) {
        int ran = run_flip(now_ns()) + run_graphics();
        release_labels();
        int busy = g_q[0].depth || g_fhead != g_ftail;
        for (int i = 1; i <= MAX_COMPUTE; i++) {
            if (!g_q[i].used) continue;
            ran += run_compute(&g_q[i]);
            busy |= g_q[i].depth;
        }
        if (ran) {
            pthread_mutex_unlock(&g_lock);
            pthread_mutex_lock(&g_lock);
        } else if (busy) {
            /* Waiting for the CPU or a vblank: poll once a millisecond. */
            pthread_mutex_unlock(&g_lock);
            nanosleep(&(struct timespec){ 0, 1000000 }, NULL);
            pthread_mutex_lock(&g_lock);
        } else {
            pthread_cond_wait(&g_cond, &g_lock);
        }
    }
    return NULL;
}

/* Called with g_lock held after queueing work. */
static void kick_locked(void) {
    if (!g_started) {
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 16u << 20); /* shader compilers recurse deeply */
        int err = pthread_create(&t, &at, gpu_main, NULL);
        pthread_attr_destroy(&at);
        if (err != 0) {
            fprintf(stderr, "[gpu] cannot start the GPU thread\n");
            return;
        }
        pthread_detach(t);
        g_started = 1;
    }
    pthread_cond_signal(&g_cond);
}

/* Waits for room in the graphics FIFO. Called and returns with g_lock held. */
static void push_item(const Item* it) {
    while (g_tail - g_head >= MAX_ITEMS || g_ftail - g_fhead >= MAX_ITEMS / 2) {
        pthread_mutex_unlock(&g_lock);
        nanosleep(&(struct timespec){ 0, 1000000 }, NULL);
        pthread_mutex_lock(&g_lock);
    }
    g_items[g_tail++ % MAX_ITEMS] = *it;
    kick_locked();
}

bool wd2_gpu_submit(uint32_t count, const uint64_t* dcb, const uint32_t* dcb_bytes) {
    if (!count || !dcb || !dcb_bytes) return false;
    pthread_mutex_lock(&g_lock);
    g_stats.submits++;
    for (uint32_t i = 0; i < count; i++) {
        Item it = { 0, { dcb[i], 0, dcb_bytes[i] / 4 }, 0, 0 };
        if (it.r.end && mem_ok(dcb[i], dcb_bytes[i])) push_item(&it);
    }
    pthread_mutex_unlock(&g_lock);
    return true;
}

void wd2_gpu_submit_flip(int32_t buffer_index, int64_t flip_arg) {
    Item it = { 1, { 0, 0, 0 }, buffer_index, flip_arg };
    pthread_mutex_lock(&g_lock);
    push_item(&it);
    pthread_mutex_unlock(&g_lock);
}

int wd2_gpu_map_compute(uint64_t ring, uint32_t ring_dwords, uint64_t read_ptr) {
    int id = 0;
    pthread_mutex_lock(&g_lock);
    if (ring_dwords && mem_ok(ring, 4ull * ring_dwords))
        for (int i = 1; i <= MAX_COMPUTE && !id; i++)
            if (!g_q[i].used) id = i;
    if (id) {
        memset(&g_q[id], 0, sizeof g_q[id]);
        g_q[id].used = g_q[id].compute = 1;
        g_q[id].ring = ring;
        g_q[id].ring_dw = ring_dwords;
        g_q[id].read_ptr = read_ptr;
    }
    pthread_mutex_unlock(&g_lock);
    return id;
}

bool wd2_gpu_unmap_compute(int id) {
    if (id < 1 || id > MAX_COMPUTE) return false;
    pthread_mutex_lock(&g_lock);
    bool was = g_q[id].used;
    g_q[id].used = 0;
    pthread_mutex_unlock(&g_lock);
    return was;
}

bool wd2_gpu_dingdong(int id, uint32_t next) {
    if (id < 1 || id > MAX_COMPUTE) return false;
    pthread_mutex_lock(&g_lock);
    bool ok = g_q[id].used && next <= g_q[id].ring_dw;
    if (ok) {
        g_q[id].wptr = next; /* may equal ring_dw; run_compute() wraps it */
        kick_locked();
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

void wd2_gpu_limit_fps(int fps) {
    pthread_mutex_lock(&g_lock);
    g_fps_limit = fps;
    pthread_mutex_unlock(&g_lock);
}

void wd2_gpu_set_flip_rate(int rate) {
    pthread_mutex_lock(&g_lock);
    g_flip_rate = rate < 0 ? 0 : rate > 2 ? 2 : rate;
    pthread_mutex_unlock(&g_lock);
}

void wd2_gpu_get_stats(Wd2GpuStats* out) {
    pthread_mutex_lock(&g_lock);
    *out = g_stats;
    pthread_mutex_unlock(&g_lock);
}

void wd2_gpu_dump(FILE* out) {
    /* Used while the process is being stopped, so never wait for the lock. */
    int locked = pthread_mutex_trylock(&g_lock) == 0;
    fprintf(out, "[gpu] submits=%llu flips=%llu packets=%llu draws=%llu dispatches=%llu labels=%llu "
                 "unknown=%llu bad=%llu queued=%u flips_pending=%u shown=%d%s\n",
            (unsigned long long)g_stats.submits, (unsigned long long)g_stats.flips,
            (unsigned long long)g_stats.packets, (unsigned long long)g_stats.draws,
            (unsigned long long)g_stats.dispatches, (unsigned long long)g_stats.labels,
            (unsigned long long)g_stats.unknown, (unsigned long long)g_stats.bad, g_tail - g_head,
            g_ftail - g_fhead, g_shown, locked ? "" : " (running)");
    for (int i = 0; i <= MAX_COMPUTE; i++) {
        const Queue* q = &g_q[i];
        if (i && !q->used) continue;
        fprintf(out, "[gpu] queue %d %s rptr=%#x wptr=%#x depth=%d", i, i ? "compute" : "graphics",
                q->rptr, q->wptr, q->depth);
        if (q->depth && q->wait)
            fprintf(out, " waits for %s at %#llx: have %#llx want %#llx for %llu ms", q->wait,
                    (unsigned long long)q->wait_addr, (unsigned long long)q->wait_have,
                    (unsigned long long)q->wait_want,
                    (unsigned long long)((now_ns() - q->wait_since) / 1000000));
        fputc('\n', out);
    }
    fprintf(out, "[gpu] opcodes:");
    for (int i = 0; i < 256; i++)
        if (g_op_count[i]) fprintf(out, " %02x:%llu", i, (unsigned long long)g_op_count[i]);
    fputc('\n', out);
    if (locked) pthread_mutex_unlock(&g_lock);
}

bool wd2_gnm_emit(uint32_t* cmd, uint32_t size, Wd2GnmOp op, const uint32_t* args, uint32_t n) {
    if (!cmd || size < 2 || n > size - 2 || size - 2 > 0x3FFF) return false;
    cmd[0] = 0xC0001000u | (size - 2) << 16;
    cmd[1] = WD2_GNM_MAGIC | (uint32_t)op;
    for (uint32_t i = 2; i < size; i++) cmd[i] = i - 2 < n ? args[i - 2] : 0;
    return true;
}
