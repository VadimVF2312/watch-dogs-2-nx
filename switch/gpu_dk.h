#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "wd2_settings.h"
/*
 * Switch renderer: runs captured GNM draws and dispatches through deko3d.
 *
 * The counterpart of loader/gpu_vk.c. Guest memory is given to the GPU without
 * copying; images are separate deko3d objects. Work is collected and submitted
 * when the CPU could see its results: at labels, flips, and before the renderer
 * itself reads memory that pending shaders write.
 *
 * Shaders cannot be compiled on the console. <shader_dir>/<hash>.dksh is used;
 * when it is missing, the operation is skipped and the text is written to
 * <shader_dir>/missing for tools/build_shaders.py.
 *
 * Calls come from one thread, except hold, release and resume.
 */
typedef struct Wd2DkConfig {
    /* Next readable guest area at or after `from`; false when there is none. */
    int (*next_area)(uint64_t from, uint64_t* start, uint64_t* end);
    /* Host pointer to a guest address; NULL if they are equal. Continuous inside an area. */
    void* (*host)(uint64_t address);
    const char* shader_dir;
    const char* dump_dir; /* save target 0 after every draw, see wd2_dk_save() */
    Wd2Settings settings;
    void (*before_screen)(void); /* optional: the first picture is ready, give up the window */
} Wd2DkConfig;

bool wd2_dk_init(const Wd2DkConfig* config);
/* One PM4 type-3 packet of a queue (0 = graphics), body without the header. */
void wd2_dk_packet(int queue, uint32_t op, const uint32_t* body, uint32_t n);
/* Shows the newest image at a guest address and ends the frame. */
void wd2_dk_flip(uint64_t address);
/* Guest memory [start, end) is about to be unmapped: stop using it. */
void wd2_dk_release(uint64_t start, uint64_t end);
/* Enclose wd2_dk_release() and the unmapping. */
void wd2_dk_hold(void);
void wd2_dk_resume(void);
/* Completes everything submitted so far. */
void wd2_dk_sync(void);
/* Raw picture: "WD2RAW1\0", u32 width, height, bytes per pixel, DkImageFormat,
 * then rows (tools/raw_to_png.py). */
bool wd2_dk_save(uint64_t address, const char* path);
/* The same for what was last sent to the screen. */
bool wd2_dk_save_screen(const char* path);
/* Colour target 0 of the last draw. */
uint64_t wd2_dk_last_target(void);
void wd2_dk_dump(FILE* out);
