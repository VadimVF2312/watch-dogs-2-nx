#include "gnm_shims.h"
#include "wd2_gpu.h"
#include "wd2_vmem.h"

#include <stdio.h>
#include <string.h>

#define GNM_ERROR_INVALID ((int64_t)(int32_t)0x8EEE00FF)
#define VIDEO_OUT_ERROR_INVALID ((int64_t)(int32_t)0x80290001)
#define VIDEO_HANDLE 1
#define ARG(i) ((i) < (int)c->argc ? c->args[i] : 0)

static int gpu_memory_check(uint64_t addr, uint64_t size) {
    uint64_t at = addr, end = addr + size;
    while (at < end) {
        Wd2VmemInfo info;
        if (!wd2_vmem_contains(at) || wd2_vmem_query(at, 0, &info) != 0 || !(info.flags & 3) || info.end <= at)
            return 0;
        at = info.end;
    }
    return 1;
}

/* Next mapped, CPU-readable area at or after `from`. */
int wd2_gnm_next_area(uint64_t from, uint64_t* start, uint64_t* end) {
    Wd2VmemInfo info;
    while (wd2_vmem_query(from, 1, &info) == 0 && info.end > from) {
        *start = info.start > from ? info.start : from;
        *end = info.end;
        if ((info.flags & 3) && (info.prot & 0x33)) return 1;
        from = info.end;
    }
    return 0;
}
void wd2_gnm_capture_frame(uint64_t flip, const char* path) { wd2_gpu_capture(flip, path, wd2_gnm_next_area); }

/* ---- packet builders: f(cmd, size_in_dwords, ...) ---------------------- */

typedef struct Builder {
    const char* name;
    uint8_t op, kind; /* Wd2GnmOp and a sub-kind stored as the first argument */
    /* Arguments after (cmd, size): u = 32-bit, p = 64-bit address,
     * s = string, digit/letter (base 36) = pointer to that many registers. */
    const char* args;
} Builder;

enum { PS, VS, GS, ES, HS, LS, CS, EMBEDDED = 0x10 };

/* Register block lengths follow the public GPU register layout; the GS and HS
 * lengths have not been checked against a running title. */
static const Builder kBuilders[] = {
    { "sceGnmSetPsShader350", WD2_GNM_SHADER, PS, "c" },
    { "sceGnmUpdatePsShader350", WD2_GNM_SHADER, PS, "c" },
    { "sceGnmSetEmbeddedPsShader", WD2_GNM_SHADER, PS | EMBEDDED, "uu" },
    { "sceGnmSetVsShader", WD2_GNM_SHADER, VS, "7u" },
    { "sceGnmUpdateVsShader", WD2_GNM_SHADER, VS, "7u" },
    { "sceGnmSetEmbeddedVsShader", WD2_GNM_SHADER, VS | EMBEDDED, "uu" },
    { "sceGnmSetGsShader", WD2_GNM_SHADER, GS, "c" },
    { "sceGnmUpdateGsShader", WD2_GNM_SHADER, GS, "c" },
    { "sceGnmSetEsShader", WD2_GNM_SHADER, ES, "4u" },
    { "sceGnmSetHsShader", WD2_GNM_SHADER, HS, "7u" },
    { "sceGnmUpdateHsShader", WD2_GNM_SHADER, HS, "7u" },
    { "sceGnmSetLsShader", WD2_GNM_SHADER, LS, "4u" },
    { "sceGnmSetCsShaderWithModifier", WD2_GNM_SHADER, CS, "7u" },
    { "sceGnmDrawIndex", WD2_GNM_DRAW, 0, "upuu" },
    { "sceGnmDrawIndexAuto", WD2_GNM_DRAW, 1, "uu" },
    { "sceGnmDrawOpaqueAuto", WD2_GNM_DRAW, 2, "uu" },
    { "sceGnmDrawIndexMultiInstanced", WD2_GNM_DRAW, 3, "uupuu" },
    { "sceGnmDrawIndexOffset", WD2_GNM_DRAW, 4, "uuuu" },
    { "sceGnmDrawIndirect", WD2_GNM_DRAW, 5, "uuuuu" },
    { "sceGnmDrawIndirectMulti", WD2_GNM_DRAW, 6, "uuuuuu" },
    { "sceGnmDrawIndexIndirect", WD2_GNM_DRAW, 7, "uuuuu" },
    { "sceGnmDrawIndexIndirectMulti", WD2_GNM_DRAW, 8, "uuuuuu" },
    { "sceGnmDispatchDirect", WD2_GNM_DISPATCH, 0, "uuuu" },
    { "sceGnmDispatchIndirect", WD2_GNM_DISPATCH, 1, "uu" },
    { "sceGnmDispatchIndirectOnMec", WD2_GNM_DISPATCH, 2, "pu" },
    { "sceGnmSetVgtControl", WD2_GNM_VGT_CONTROL, 0, "uuu" },
    { "sceGnmResetVgtControl", WD2_GNM_VGT_CONTROL, 1, "" },
    { "sceGnmInsertPushMarker", WD2_GNM_MARKER, 0, "s" },
    { "sceGnmInsertPushColorMarker", WD2_GNM_MARKER, 0, "s" },
    { "sceGnmInsertSetMarker", WD2_GNM_MARKER, 1, "s" },
    { "sceGnmInsertSetColorMarker", WD2_GNM_MARKER, 1, "s" },
    { "sceGnmInsertPopMarker", WD2_GNM_MARKER, 2, "" },
    { "sceGnmInsertThreadTraceMarker", WD2_GNM_MARKER, 3, "" },
};

