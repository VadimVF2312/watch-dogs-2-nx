#pragma once
#include <stdbool.h>
#include <stdint.h>

/* GPU register state of every queue, rebuilt from PM4 packets; shared by the
 * renderers. */
typedef struct Wd2DrawCall {
    uint32_t count, instances, first, first_instance;
    int32_t base;
    bool indexed;
    uint64_t index_addr;
} Wd2DrawCall;

/* Entries of the register array above the hardware's address range. */
enum {
    WD2_REG_TARGET_SIZE = 0x10000, /* + i: height << 16 | width of colour target i, 0 = unknown */
    WD2_REG_INDEX_TYPE = 0x10010,  /* bit 0: 32-bit indices */
    WD2_REG_COUNT = 0x10020
};

typedef struct Wd2GnmSink {
    void (*draw)(const uint32_t* regs, const Wd2DrawCall* call);
    void (*dispatch)(const uint32_t* regs, uint32_t x, uint32_t y, uint32_t z);
    bool (*read)(uint64_t address, void* dst, uint32_t size);
    void (*skipped)(const char* what, const char* detail);
} Wd2GnmSink;

/* One PM4 type-3 packet of a queue (0 = graphics), body without the header. */
void wd2_gnm_state_packet(const Wd2GnmSink* sink, int queue, uint32_t op, const uint32_t* body, uint32_t n);
