#include "host_fibers.h"
#include "native_bridge.h"

#include <stdio.h>
#include <string.h>

/*
 * libSceFiber: cooperative contexts with guest-owned stacks.
 *
 * Shims run on the calling guest stack, so a context switch only has to swap
 * the host callee-saved state and rsp inside the shim. A fiber may resume on a
 * different thread than it left; the dispatcher re-reads the thread's guest FS
 * base after every handler for that reason.
 */
#include "wd2_os.h"
#ifdef WD2_OS
#include <stdlib.h>

#define FIBER_ERROR_NULL ((int)0x80590001)
#define FIBER_ERROR_INVALID ((int)0x80590004)
#define FIBER_ERROR_PERMISSION ((int)0x80590005)
#define FIBER_ERROR_STATE ((int)0x80590006)
#define FIBER_MAGIC 0x3246445732424957ULL

enum { ST_IDLE = 1, ST_RUNNING = 2, ST_LEAVING = 3 };

/* Lives inside the guest's 256-byte SceFiber object. */
typedef struct Fiber {
    uint64_t magic;
    volatile LONG state;
    uint32_t started;
    uint64_t entry;
    uint64_t arg_init;
    uint64_t arg_run;
    uint8_t* context;
    uint64_t context_size;
    uint64_t rsp;
    char name[32];
    uint8_t* host_stack; /* lifted code only: its C frames cannot share the guest stack */
} Fiber;
_Static_assert(sizeof(Fiber) <= 256, "SceFiber is 256 bytes");

typedef struct FiberThread {
    Fiber* current;
    Fiber* leaving; /* its context is saved once the switch has completed */
    uint64_t rsp;   /* thread context while a fiber runs */
    uint64_t arg_return;
} FiberThread;

static DWORD g_slot = TLS_OUT_OF_INDEXES;

/* Host ABI (native_trampoline.S, native_switch.S): save callee-saved state, store rsp, load the other rsp. */
void wd2_fiber_swap(uint64_t* save_rsp, uint64_t load_rsp);

/* noinline: after a switch the caller may be on another thread. */
static __attribute__((noinline)) FiberThread* fiber_thread(void) {
    FiberThread* t = (FiberThread*)TlsGetValue(g_slot);
    if (!t) {
        t = (FiberThread*)calloc(1, sizeof(*t));
        TlsSetValue(g_slot, t);
    }
    return t;
}

static void fiber_arrived(void) {
    FiberThread* t = fiber_thread();
    if (t->leaving) {
        InterlockedExchange(&t->leaving->state, ST_IDLE);
        t->leaving = NULL;
    }
}

/* First code on a new fiber stack. */
static void fiber_boot(void) {
    fiber_arrived();
    Fiber* f = fiber_thread()->current;
    if (wd2_guest_is_lifted()) {
#ifdef __x86_64__
        __asm__ __volatile__("wrfsbase %0" :: "r"(wd2_native_bridge_current_guest_fs()));
#endif
        wd2_guest_enter(f->entry, f->arg_init, f->arg_run,
                        ((uint64_t)(uintptr_t)f->context + f->context_size - 0x40) & ~0xFULL);
    } else {
        wd2_native_guest_call2(f->entry, f->arg_init, f->arg_run);
    }
    fprintf(stderr, "[fiber] entry %#llx returned\n", (unsigned long long)f->entry);
    fflush(stderr);
    wd2_os_exit(3);
}

static int fiber_claim(Fiber* f) {
    if (!f) return FIBER_ERROR_NULL;
    if (f->magic != FIBER_MAGIC) return FIBER_ERROR_INVALID;
    for (;;) {
        LONG s = InterlockedCompareExchange(&f->state, ST_RUNNING, ST_IDLE);
        if (s == ST_IDLE) return 0;
        if (s != ST_LEAVING) return FIBER_ERROR_STATE;
        SwitchToThread(); /* another thread is a few instructions from saving it */
    }
}

#define HOST_STACK_SIZE (1u << 20)

static uint8_t* host_stack_get(void);

