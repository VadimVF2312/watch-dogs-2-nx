#include "wd2_pad.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PAD_HANDLE 1
#define ERROR_INVALID_ARG ((int32_t)0x80920001)
#define ERROR_INVALID_HANDLE ((int32_t)0x80920003)

static const Wd2PadBackend* g_backend;

typedef struct { uint64_t from, to; uint32_t buttons; } Press;
static Press g_press[128];
static unsigned g_presses;
static uint64_t g_script_start;

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

void wd2_pad_set_backend(const Wd2PadBackend* backend) { g_backend = backend; }

static void script_read(Wd2PadInput* out) {
    const uint64_t ms = (now_us() - g_script_start) / 1000u;
    out->connected = true;
    for (unsigned i = 0; i < g_presses; i++)
        if (ms >= g_press[i].from && ms < g_press[i].to) out->buttons |= g_press[i].buttons;
    /* The game never sees these bits. */
    const uint32_t b = out->buttons;
    out->ly = b & WD2_PAD_SCRIPT_LUP ? 32767 : b & WD2_PAD_SCRIPT_LDOWN ? -32767 : 0;
    out->lx = b & WD2_PAD_SCRIPT_LRIGHT ? 32767 : b & WD2_PAD_SCRIPT_LLEFT ? -32767 : 0;
    out->rx = b & WD2_PAD_SCRIPT_RRIGHT ? 32767 : b & WD2_PAD_SCRIPT_RLEFT ? -32767 : 0;
    out->buttons = b & 0xFFFFFF;
}

bool wd2_pad_set_script(const char* s) {
    static const Wd2PadBackend backend = { script_read, NULL };
    unsigned n = 0;
    while (*s) {
        char* end;
        if (n == sizeof g_press / sizeof *g_press) return false;
        const uint64_t from = strtoull(s, &end, 10);
        if (end == s || *end != ':') return false;
        s = end + 1;
        const uint32_t buttons = (uint32_t)strtoul(s, &end, 16);
        if (end == s) return false;
        uint64_t hold = 200;
        if (*end == ':') {
            s = end + 1;
            hold = strtoull(s, &end, 10);
            if (end == s) return false;
        }
        if (*end && *end != ',') return false;
        g_press[n++] = (Press){ from, from + hold, buttons };
        s = *end ? end + 1 : end;
    }
    g_presses = n;
    g_script_start = now_us();
    g_backend = &backend;
    return true;
}

static Wd2PadInput input(void) {
    Wd2PadInput in = { 0 };
    if (g_backend) g_backend->read(&in);
    return in;
}

int32_t wd2_pad_open(int32_t user, int32_t type, int32_t index) {
    (void)user;
    return type == 0 && index == 0 ? PAD_HANDLE : ERROR_INVALID_ARG;
}

int32_t wd2_pad_close(int32_t handle) { return handle == PAD_HANDLE ? 0 : ERROR_INVALID_HANDLE; }

/* 0..255 with 128 in the middle; down is positive on the PS4. */
static uint8_t axis(int value) {
    const int v = 128 + value * 127 / 32767;
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

int32_t wd2_pad_info(int32_t handle, void* info) {
    uint8_t* p = info;
    if (handle != PAD_HANDLE) return ERROR_INVALID_HANDLE;
    if (!p) return ERROR_INVALID_ARG;
    const float density = 44.86f;
    const uint16_t touch[2] = { 1920, 942 };
    memset(p, 0, WD2_PAD_INFO_SIZE);
    memcpy(p, &density, 4);
    memcpy(p + 4, touch, 4);
    p[8] = p[9] = 13;           /* stick dead zones */
    p[10] = 0;                  /* local connection */
    p[11] = 1;                  /* times connected */
    p[12] = input().connected;  /* class at +0x10: 0 = standard controller */
    return 0;
}

int32_t wd2_pad_read_state(int32_t handle, void* data) {
    uint8_t* p = data;
    if (handle != PAD_HANDLE) return ERROR_INVALID_HANDLE;
    if (!p) return ERROR_INVALID_ARG;
    const Wd2PadInput in = input();
    const float one = 1.0f;
    const uint64_t time = now_us();
    memset(p, 0, WD2_PAD_DATA_SIZE);
    p[4] = p[5] = p[6] = p[7] = 128;
    memcpy(p + 0x18, &one, 4); /* orientation: identity quaternion */
    memcpy(p + 0x20, &one, 4); /* acceleration: 1 g, lying flat */
    if (in.connected) {
        memcpy(p, &in.buttons, 4);
        p[4] = axis(in.lx);
        p[5] = axis(-in.ly);
        p[6] = axis(in.rx);
        p[7] = axis(-in.ry);
        p[8] = in.buttons & WD2_PAD_L2 ? 255 : 0;
        p[9] = in.buttons & WD2_PAD_R2 ? 255 : 0;
    }
    p[0x4C] = in.connected;
    memcpy(p + 0x50, &time, 8);
    p[0x68] = 1; /* times connected */
    return 0;
}

int32_t wd2_pad_vibrate(int32_t handle, const uint8_t* param) {
    if (handle != PAD_HANDLE) return ERROR_INVALID_HANDLE;
    if (!param) return ERROR_INVALID_ARG;
    if (g_backend && g_backend->vibrate) g_backend->vibrate(param[0], param[1]);
    return 0;
}

int32_t wd2_pad_motion(int32_t handle, bool enable) {
    (void)enable;
    return handle == PAD_HANDLE ? 0 : ERROR_INVALID_HANDLE;
}
