/*
 * Differential test of lifted code. The same case (function, seed) runs
 *   - natively on the PC (the original x86-64 bytes),
 *   - as lifted C on the PC,
 *   - as lifted C built for AArch64, under an emulated Cortex-A57.
 * All three must agree on every register and every byte written.
 *
 * Entries are whole game functions, or single instructions taken from the game
 * (mem_base >= -1) that run on edge-case values with a valid memory operand.
 */
#pragma once
#include "wd2_lift_rt.h"

#define ARENA      0x300000000ull
#define DATA_SIZE  0x4000u              /* random data the function works on */
#define STACK_TOP  (ARENA + 0x40000ull)
#define STACK_SIZE 0x2000u              /* the part that is checked and compared */
#define ARENA_SIZE 0x41000u
#define STUBS      0x10000000000ull     /* unresolved data imports point here */
#define STUBS_SIZE 0x4000u
#define IMAGE_RW   0x6428000ull
#define RET_MARK   0xD15EA5ED0000ull

typedef struct {
    u64 va; void (*fn)(Wd2Cpu*);
    i32 mem_base, mem_index, mem_scale, mem_disp;   /* mem_base: -2 function, -1 no memory operand */
    i32 half_floats;                                /* writes 16-bit floats: compare `half` */
} LiftEntry;
extern const LiftEntry lift_entries[];
extern const u32 lift_entry_count, lift_cov_count;

enum { CASE_OK, CASE_FAULT, CASE_LOOP, CASE_CALL, CASE_TRAP, CASE_LOG };
/* Digests of the final state: exact, with 32-bit NaNs unified, and with 16-bit NaNs unified too. */
typedef struct { u32 status, pad; u64 strict, canon, half; } CaseResult;

typedef struct { u64 addr; u32 size; u8 old[16], val[16]; } UndoRec;
#define UNDO_MAX 4096
extern UndoRec wd2_undo[UNDO_MAX];
extern u32 wd2_undo_count;

void wd2_case_init(Wd2Cpu* c, u32 entry, u32 seed);
u32 wd2_case_run(Wd2Cpu* c, u32 entry);           /* returns CASE_*; image writes are left in place */
void wd2_undo_capture(void);                      /* val = current contents */
void wd2_undo_rollback(void);
void wd2_case_window(u32 entry, u32* data, u32* stack);   /* bytes compared from ARENA / below STACK_TOP */
void wd2_case_digest(u32 entry, const Wd2Cpu* c, CaseResult* r);
void wd2_cov_commit(void);
extern u8 wd2_cov_total[];
extern u64 wd2_image_size;

/* Where guest memory really is. The PC maps it at the guest addresses because
 * it also runs the original code; elsewhere it can be anywhere. */
extern u8 *wd2_host_image, *wd2_host_arena, *wd2_host_stubs;
void* wd2_host_ptr(u64 guest);

/* The loader points __stack_chk_guard at a host variable; give it a guest address
 * instead, the same on every machine. Returns the number of pointers changed. */
u32 wd2_guest_guard(u8* image, u64 size, const void* host_guard);

int wd2_case_same(u32 entry, const CaseResult* a, const CaseResult* b);

/* Runs entries [first, first + count) with `seeds` cases each. */
void wd2_run_cases(u32 first, u32 count, u32 seeds, CaseResult* out);
