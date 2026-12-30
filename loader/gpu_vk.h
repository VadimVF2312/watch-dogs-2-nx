#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/*
 * Host renderer: runs captured GNM draws and dispatches through Vulkan.
 *
 * Guest memory is imported into Vulkan, so shaders read and write the same
 * bytes as the CPU. Images are separate Vulkan objects, loaded from guest
 * memory when it changes; what the GPU draws is not written back to it.
 *
 * Every operation is submitted and waited for. All calls must come from one
 * thread.
 */
typedef struct Wd2VkConfig {
    /* Next readable guest area at or after `from`; false when there is none. */
    int (*next_area)(uint64_t from, uint64_t* start, uint64_t* end);
    /* Optional: guest ranges that were unmapped (wd2_vmem_next_freed). */
    int (*next_freed)(uint64_t* cursor, uint64_t* start, uint64_t* end);
    const char* dump_dir;   /* write a PNG of target 0 after every draw */
    bool validate;          /* enable the Khronos validation layer */
} Wd2VkConfig;

bool wd2_vk_init(const Wd2VkConfig* config);
/* One PM4 type-3 packet of a queue (0 = graphics), body without the header. */
void wd2_vk_packet(int queue, uint32_t op, const uint32_t* body, uint32_t n);
/* Called between frames: guest memory may have changed. */
/* Off: draws are ignored, compute shaders still run. */
void wd2_vk_draws(bool on);
void wd2_vk_next_frame(void);
/* Writes the newest image at a guest address as PNG. */
bool wd2_vk_save(uint64_t address, const char* path);
void wd2_vk_dump(FILE* out);