static uint64_t fiber_target_rsp(Fiber* f) {
    if (f->started) return f->rsp;
    f->started = 1;
    /* wd2_fiber_swap pops 0x100 bytes of saved state, then continues in fiber_boot. */
    uint64_t top = ((uint64_t)(uintptr_t)f->context + f->context_size) & ~0xFULL;
    if (wd2_guest_is_lifted()) {
        f->host_stack = host_stack_get();
        top = (uint64_t)(uintptr_t)f->host_stack + HOST_STACK_SIZE;
    }
#ifdef __aarch64__
    uint64_t rsp = top - 0x40 - 0x100;
    memset((void*)(uintptr_t)rsp, 0, 0x140); /* FPCR 0: round to nearest, no flushing */
    *(uint64_t*)(uintptr_t)(rsp + 0x58) = (uint64_t)(uintptr_t)fiber_boot; /* x30 */
#else
    uint64_t rsp = top - 0x50 - 0x100; /* fiber_boot starts at rsp % 16 == 8, as after a call */
    memset((void*)(uintptr_t)rsp, 0, 0x140);
    uint32_t mxcsr = 0x1F80;
    uint16_t fcw = 0x37F;
    memcpy((void*)(uintptr_t)(rsp + 0xA0), &mxcsr, 4);
    memcpy((void*)(uintptr_t)(rsp + 0xA4), &fcw, 2);
    *(uint64_t*)(uintptr_t)(rsp + 0x100) = (uint64_t)(uintptr_t)fiber_boot;
#endif
    return rsp;
}

/* Host stacks of finalized fibers are reused. */
static uint8_t* g_free_stacks;
static CRITICAL_SECTION g_stack_lock;
static uint8_t* host_stack_get(void) {
    EnterCriticalSection(&g_stack_lock);
    uint8_t* s = g_free_stacks;
    if (s) g_free_stacks = *(uint8_t**)s;
    LeaveCriticalSection(&g_stack_lock);
    if (!s) s = (uint8_t*)wd2_os_alloc_pages(HOST_STACK_SIZE);
    if (!s) {
        fprintf(stderr, "[fiber] out of memory for host stacks\n");
        wd2_os_exit(3);
    }
    return s;
}
static void host_stack_put(uint8_t* s) {
    if (!s) return;
    EnterCriticalSection(&g_stack_lock);
    *(uint8_t**)s = g_free_stacks;
    g_free_stacks = s;
    LeaveCriticalSection(&g_stack_lock);
}

static uint64_t arg(Wd2ImportCall* c, unsigned i) { return i < c->argc ? c->args[i] : 0; }

static int64_t f_init(Wd2ImportCall* c, void* u) {
    (void)u;
    Fiber* f = (Fiber*)(uintptr_t)arg(c, 0);
    if (!f || !arg(c, 2)) return FIBER_ERROR_NULL;
    memset(f, 0, 256);
    f->entry = arg(c, 2);
    f->arg_init = arg(c, 3);
    f->context = (uint8_t*)(uintptr_t)arg(c, 4);
    f->context_size = arg(c, 5);
    if (arg(c, 1)) strncpy(f->name, (const char*)(uintptr_t)arg(c, 1), sizeof(f->name) - 1);
    f->state = ST_IDLE;
    f->magic = FIBER_MAGIC;
    static LONG logged;
    if (InterlockedIncrement(&logged) == 1)
        fprintf(stderr, "[fiber] init name=%s stack=%llu bytes\n", f->name, (unsigned long long)f->context_size);
    return 0;
}

static int64_t f_finalize(Wd2ImportCall* c, void* u) {
    (void)u;
    Fiber* f = (Fiber*)(uintptr_t)arg(c, 0);
    int r = fiber_claim(f);
    if (r) return r;
    f->magic = 0;
    host_stack_put(f->host_stack);
    f->host_stack = NULL;
    return 0;
}

