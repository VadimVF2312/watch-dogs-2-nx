#include "wd2_os.h"

#ifdef WD2_OS_WINDOWS
int wd2_os_thread_start(Wd2ThreadHandle* t, size_t stack_size, bool detached, void* (*fn)(void*), void* arg) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    if (stack_size) pthread_attr_setstacksize(&attr, stack_size);
    if (detached) pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    const int r = pthread_create(t, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return r;
}
void wd2_os_thread_join(Wd2ThreadHandle t) { pthread_join(t, NULL); }
void wd2_os_thread_detach(Wd2ThreadHandle t) { pthread_detach(t); }

void* wd2_os_alloc_pages(size_t size) { return VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); }
void wd2_os_free_pages(void* p) { if (p) VirtualFree(p, 0, MEM_RELEASE); }

uint64_t wd2_os_realtime_ns(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    const uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime; /* 100 ns since 1601 */
    return (t - 116444736000000000ULL) * 100ULL;
}
uint64_t wd2_os_monotonic_ns(void) {
    static uint64_t freq;
    LARGE_INTEGER c;
    if (!freq) {
        QueryPerformanceFrequency(&c);
        freq = (uint64_t)c.QuadPart;
    }
    QueryPerformanceCounter(&c);
    return (uint64_t)((unsigned __int128)(uint64_t)c.QuadPart * 1000000000ULL / freq);
}

void wd2_os_exit(int code) {
    TerminateProcess(GetCurrentProcess(), (UINT)code);
    for (;;) Sleep(1000);
}
#endif
