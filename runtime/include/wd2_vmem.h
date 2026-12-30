#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/*
 * Guest virtual address space for the sceKernel*Memory family.
 *
 * All guest mappings live in one reserved host arena and are tracked as sorted
 * areas with 16 KiB pages, so fixed maps, partial unmaps, splits and
 * sceKernelVirtualQuery behave as on Orbis. Functions return 0 or an
 * SCE_KERNEL_ERROR_* code.
 *
 * Not modelled: two mappings of one physical range do not share contents
 * (logged when it happens).
 */
#define WD2_VMEM_PAGE 0x4000ULL
#define WD2_VMEM_FIXED 0x10

#define WD2_VMEM_EINVAL ((int)0x80020016)
#define WD2_VMEM_ENOMEM ((int)0x8002000C)
#define WD2_VMEM_EACCES ((int)0x8002000D)
#define WD2_VMEM_EAGAIN ((int)0x80020023)

/* Layout of SceKernelVirtualQueryInfo (72 bytes). */
typedef struct Wd2VmemInfo {
    uint64_t start;
    uint64_t end;
    int64_t offset;
    int32_t prot;
    int32_t memory_type;
    uint8_t flags; /* 1 flexible, 2 direct, 4 stack, 8 pooled, 16 committed */
    char name[32];
    uint8_t pad[7];
} Wd2VmemInfo;

/* Layout of SceKernelBatchMapEntry (32 bytes). */
typedef struct Wd2VmemBatchEntry {
    uint64_t start;
    int64_t offset;
    uint64_t length;
    uint8_t prot;
    uint8_t type;
    uint16_t reserved;
    int32_t operation; /* 0 map direct, 1 unmap, 2 protect, 3 map flexible, 4 type+protect */
} Wd2VmemBatchEntry;

/* Uses [base, base + size) of the host address space as the arena instead of the
 * Orbis layout. Call before any mapping. Returns 0 if the range is not free. */
int wd2_vmem_set_arena(uint64_t base, uint64_t size);
#ifdef __SWITCH__
/* The same with an address chosen by the kernel; returns it, or 0. */
uint64_t wd2_vmem_place_arena(uint64_t size);
#endif
/* Memory in use, one line. */
void wd2_vmem_dump(FILE* out);

int wd2_vmem_alloc_phys(uint64_t len, uint64_t align, int memory_type, int64_t* phys_out);
int wd2_vmem_release_phys(int64_t phys, uint64_t len);
int wd2_vmem_reserve(uint64_t* addr, uint64_t len, int flags, uint64_t align);
int wd2_vmem_map_direct(uint64_t* addr, uint64_t len, int prot, int flags, int64_t phys, uint64_t align);
int wd2_vmem_map_flexible(uint64_t* addr, uint64_t len, int prot, int flags);
int wd2_vmem_unmap(uint64_t addr, uint64_t len);
int wd2_vmem_protect(uint64_t addr, uint64_t len, int prot);
int wd2_vmem_query(uint64_t addr, int find_next, Wd2VmemInfo* out);
int wd2_vmem_batch(const Wd2VmemBatchEntry* e, int count, int* done);
/* Ranges whose host pages were released, in order, for users that keep the
 * pages pinned. Start with *cursor = 0; returns 0 when there is nothing new.
 * A reader that falls far behind gets the whole address space once. */
int wd2_vmem_next_freed(uint64_t* cursor, uint64_t* start, uint64_t* end);
/* For a user that must let go of pages before they are unmapped. `hold` and
 * `resume` enclose every call that may unmap something; `release` comes in
 * between, right before the pages go. A thread that holds the user's own lock
 * may query the VM, so `hold` takes that lock first. */
typedef struct Wd2VmemPinHooks {
    void (*hold)(void);
    void (*release)(uint64_t start, uint64_t end);
    void (*resume)(void);
} Wd2VmemPinHooks;
void wd2_vmem_set_pin_hooks(const Wd2VmemPinHooks* hooks);
/* Nonzero if addr lies in the managed arena. */
int wd2_vmem_contains(uint64_t addr);