static int64_t shim_build(Wd2ImportCall* c, void* user) {
    const Builder* b = (const Builder*)user;
    uint32_t* cmd = (uint32_t*)(uintptr_t)ARG(0);
    uint32_t size = (uint32_t)ARG(1), a[96], n = 0;
    if (!cmd || size < 2) return GNM_ERROR_INVALID;
    a[n++] = b->kind;
    for (int i = 0; b->args[i]; i++) {
        char t = b->args[i];
        uint64_t v = ARG(2 + i);
        if (t == 'u') {
            a[n++] = (uint32_t)v;
        } else if (t == 'p') {
            a[n++] = (uint32_t)v;
            a[n++] = (uint32_t)(v >> 32);
        } else if (t == 's') {
            uint32_t len = v ? (uint32_t)strnlen((const char*)(uintptr_t)v, 4 * 64) : 0;
            memset(&a[n], 0, 4 * 65);
            if (len) memcpy(&a[n], (const void*)(uintptr_t)v, len);
            n += len / 4 + 1;
        } else {
            uint32_t regs = t <= '9' ? (uint32_t)(t - '0') : (uint32_t)(t - 'a' + 10);
            if (v) memcpy(&a[n], (const void*)(uintptr_t)v, 4 * regs);
            else memset(&a[n], 0, 4 * regs); /* NULL disables the stage */
            n += regs;
        }
    }
    if (n > size - 2) n = size - 2;
    return wd2_gnm_emit(cmd, size, (Wd2GnmOp)b->op, a, n) ? 0 : GNM_ERROR_INVALID;
}

/* Return the number of dwords written (0 = not enough room). */
static int64_t default_state(Wd2ImportCall* c, uint32_t dwords, uint32_t kind) {
    if ((uint32_t)ARG(1) < dwords) return 0;
    return wd2_gnm_emit((uint32_t*)(uintptr_t)ARG(0), dwords, WD2_GNM_STATE, &kind, 1) ? dwords : 0;
}
static int64_t shim_draw_hw_state(Wd2ImportCall* c, void* u) { (void)u; return default_state(c, 0x100, 0); }
static int64_t shim_draw_ctx_state(Wd2ImportCall* c, void* u) { (void)u; return default_state(c, 0x20, 1); }
static int64_t shim_cs_hw_state(Wd2ImportCall* c, void* u) { (void)u; return default_state(c, 0x100, 2); }

static int64_t shim_wait_flip_done(Wd2ImportCall* c, void* u) {
    (void)u;
    uint32_t a[2] = { (uint32_t)ARG(2), (uint32_t)ARG(3) };
    return wd2_gnm_emit((uint32_t*)(uintptr_t)ARG(0), (uint32_t)ARG(1), WD2_GNM_WAIT_FLIP_DONE, a, 2)
               ? 0 : GNM_ERROR_INVALID;
}

/* ---- submission -------------------------------------------------------- */

static int64_t submit(uint64_t count, uint64_t dcb, uint64_t sizes) {
    return wd2_gpu_submit((uint32_t)count, (const uint64_t*)(uintptr_t)dcb,
                          (const uint32_t*)(uintptr_t)sizes) ? 0 : GNM_ERROR_INVALID;
}
static int64_t shim_submit(Wd2ImportCall* c, void* u) { (void)u; return submit(ARG(0), ARG(1), ARG(2)); }
static int64_t shim_submit_flip(Wd2ImportCall* c, void* u) {
    (void)u;
    int64_t r = submit(ARG(0), ARG(1), ARG(2));
    if (r == 0) wd2_gpu_submit_flip((int32_t)ARG(6), c->stack ? (int64_t)c->stack[2] : 0);
    return r;
}

static int64_t shim_map_queue(Wd2ImportCall* c, void* u) {
    (void)u;
    int id = wd2_gpu_map_compute(ARG(2), (uint32_t)ARG(3), ARG(4));
    return id ? id : GNM_ERROR_INVALID;
}
static int64_t shim_unmap_queue(Wd2ImportCall* c, void* u) {
    (void)u;
    return wd2_gpu_unmap_compute((int)ARG(0)) ? 0 : GNM_ERROR_INVALID;
}
static int64_t shim_dingdong(Wd2ImportCall* c, void* u) {
    (void)u;
    if (!wd2_gpu_dingdong((int)ARG(0), (uint32_t)ARG(1)))
        fprintf(stderr, "[gpu] bad DingDong queue=%d offset=%#x\n", (int)ARG(0), (unsigned)ARG(1));
    return 0;
}
static int64_t shim_zero(Wd2ImportCall* c, void* u) { (void)c; (void)u; return 0; }
static int64_t shim_one(Wd2ImportCall* c, void* u) { (void)c; (void)u; return 1; }
static int64_t shim_first_arg(Wd2ImportCall* c, void* u) { (void)u; return (int64_t)ARG(0); }