static int64_t f_run(Wd2ImportCall* c, void* u) {
    (void)u;
    Fiber* f = (Fiber*)(uintptr_t)arg(c, 0);
    uint64_t* out = (uint64_t*)(uintptr_t)arg(c, 2);
    FiberThread* t = fiber_thread();
    if (t->current) return FIBER_ERROR_PERMISSION;
    int r = fiber_claim(f);
    if (r) return r;
    f->arg_run = arg(c, 1);
    t->current = f;
    wd2_fiber_swap(&t->rsp, fiber_target_rsp(f));
    /* The thread context never migrates, so t is still ours. */
    fiber_arrived();
    if (out) *out = t->arg_return;
    return 0;
}

static int64_t f_switch(Wd2ImportCall* c, void* u) {
    (void)u;
    Fiber* f = (Fiber*)(uintptr_t)arg(c, 0);
    uint64_t* out = (uint64_t*)(uintptr_t)arg(c, 2);
    FiberThread* t = fiber_thread();
    Fiber* self = t->current;
    if (!self) return FIBER_ERROR_PERMISSION;
    int r = fiber_claim(f);
    if (r) return r;
    f->arg_run = arg(c, 1);
    InterlockedExchange(&self->state, ST_LEAVING);
    t->leaving = self;
    t->current = f;
    wd2_fiber_swap(&self->rsp, fiber_target_rsp(f));
    fiber_arrived();
    if (out) *out = self->arg_run;
    return 0;
}

static int64_t f_return(Wd2ImportCall* c, void* u) {
    (void)u;
    uint64_t* out = (uint64_t*)(uintptr_t)arg(c, 1);
    FiberThread* t = fiber_thread();
    Fiber* self = t->current;
    if (!self) return FIBER_ERROR_PERMISSION;
    t->arg_return = arg(c, 0);
    InterlockedExchange(&self->state, ST_LEAVING);
    t->leaving = self;
    t->current = NULL;
    wd2_fiber_swap(&self->rsp, t->rsp);
    fiber_arrived();
    if (out) *out = self->arg_run;
    return 0;
}

static int64_t f_self(Wd2ImportCall* c, void* u) {
    (void)u;
    Fiber** out = (Fiber**)(uintptr_t)arg(c, 0);
    if (!out) return FIBER_ERROR_NULL;
    Fiber* f = fiber_thread()->current;
    if (!f) return FIBER_ERROR_PERMISSION;
    *out = f;
    return 0;
}

static int64_t f_info(Wd2ImportCall* c, void* u) {
    (void)u;
    Fiber* f = (Fiber*)(uintptr_t)arg(c, 0);
    uint64_t* info = (uint64_t*)(uintptr_t)arg(c, 1); /* first qword holds the caller's size */
    if (!f || !info) return FIBER_ERROR_NULL;
    if (f->magic != FIBER_MAGIC) return FIBER_ERROR_INVALID;
    info[1] = f->entry;
    info[2] = f->arg_init;
    info[3] = (uint64_t)(uintptr_t)f->context;
    info[4] = f->context_size;
    memcpy(&info[5], f->name, 32);
    return 0;
}

unsigned wd2_host_register_fiber_shims(Wd2ImportDispatcher* d) {
    g_slot = TlsAlloc();
    InitializeCriticalSection(&g_stack_lock);
    unsigned n = 0;
    n += wd2_dispatcher_register_nid(d, "hVYD7Ou2pCQ", f_init, NULL); /* _sceFiberInitializeImpl */
    n += wd2_dispatcher_register_nid(d, "JeNX5F-NzQU", f_finalize, NULL);
    n += wd2_dispatcher_register_nid(d, "a0LLrZWac0M", f_run, NULL);
    n += wd2_dispatcher_register_nid(d, "PFT2S-tJ7Uk", f_switch, NULL);
    n += wd2_dispatcher_register_nid(d, "B0ZX2hx9DMw", f_return, NULL);
    n += wd2_dispatcher_register_nid(d, "p+zLIOg27zU", f_self, NULL);
    n += wd2_dispatcher_register_nid(d, "uq2Y5BFz0PE", f_info, NULL);
    return n;
}
#else
unsigned wd2_host_register_fiber_shims(Wd2ImportDispatcher* d) { (void)d; return 0; }
#endif
