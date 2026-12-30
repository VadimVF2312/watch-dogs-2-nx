#include "wd2_os.h"

#ifdef __SWITCH__
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void LeaveCriticalSection(CRITICAL_SECTION* m) {
    /* The game may unlock a mutex it does not hold; Windows tolerates that. */
    if (m->counter && mutexIsLockedByCurrentThread(&m->lock)) rmutexUnlock(m);
}

BOOL SleepConditionVariableCS(CONDITION_VARIABLE* c, CRITICAL_SECTION* m, DWORD ms) {
    /* condvarWait releases the kernel lock whatever the depth is. */
    const u32 depth = m->counter;
    m->counter = 0;
    const Result r = condvarWaitTimeout(c, &m->lock, ms == INFINITE ? UINT64_MAX : (u64)ms * 1000000);
    m->counter = depth;
    return R_SUCCEEDED(r);
}

struct Wd2Thread {
    Thread t; /* first */
    void* (*fn)(void*);
    void* arg;
    struct Wd2Thread* next;
};

static Mutex g_detached_lock;
static struct Wd2Thread* g_detached;

static void thread_entry(void* p) {
    struct Wd2Thread* t = p;
    t->fn(t->arg);
}

/* A thread cannot free its own stack: finished ones go when the next one starts. */
static void reap_detached(void) {
    mutexLock(&g_detached_lock);
    for (struct Wd2Thread** p = &g_detached; *p;) {
        struct Wd2Thread* t = *p;
        s32 i;
        if (R_SUCCEEDED(svcWaitSynchronization(&i, &t->t.handle, 1, 0))) {
            *p = t->next;
            threadClose(&t->t);
            free(t);
        } else {
            p = &t->next;
        }
    }
    mutexUnlock(&g_detached_lock);
}

int wd2_os_thread_start(Wd2ThreadHandle* out, size_t stack_size, bool detached, void* (*fn)(void*), void* arg) {
    reap_detached();
    struct Wd2Thread* t = calloc(1, sizeof *t);
    if (!t) return 1;
    t->fn = fn;
    t->arg = arg;
    /* 0x3B is the only priority that cores 0-2 share out in time slices. The
     * game has threads that spin, so everything runs there. */
    if (R_FAILED(threadCreate(&t->t, thread_entry, t, NULL, (stack_size + 0xFFF) & ~(size_t)0xFFF, 0x3B, -2))) {
        free(t);
        return 1;
    }
    u64 cores = 0;
    if (R_SUCCEEDED(svcGetInfo(&cores, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)))
        svcSetThreadCoreMask(t->t.handle, -1, (u32)cores & 7); /* core 3 belongs to the system */
    *out = t; /* before the thread runs: it may read its own record */
    if (R_FAILED(threadStart(&t->t))) {
        threadClose(&t->t);
        free(t);
        return 1;
    }
    if (detached) wd2_os_thread_detach(t);
    return 0;
}
void wd2_os_thread_join(Wd2ThreadHandle t) {
    threadWaitForExit(&t->t);
    threadClose(&t->t);
    free(t);
}
void wd2_os_thread_detach(Wd2ThreadHandle t) {
    mutexLock(&g_detached_lock);
    t->next = g_detached;
    g_detached = t;
    mutexUnlock(&g_detached_lock);
}

void* wd2_os_alloc_pages(size_t size) {
    void* p = memalign(0x1000, size);
    if (p) memset(p, 0, size);
    return p;
}
void wd2_os_free_pages(void* p) { free(p); }

uint64_t wd2_os_realtime_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
uint64_t wd2_os_monotonic_ns(void) { return armTicksToNs(armGetSystemTick()); }

void wd2_os_exit(int code) {
    (void)code;
    svcExitProcess();
}
#endif
