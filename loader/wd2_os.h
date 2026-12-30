#pragma once
/*
 * What the guest thread runtime needs from the operating system.
 *
 * host_threads.c, host_fibers.c, native_bridge.c and recomp/lifted_host.c are
 * the same code on Windows and on the Switch. They were written against a small
 * part of Win32; on the Switch this header provides exactly that part on libnx
 * (wd2_os_switch.c), so the PC boot exercises the shared logic.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__SWITCH__)
#include <switch.h>
#define WD2_OS 1

typedef int32_t LONG;
typedef int64_t LONG64;
typedef uint32_t DWORD;
typedef int BOOL;
#define INFINITE 0xFFFFFFFFu
#define ERROR_TIMEOUT 1460u
#define TLS_OUT_OF_INDEXES 0xFFFFFFFFu

#define InterlockedIncrement(p) __atomic_add_fetch((p), 1, __ATOMIC_SEQ_CST)
#define InterlockedIncrement64(p) __atomic_add_fetch((p), 1, __ATOMIC_SEQ_CST)
#define InterlockedAdd64(p, v) __atomic_add_fetch((p), (v), __ATOMIC_SEQ_CST)
#define InterlockedExchange(p, v) __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
#define InterlockedExchange64(p, v) __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
#define InterlockedCompareExchange(p, v, old) __sync_val_compare_and_swap((p), (old), (v))
#define InterlockedCompareExchange64(p, v, old) __sync_val_compare_and_swap((p), (old), (v))
#define MemoryBarrier() __sync_synchronize()

/* A CRITICAL_SECTION may be entered again by its owner. */
typedef RMutex CRITICAL_SECTION;
typedef CondVar CONDITION_VARIABLE;
#define CONDITION_VARIABLE_INIT 0
static inline void InitializeCriticalSection(CRITICAL_SECTION* m) { rmutexInit(m); }
static inline void DeleteCriticalSection(CRITICAL_SECTION* m) { (void)m; }
static inline void EnterCriticalSection(CRITICAL_SECTION* m) { rmutexLock(m); }
static inline BOOL TryEnterCriticalSection(CRITICAL_SECTION* m) { return rmutexTryLock(m); }
void LeaveCriticalSection(CRITICAL_SECTION* m);
static inline void InitializeConditionVariable(CONDITION_VARIABLE* c) { condvarInit(c); }
static inline void WakeConditionVariable(CONDITION_VARIABLE* c) { condvarWakeOne(c); }
static inline void WakeAllConditionVariable(CONDITION_VARIABLE* c) { condvarWakeAll(c); }
/* On failure GetLastError() is ERROR_TIMEOUT: the wait has no other failure. */
BOOL SleepConditionVariableCS(CONDITION_VARIABLE* c, CRITICAL_SECTION* m, DWORD ms);
static inline DWORD GetLastError(void) { return ERROR_TIMEOUT; }

static inline DWORD TlsAlloc(void) { return (DWORD)threadTlsAlloc(NULL); }
static inline void* TlsGetValue(DWORD slot) { return threadTlsGet((s32)slot); }
static inline void TlsSetValue(DWORD slot, void* v) { threadTlsSet((s32)slot, v); }

static inline DWORD GetCurrentThreadId(void) { return threadGetCurHandle(); }
static inline uint64_t GetTickCount64(void) { return armTicksToNs(armGetSystemTick()) / 1000000u; }
static inline DWORD GetTickCount(void) { return (DWORD)GetTickCount64(); }
static inline void SwitchToThread(void) { svcSleepThread(YieldType_ToAnyThread); }
static inline void Sleep(DWORD ms) { svcSleepThread(ms ? (s64)ms * 1000000 : (s64)YieldType_ToAnyThread); }

typedef struct Wd2Thread* Wd2ThreadHandle;

#elif defined(__CYGWIN__) || defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <pthread.h>
#define WD2_OS 1
#define WD2_OS_WINDOWS 1
typedef pthread_t Wd2ThreadHandle;
#endif

#ifdef WD2_OS
/* Threads. Returns 0 on success. A detached thread must not be joined. */
int wd2_os_thread_start(Wd2ThreadHandle* t, size_t stack_size, bool detached, void* (*fn)(void*), void* arg);
void wd2_os_thread_join(Wd2ThreadHandle t);
void wd2_os_thread_detach(Wd2ThreadHandle t);

/* Zeroed, page-aligned memory. */
void* wd2_os_alloc_pages(size_t size);
void wd2_os_free_pages(void* p);

/* Wall clock and monotonic clock in nanoseconds. */
uint64_t wd2_os_realtime_ns(void);
uint64_t wd2_os_monotonic_ns(void);

/* Ends the process without unwinding other threads. */
__attribute__((noreturn)) void wd2_os_exit(int code);
#endif
