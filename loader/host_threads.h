#pragma once
#include "import_dispatch.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Guest thread / synchronization runtime of the PC runner and of the Switch
 * build. Implements real blocking pthread-style primitives, keyed by guest
 * object address, on top of wd2_os.h.
 */

/* Initializes host synchronization state and the current-thread TLS slot.
 * Call once before any guest thread is started. */
void wd2_host_threads_init(void);

/* Optional PT_TLS image copied into each guest thread's variant-II TLS block
 * (at tp - round_up(memsz, align)). */
void wd2_host_threads_set_tls_template(const void* data, uint64_t filesz,
                                       uint64_t memsz, uint64_t align);

/* A guest TLS block with the PT_TLS image; returns the thread pointer or 0. */
uint64_t wd2_host_threads_alloc_tls(void);

/* Registers the main guest thread (allocated stack/TLS) as a joinable handle. */
void wd2_host_threads_set_main(uint64_t stack_base, uint64_t stack_size,
                               uint64_t tls_base);

/* Start-up block of a program (argc, argv, no environment) below the initial
 * stack pointer. `args` are separated by spaces. Returns its address. */
uint64_t wd2_host_build_args(uint64_t stack_top, const char* program, const char* args);

/* Prints a summary of live/finished guest threads to stdout. */
void wd2_host_threads_dump(void);
/* Executable guest range, for return addresses in thread dumps. */
void wd2_host_threads_set_code_range(uint64_t lo, uint64_t hi);

/* Replaces the single-thread pthread/sem/sema/event-flag shims on dispatcher
 * with the real multi-threaded implementations. Returns bindings updated. */
unsigned wd2_host_register_thread_shims(Wd2ImportDispatcher* dispatcher);

#ifdef __cplusplus
}
#endif
