#pragma once
#include "orbis_types.h"
#include <stddef.h>
#include <stdint.h>

/*
 * Host-side libkernel / libScePosix shim surface (subset used so far).
 * Signatures follow the public Orbis ABI notes; all pointers are guest/host
 * pointers in the native x86-64 host runner and become translated guest
 * addresses in a real recompiled Switch runtime.
 */

#ifdef __cplusplus
extern "C" {
#endif

/* ---- time ---- */
uint64_t wd2_kernel_get_process_time(void);
int      wd2_kernel_clock_gettime(int clock_id, void* ts);
int      wd2_kernel_gettimeofday(void* tv);
uint64_t wd2_kernel_get_tsc_frequency(void);
uint64_t wd2_kernel_read_tsc(void);
int      wd2_kernel_usleep(uint32_t usec);

/* ---- memory ---- */
int      wd2_kernel_allocate_direct_memory(int64_t search_start, int64_t search_len,
                                           size_t len, size_t alignment, int memory_type,
                                           int64_t* phys_addr_out);
int      wd2_kernel_release_direct_memory(int64_t start, size_t len);
int      wd2_kernel_map_direct_memory(void** addr_out, size_t len, int prot, int flags,
                                      int64_t phys_addr, size_t alignment);
int      wd2_kernel_allocate_main_direct_memory(size_t len, size_t alignment, int memory_type,
                                                int64_t* phys_addr_out);
int      wd2_kernel_map_flexible_memory(void** addr_out, size_t len, int prot, int flags);
int      wd2_kernel_available_flexible_memory_size(size_t* out);
uint64_t wd2_kernel_get_direct_memory_size(void);
int      wd2_kernel_reserve_virtual_range(void** addr_out, size_t len, int flags, size_t alignment);
int      wd2_kernel_munmap(void* addr, size_t len);
int      wd2_kernel_mprotect(void* addr, size_t len, int prot);
int      wd2_kernel_query_memory_protection(void* addr, void** start, void** end, int* prot);
int      wd2_kernel_is_stack(void* addr, void** start, void** end);
int      wd2_kernel_batch_map(const void* entries, size_t count, void* done);
int      wd2_kernel_virtual_query(const void* addr, int flags, void* info, size_t info_size);

/* ---- files ---- */
int      wd2_kernel_open(const char* path, int flags, uint32_t mode);
int64_t  wd2_kernel_read(int fd, void* buf, size_t n);
int64_t  wd2_kernel_write(int fd, const void* buf, size_t n);
int64_t  wd2_kernel_lseek(int fd, int64_t offset, int whence);
int      wd2_kernel_close(int fd);
int      wd2_kernel_fstat(int fd, void* stat_out);
int      wd2_kernel_stat(const char* path, void* stat_out);
int      wd2_kernel_getdents(int fd, void* buf, size_t n);
int      wd2_kernel_mkdir(const char* path, uint32_t mode);
int      wd2_kernel_rmdir(const char* path);
int      wd2_kernel_unlink(const char* path);
int      wd2_kernel_rename(const char* from, const char* to);
int      wd2_kernel_fsync(int fd);
int      wd2_kernel_ftruncate(int fd, int64_t len);

/* ---- synchronisation primitives (single-thread boot approximation) ---- */
int      wd2_kernel_create_sema(const void* opt, int init_count, int max_count, const char* name);
int      wd2_kernel_delete_sema(int sema);
int      wd2_kernel_signal_sema(int sema, int count);
int      wd2_kernel_wait_sema(int sema, int need, const void* timeout);
int      wd2_kernel_poll_sema(int sema, int need);
int      wd2_kernel_create_event_flag(const void* opt, const char* name);
int      wd2_kernel_delete_event_flag(int ef);
int      wd2_kernel_set_event_flag(int ef, uint64_t bits, int mode);
int      wd2_kernel_clear_event_flag(int ef, uint64_t bits);
int      wd2_kernel_wait_event_flag(int ef, uint64_t bits, int mode, uint64_t* out_bits,
                                    const void* timeout);
int      wd2_kernel_poll_event_flag(int ef, uint64_t bits, int mode, uint64_t* out_bits);
int      wd2_kernel_create_equeue(const char* name, uint32_t attr, int* out_eq);
int      wd2_kernel_delete_equeue(int eq);
int      wd2_kernel_wait_equeue(int eq, void* events, int count, int* out_count, void* timeout);

/* ---- per-thread local storage slots (single-thread approximation) ---- */
int      wd2_kernel_tls_alloc(int32_t* out_index, int32_t flags);
void*    wd2_kernel_tls_get(int32_t index);
int      wd2_kernel_tls_set(int32_t index, void* value);
int      wd2_kernel_tls_free(int32_t index);

/* ---- threads / pthread compat (single-threaded no-ops for now) ---- */
int      wd2_kernel_is_neo_mode(void);
int      wd2_kernel_get_module_info(const void* id, void* out, size_t out_size);
int      wd2_kernel_get_module_list(int* out, size_t count, size_t* out_count);
int      wd2_posix_pthread_attr_init(void* attr);
int      wd2_posix_pthread_attr_destroy(void* attr);
int      wd2_posix_pthread_attr_setdetachstate(void* attr, int state);
int      wd2_posix_pthread_attr_setstacksize(void* attr, size_t size);
int      wd2_posix_pthread_mutexattr_init(void* attr);
int      wd2_posix_pthread_mutexattr_destroy(void* attr);
int      wd2_posix_pthread_mutexattr_settype(void* attr, int type);
int      wd2_posix_pthread_mutex_init(void* mutex, const void* attr);
int      wd2_posix_pthread_mutex_destroy(void* mutex);
int      wd2_posix_pthread_mutex_lock(void* mutex);
int      wd2_posix_pthread_mutex_trylock(void* mutex);
int      wd2_posix_pthread_mutex_unlock(void* mutex);
uint64_t wd2_posix_pthread_self(void);
int      wd2_posix_pthread_join(uint64_t thread, void** retval);
int      wd2_posix_pthread_setschedparam(uint64_t thread, int policy, const void* param);
int      wd2_sce_pthread_cond_init(void* cond, const void* attr);
int      wd2_sce_pthread_mutex_init(void* mutex, const void* attr);
int      wd2_posix_sem_init(void* sem, int pshared, unsigned value);
int      wd2_posix_sem_destroy(void* sem);
int      wd2_posix_sem_post(void* sem);
int      wd2_posix_sem_wait(void* sem);
int      wd2_posix_sem_timedwait(void* sem, const void* abs_timeout);

#ifdef __cplusplus
}
#endif
