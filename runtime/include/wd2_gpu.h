#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/*
 * Null GPU: consumes GNM command buffers without drawing.
 *
 * A single thread walks the PM4 of the graphics queue and of the mapped compute
 * rings and performs only what the CPU side can observe: labels, timestamps,
 * memory writes and copies, waits, semaphores and flips. Draws, dispatches and
 * register state are counted and skipped, so memory a shader would have written
 * keeps its old contents.
 *
 * GPU addresses equal guest CPU addresses. Accesses go through the checker
 * installed with wd2_gpu_set_memory_check(); refused ones are logged, not made.
 */
#ifdef __cplusplus
extern "C" {
#endif

/* sceGnm* calls that emit packets store themselves as a type-3 NOP:
 * header, WD2_GNM_MAGIC | id, arguments. A renderer can read calls back. */
#define WD2_GNM_MAGIC 0x57440000u
#define WD2_GNM_MAGIC_MASK 0xFFFF0000u
typedef enum Wd2GnmOp {
    WD2_GNM_STATE = 1,      /* default hardware/context state */
    WD2_GNM_SHADER,         /* set/update shader; first argument is the stage */
    WD2_GNM_DRAW,           /* first argument is the draw kind */
    WD2_GNM_DISPATCH,
    WD2_GNM_MARKER,
    WD2_GNM_VGT_CONTROL,
    WD2_GNM_WAIT_FLIP_DONE, /* video handle, buffer index */
    WD2_GNM_OP_COUNT
} Wd2GnmOp;

/* Writes one NOP packet covering exactly `size` dwords (size >= 2 + n). */
bool wd2_gnm_emit(uint32_t* cmd, uint32_t size, Wd2GnmOp op, const uint32_t* args, uint32_t n);

/* Returns nonzero if [addr, addr + size) may be accessed. */
typedef int (*Wd2GpuMemoryCheck)(uint64_t addr, uint64_t size);
void wd2_gpu_set_memory_check(Wd2GpuMemoryCheck check);

/* Graphics queue. Sizes are in bytes. Returns false on bad arguments. */
bool wd2_gpu_submit(uint32_t count, const uint64_t* dcb, const uint32_t* dcb_bytes);
/* Queued behind everything submitted so far. */
void wd2_gpu_submit_flip(int32_t buffer_index, int64_t flip_arg);

/* Compute rings. map returns a queue id > 0, or 0 on failure. */
int wd2_gpu_map_compute(uint64_t ring, uint32_t ring_dwords, uint64_t read_ptr);
bool wd2_gpu_unmap_compute(int id);
bool wd2_gpu_dingdong(int id, uint32_t next_offset_dwords);

/* 0 = every vblank, 1 = every second one, 2 = every third one. */
void wd2_gpu_set_flip_rate(int rate);
/* User's choice instead of the game's rate: 30, 60, or 0 for no limit. */
void wd2_gpu_limit_fps(int fps);

/*
 * Frame capture: records the command ranges run between flip `flip` and the
 * next one, then writes them with a snapshot of guest memory to `path`.
 *
 * File: "WD2CAP1\0", u32 range count, u32 flip buffer index, then per range
 * { u64 address, u32 dwords, u32 queue }, then blocks { u64 address, u64 size,
 * bytes } of non-zero memory, ended by a block with address and size 0.
 */
typedef int (*Wd2GpuNextArea)(uint64_t from, uint64_t* start, uint64_t* end);
void wd2_gpu_capture(uint64_t flip, const char* path, Wd2GpuNextArea next_area);

/*
 * Renderer attached to the null GPU. Both calls come from the GPU thread, in
 * queue order. `packet` gets every executed PM4 type-3 packet without its
 * header (queue 0 = graphics); `flip` ends a frame. `sync`, which may be NULL,
 * comes before anything that lets the CPU see results or moves memory: pending
 * work must be complete when it returns. With it, labels are written a little
 * later than their packets, still in order. Set it before the first submission.
 */
typedef struct Wd2GpuBackend {
    void (*packet)(int queue, uint32_t op, const uint32_t* body, uint32_t n);
    void (*flip)(int32_t buffer);
    void (*sync)(void);
} Wd2GpuBackend;
void wd2_gpu_set_backend(const Wd2GpuBackend* backend);

typedef struct Wd2GpuStats {
    uint64_t submits, flips, packets, draws, dispatches, labels, unknown, bad;
} Wd2GpuStats;
void wd2_gpu_get_stats(Wd2GpuStats* out);
/* Totals plus the state of every queue, including what it waits for. */
void wd2_gpu_dump(FILE* out);

#ifdef __cplusplus
}
#endif
