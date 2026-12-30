#pragma once
#include <stdbool.h>
#include <stdint.h>

/* One controller for the game's libScePad calls. The platform supplies its state. */

enum {
    WD2_PAD_L3 = 0x2, WD2_PAD_R3 = 0x4, WD2_PAD_OPTIONS = 0x8,
    WD2_PAD_UP = 0x10, WD2_PAD_RIGHT = 0x20, WD2_PAD_DOWN = 0x40, WD2_PAD_LEFT = 0x80,
    WD2_PAD_L2 = 0x100, WD2_PAD_R2 = 0x200, WD2_PAD_L1 = 0x400, WD2_PAD_R1 = 0x800,
    WD2_PAD_TRIANGLE = 0x1000, WD2_PAD_CIRCLE = 0x2000, WD2_PAD_CROSS = 0x4000, WD2_PAD_SQUARE = 0x8000,
    WD2_PAD_TOUCHPAD = 0x100000,
    /* Only in scripts: a stick pushed all the way. */
    WD2_PAD_SCRIPT_LUP = 0x1000000, WD2_PAD_SCRIPT_LDOWN = 0x2000000,
    WD2_PAD_SCRIPT_LLEFT = 0x4000000, WD2_PAD_SCRIPT_LRIGHT = 0x8000000,
    WD2_PAD_SCRIPT_RLEFT = 0x10000000, WD2_PAD_SCRIPT_RRIGHT = 0x20000000,
};

typedef struct Wd2PadInput {
    bool connected;
    uint32_t buttons;   /* WD2_PAD_*; L2 and R2 also set the analog triggers */
    int16_t lx, ly, rx, ry; /* -32767..32767, up and right are positive */
} Wd2PadInput;

typedef struct Wd2PadBackend {
    void (*read)(Wd2PadInput* out);            /* called on any guest thread */
    void (*vibrate)(uint8_t large, uint8_t small); /* optional */
} Wd2PadBackend;

/* Without a backend the game sees no controller. Set it before the game starts. */
void wd2_pad_set_backend(const Wd2PadBackend* backend);

/* Scripted input for tests: "MS:BUTTONS[:HOLD_MS],..." with times since this call,
 * BUTTONS in hexadecimal and 200 ms as the default hold. Replaces the backend. */
bool wd2_pad_set_script(const char* script);

#define WD2_PAD_DATA_SIZE 0x78
#define WD2_PAD_INFO_SIZE 0x1C
int32_t wd2_pad_open(int32_t user, int32_t type, int32_t index);
int32_t wd2_pad_close(int32_t handle);
int32_t wd2_pad_info(int32_t handle, void* info);
int32_t wd2_pad_read_state(int32_t handle, void* data);
int32_t wd2_pad_vibrate(int32_t handle, const uint8_t* param);
int32_t wd2_pad_motion(int32_t handle, bool enable);