/* ---- libSceVideoOut ---------------------------------------------------- */

static int64_t shim_vo_open(Wd2ImportCall* c, void* u) { (void)c; (void)u; return VIDEO_HANDLE; }
static int64_t shim_vo_flip_rate(Wd2ImportCall* c, void* u) {
    (void)u;
    if ((int)ARG(0) != VIDEO_HANDLE) return VIDEO_OUT_ERROR_INVALID;
    wd2_gpu_set_flip_rate((int)ARG(1));
    return 0;
}
static int64_t shim_vo_set_attribute(Wd2ImportCall* c, void* u) {
    (void)u;
    uint32_t* a = (uint32_t*)(uintptr_t)ARG(0); /* SceVideoOutBufferAttribute, 40 bytes */
    if (!a) return VIDEO_OUT_ERROR_INVALID;
    memset(a, 0, 40);
    for (int i = 0; i < 6; i++) a[i] = (uint32_t)ARG(1 + i); /* format, tiling, aspect, w, h, pitch */
    return 0;
}
static uint64_t g_display[16];
uint64_t wd2_gnm_display_buffer(int i) { return i >= 0 && i < 16 ? __atomic_load_n(&g_display[i], __ATOMIC_ACQUIRE) : 0; }
static int64_t shim_vo_register(Wd2ImportCall* c, void* u) {
    (void)u;
    const uint64_t* addr = (const uint64_t*)(uintptr_t)ARG(2);
    const uint32_t* a = (const uint32_t*)(uintptr_t)ARG(4);
    if ((int)ARG(0) != VIDEO_HANDLE || !addr || !a) return VIDEO_OUT_ERROR_INVALID;
    for (int i = 0; i < (int)ARG(3) && i < 16; i++) {
        int k = (int)ARG(1) + i;
        if (k >= 0 && k < 16) __atomic_store_n(&g_display[k], addr[i], __ATOMIC_RELEASE);
        fprintf(stderr, "[gpu] display buffer %d at %#llx %ux%u pitch=%u format=%#x\n", (int)ARG(1) + i,
                (unsigned long long)addr[i], a[3], a[4], a[5], a[0]);
    }
    return 0;
}

static const struct { const char* name; Wd2ImportHandler fn; } kCalls[] = {
    { "sceGnmDrawInitDefaultHardwareState350", shim_draw_hw_state },
    { "sceGnmDrawInitToDefaultContextState", shim_draw_ctx_state },
    { "sceGnmDispatchInitDefaultHardwareState", shim_cs_hw_state },
    { "sceGnmInsertWaitFlipDone", shim_wait_flip_done },
    { "sceGnmSubmitCommandBuffers", shim_submit },
    { "sceGnmSubmitAndFlipCommandBuffers", shim_submit_flip },
    { "sceGnmSubmitDone", shim_zero },
    { "sceGnmAreSubmitsAllowed", shim_one },
    { "sceGnmMapComputeQueue", shim_map_queue },
    { "sceGnmMapComputeQueueWithPriority", shim_map_queue },
    { "sceGnmUnmapComputeQueue", shim_unmap_queue },
    { "sceGnmDingDong", shim_dingdong },
    { "sceGnmFlushGarlic", shim_zero },
    { "sceGnmDebugHardwareStatus", shim_zero },
    { "sceGnmIsUserPaEnabled", shim_zero },
    { "sceGnmGetNumTcaUnits", shim_zero },
    { "sceGnmLogicalCuIndexToPhysicalCuIndex", shim_first_arg },
    { "sceGnmLogicalCuMaskToPhysicalCuMask", shim_first_arg },
    { "sceVideoOutOpen", shim_vo_open },
    { "sceVideoOutSetFlipRate", shim_vo_flip_rate },
    { "sceVideoOutSetBufferAttribute", shim_vo_set_attribute },
    { "sceVideoOutRegisterBuffers", shim_vo_register },
    { "sceVideoOutSetWindowModeMargins", shim_zero },
    { "sceVideoOutAdjustColor_", shim_zero },
    { "sceVideoOutColorSettingsSetGamma_", shim_zero },
};

unsigned wd2_register_gnm_shims(Wd2ImportDispatcher* d) {
    unsigned bound = 0;
    wd2_gpu_set_memory_check(gpu_memory_check);
    for (size_t i = 0; i < sizeof kBuilders / sizeof kBuilders[0]; i++)
        bound += wd2_dispatcher_register_name(d, kBuilders[i].name, shim_build, (void*)&kBuilders[i]);
    for (size_t i = 0; i < sizeof kCalls / sizeof kCalls[0]; i++)
        bound += wd2_dispatcher_register_name(d, kCalls[i].name, kCalls[i].fn, NULL);
    return bound;
}
