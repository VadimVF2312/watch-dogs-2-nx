/**
 * wd2_switch_nvn.c — Switch/NVN backend for Watch Dogs 2 recompiler.
 *
 * Translates libSceGnmDriver/libSceVideoOut calls to NVN/Horizon equivalents
 * and provides the GPU-side shim layer for the Switch target.
 *
 * Architecture:
 *   PS4 eboot (x86-64)  ──►  recompiled x86-64 → AArch64  ──►  NVN backend
 *        GNM/GNMX calls          (in-memory)              (Horizon OS / Tegra)
 *
 * Priority order for GNM calls to implement (from boot trace):
 *   1. Driver init / present / flush / swap
 *   2. Command buffer / draw / dispatch
 *   3. Shader resource binding
 *   4. Render-target / depth-target setup
 */

#include "../../runtime/include/orbis_gnm.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static FILE* g_nvn_log;
static bool  g_nvn_inited;

/* ─── Logging ─────────────────────────────────────────────────────────── */

static void nvn_log(const char* fmt, ...) {
    if (!g_nvn_log) return;
    char buf[512];
    va_list va;
    va_start(va, fmt);
    vsnprintf(buf, sizeof(buf), fmt, va);
    va_end(va);
    fputs("[nvn] ", g_nvn_log);
    fputs(buf, g_nvn_log);
    fputc('\n', g_nvn_log);
    fflush(g_nvn_log);
}

/* ─── Driver init ─────────────────────────────────────────────────────── */

/* sceGnmDriverInit — called once at startup. */
int32_t stub_sceGnmDriverInit(void* deviceConfig, void* schedulerConfig) {
    nvn_log("sceGnmDriverInit(config=%p, sched=%p)", deviceConfig, schedulerConfig);
    /* On Switch/NVN: nn::hid::Initialize() + initialize device heap */
    return 0;  /* SCE_OK */
}

/* sceGnmDriverPostInit — post-init, create default command queue. */
int32_t stub_sceGnmDriverPostInit(void) {
    nvn_log("sceGnmDriverPostInit");
    return 0;
}

/* ─── Present / swap ───────────────────────────────────────────────────── */

/* sceGnmSubmitPresent — flip rendered frame to display. */
int32_t stub_sceGnmSubmitPresent(void* swapChain, uint32_t index, uint64_t fence) {
    nvn_log("sceGnmSubmitPresent(swap=%p, idx=%u, fence=0x%llx)",
            swapChain, index, (unsigned long long)fence);
    /* NVN: nvndiSubmitPresent / nn::vi::Display::WaitForVsync */
    return 0;
}

/* sceGnmFlush一门 ──────────────────────────────────────────────────── */

/* sceGnmFlush一门 — drain command pipeline before present. */
int32_t stub_sceGnmFlush一门(void* a0, void* a1) {
    nvn_log("sceGnmFlush一门(%p, %p)", a0, a1);
    return 0;
}

/* sceGnmFlushAndInvTitleCache — cache clean + invalidate. */
int32_t stub_sceGnmFlushAndInvTitleCache(void) {
    nvn_log("sceGnmFlushAndInvTitleCache");
    return 0;
}

/* ─── Draw / Dispatch ─────────────────────────────────────────────────── */

/* sceGnmSetRenderTarget — bind a render target. */
int32_t stub_sceGnmSetRenderTarget(const void* rt) {
    nvn_log("sceGnmSetRenderTarget(rt=%p)", rt);
    return 0;
}

/* sceGnmSetDepthStencilTarget — bind depth/stencil. */
int32_t stub_sceGnmSetDepthStencilTarget(const void* ds) {
    nvn_log("sceGnmSetDepthStencilTarget(ds=%p)", ds);
    return 0;
}

/* sceGnmDrawIndexAuto — basic indexed draw call. */
int32_t stub_sceGnmDrawIndexAuto(uint32_t maxIndexCount, uint64_t indexAddr) {
    nvn_log("sceGnmDrawIndexAuto(count=%u, addr=0x%llx)", maxIndexCount,
            (unsigned long long)indexAddr);
    return 0;
}

/* sceGnmDrawIndexImmediate — indexed draw with explicit indices. */
int32_t stub_sceGnmDrawIndexImmediate(uint32_t indexCount, const void* indices) {
    nvn_log("sceGnmDrawIndexImmediate(count=%u, indices=%p)", indexCount, indices);
    return 0;
}

/* sceGnmDrawIndexOffset0 — indexed draw (base vertex = 0). */
int32_t stub_sceGnmDrawIndexOffset0(uint32_t indexCount, uint64_t indexAddr) {
    nvn_log("sceGnmDrawIndexOffset0(count=%u, addr=0x%llx)", indexCount,
            (unsigned long long)indexAddr);
    return 0;
}

/* sceGnmDrawInDirect — GPU-driven draw (multi-draw indirect). */
int32_t stub_sceGnmDrawInDirect(uint64_t argsAddr, uint32_t maxArgs, uint32_t flag) {
    nvn_log("sceGnmDrawInDirect(args=0x%llx, max=%u, flag=%u)",
            (unsigned long long)argsAddr, maxArgs, flag);
    return 0;
}

/* sceGnmDispatchCompute — compute shader dispatch. */
int32_t stub_sceGnmDispatchCompute(uint32_t gridX, uint32_t gridY, uint32_t gridZ) {
    nvn_log("sceGnmDispatchCompute(%u, %u, %u)", gridX, gridY, gridZ);
    return 0;
}

/* sceGnmDispatchComputeWithArgs — dispatch with embedded args. */
int32_t stub_sceGnmDispatchComputeWithArgs(uint64_t argsAddr, uint32_t argsSize,
                                            uint32_t gridX, uint32_t gridY, uint32_t gridZ) {
    nvn_log("sceGnmDispatchComputeWithArgs(args=0x%llx sz=%u, grid=%u,%u,%u)",
            (unsigned long long)argsAddr, argsSize, gridX, gridY, gridZ);
    return 0;
}

/* ─── Shader resources ─────────────────────────────────────────────────── */

/* sceGnmSetBuffers — bind vertex/index buffers. */
int32_t stub_sceGnmSetBuffers(uint8_t slot, const void* buffers, uint32_t count) {
    nvn_log("sceGnmSetBuffers(slot=%u, buffers=%p, count=%u)", slot, buffers, count);
    return 0;
}

/* sceGnmSetVertexBuffers — bind vertex buffers explicitly. */
int32_t stub_sceGnmSetVertexBuffers(uint8_t startSlot, uint8_t count,
                                    const void* buffers) {
    nvn_log("sceGnmSetVertexBuffers(start=%u, count=%u, buffers=%p)",
            startSlot, count, buffers);
    return 0;
}

/* sceGnmSetIndexBuffer — bind index buffer. */
int32_t stub_sceGnmSetIndexBuffer(const void* ib, uint32_t stride, uint64_t addr) {
    nvn_log("sceGnmSetIndexBuffer(ib=%p, stride=%u, addr=0x%llx)",
            ib, stride, (unsigned long long)addr);
    return 0;
}

/* sceGnmSetTextures — bind texture samplers to a stage. */
int32_t stub_sceGnmSetTextures(uint32_t shaderStage, uint8_t startSlot,
                               const void* textures, uint8_t count) {
    nvn_log("sceGnmSetTextures(stage=%u, slot=%u, textures=%p, count=%u)",
            shaderStage, startSlot, textures, count);
    return 0;
}

/* sceGnmSetSamplers — bind samplers to a shader stage. */
int32_t stub_sceGnmSetSamplers(uint32_t shaderStage, uint8_t startSlot,
                                const void* samplers, uint8_t count) {
    nvn_log("sceGnmSetSamplers(stage=%u, slot=%u, samplers=%p, count=%u)",
            shaderStage, startSlot, samplers, count);
    return 0;
}

/* sceGnmSetCsSamplers — compute shader samplers. */
int32_t stub_sceGnmSetCsSamplers(const void* samplers, uint8_t count) {
    nvn_log("sceGnmSetCsSamplers(samplers=%p, count=%u)", samplers, count);
    return 0;
}

/* sceGnmSetRwBuffers — bind UAV / append/consume buffers. */
int32_t stub_sceGnmSetRwBuffers(uint8_t startSlot, const void* rwb, uint8_t count) {
    nvn_log("sceGnmSetRwBuffers(slot=%u, rwb=%p, count=%u)", startSlot, rwb, count);
    return 0;
}

/* ─── Shader state ─────────────────────────────────────────────────────── */

/* sceGnmSetPsShader — set pixel shader. */
int32_t stub_sceGnmSetPsShader(const void* shader) {
    nvn_log("sceGnmSetPsShader(shader=%p)", shader);
    return 0;
}

/* sceGnmSetVsShader — set vertex shader. */
int32_t stub_sceGnmSetVsShader(const void* shader, uint32_t swizzle,
                                uint64_t dbBaseAddress) {
    nvn_log("sceGnmSetVsShader(shader=%p, swizzle=0x%x, db=%llx)",
            shader, swizzle, (unsigned long long)dbBaseAddress);
    return 0;
}

/* sceGnmSetEsShader — set external shader. */
int32_t stub_sceGnmSetEsShader(const void* shader) {
    nvn_log("sceGnmSetEsShader(shader=%p)", shader);
    return 0;
}

/* sceGnmSetGsShader — set geometry shader. */
int32_t stub_sceGnmSetGsShader(const void* shader, uint32_t maxWaveId,
                                uint64_t gsAddr) {
    nvn_log("sceGnmSetGsShader(shader=%p, maxWave=%u, gsAddr=0x%llx)",
            shader, maxWaveId, (unsigned long long)gsAddr);
    return 0;
}

/* sceGnmSetHsShader — set hull/tes control shader. */
int32_t stub_sceGnmSetHsShader(const void* shader, uint32_t swizzle,
                                uint32_t lsRsrcCount, const void* lsRsrcs,
                                uint32_t hsRsrcCount, const void* hsRsrcs) {
    nvn_log("sceGnmSetHsShader(shader=%p)", shader);
    return 0;
}

/* sceGnmSetLsShader — set local shader. */
int32_t stub_sceGnmSetLsShader(const void* shader, uint32_t swizzle,
                                const void* rsrcs, uint32_t rsrcCount) {
    nvn_log("sceGnmSetLsShader(shader=%p)", shader);
    return 0;
}

/* sceGnmSetCsShader — set compute shader. */
int32_t stub_sceGnmSetCsShader(const void* shader, uint32_t swizzle,
                               const void* rsrcs, uint32_t rsrcCount) {
    nvn_log("sceGnmSetCsShader(shader=%p)", shader);
    return 0;
}

/* ─── Primitive / raster state ────────────────────────────────────────── */

/* sceGnmSetPrimitiveType — set GL-style primitive mode. */
int32_t stub_sceGnmSetPrimitiveType(uint32_t primType) {
    /* 0=point, 1=line, 2=tri, 3=rect, 4=quad, etc. */
    nvn_log("sceGnmSetPrimitiveType(%u)", primType);
    return 0;
}

/* sceGnmSetStencilMask — set front/back stencil masks. */
int32_t stub_sceGnmSetStencilMask(uint32_t frontMask, uint32_t backMask) {
    nvn_log("sceGnmSetStencilMask(front=0x%x, back=0x%x)", frontMask, backMask);
    return 0;
}

/* sceGnmSetBlendControl — set per-render-target blend state. */
int32_t stub_sceGnmSetBlendControl(uint8_t rtSlot, uint64_t blend) {
    nvn_log("sceGnmSetBlendControl(rt=%u, blend=0x%llx)", rtSlot,
            (unsigned long long)blend);
    return 0;
}

/* sceGnmSetDbRenderOverride — override depth buffer rendering. */
int32_t stub_sceGnmSetDbRenderOverride(uint64_t override) {
    nvn_log("sceGnmSetDbRenderOverride(0x%llx)", (unsigned long long)override);
    return 0;
}

/* ─── VideoOut ─────────────────────────────────────────────────────────── */

int32_t stub_sceVideoOutOpen(int32_t userId, int32_t channel, uint64_t resolution) {
    nvn_log("sceVideoOutOpen(userId=%d, channel=%d, res=0x%llx)",
            userId, channel, resolution);
    /* Switch: create a nn::vi::Display + nn::vi::Layer */
    return 0;
}

int32_t stub_sceVideoOutClose(int32_t handle) {
    nvn_log("sceVideoOutClose(handle=%d)", handle);
    return 0;
}

int32_t stub_sceVideoOutOutputSettingsMode(int32_t handle, uint64_t mode) {
    nvn_log("sceVideoOutOutputSettingsMode(handle=%d, mode=0x%llx)",
            handle, mode);
    return 0;
}

int32_t stub_sceVideoOutResolutionMode(int32_t handle, int32_t mode) {
    nvn_log("sceVideoOutResolutionMode(handle=%d, mode=%d)", handle, mode);
    return 0;
}

int32_t stub_sceVideoOutGetResolutionStatus(int32_t handle) {
    nvn_log("sceVideoOutGetResolutionStatus(handle=%d)", handle);
    return 0;
}

int32_t stub_sceVideoOutAddFrameBuffer(int32_t handle, uint32_t index,
                                       const void* fbconf, uint64_t fbAddr,
                                       uint64_t fbSize) {
    nvn_log("sceVideoOutAddFrameBuffer(handle=%d, idx=%u, conf=%p, addr=0x%llx, sz=%llu)",
            handle, index, fbconf, (unsigned long long)fbAddr, fbSize);
    return 0;
}

int32_t stub_sceVideoOutRemoveFrameBuffer(int32_t handle, uint32_t index) {
    nvn_log("sceVideoOutRemoveFrameBuffer(handle=%d, idx=%u)", handle, index);
    return 0;
}

int32_t stub_sceVideoOutWaitVblank(int32_t handle) {
    nvn_log("sceVideoOutWaitVblank(handle=%d)", handle);
    return 0;
}

/* ─── Shader blob decode (shadersobj.dat) ─────────────────────────────── */
/* shadersobj.dat on PS4 stores GCN shader blobs (AMD GCN ISA).
 * On Switch we need to translate to NVN/SPIR-V (Maxwell).
 *
 * Pipeline (deferred to P2):
 *   1. Parse GCN shader header (magic, registers, disasm size)
 *   2. Disassemble to LLVM MC (AMDGPU backend)
 *   3. Retarget to NVN SPIR-V or NVN program binary
 *   4. Cache translated shader in NXO or host-side .nvncache
 */

typedef struct {
    uint32_t magic;        /* PS4 shader blob magic */
    uint32_t type;         /* VS/PS/CS/GS/DS/HS */
    uint32_t codeSize;     /* instruction bytes */
    uint32_t regCount;     /* SGPR/VGPR count */
    uint64_t codeAddr;     /* guest VA of code */
    uint64_t dbgSize;      /* debug info size */
} GcnShaderHeader;

static int nvn_decode_shader_blob(const void* blob, size_t blobSize) {
    if (!blob || blobSize < 16) return -1;
    const uint32_t* p = (const uint32_t*)blob;
    nvn_log("shader blob: magic=0x%08x type=%u codeSize=%u",
            p[0], p[1], p[2]);
    (void)blobSize;
    /* TODO: GCN -> NVN translation */
    return 0;
}

/* sceGnmInsertDagShaders — patch DAG0/DAG1 registers in GCN shader. */
int32_t stub_sceGnmInsertDagShaders(void* shader, uint32_t dagMask,
                                    uint32_t dagSlot) {
    nvn_log("sceGnmInsertDagShaders(sh=%p, mask=0x%x, slot=%u)",
            shader, dagMask, dagSlot);
    return 0;
}

/* ─── Sync / fence ─────────────────────────────────────────────────────── */

int32_t stub_sceGnmSyncDatabase(void* db) {
    nvn_log("sceGnmSyncDatabase(db=%p)", db);
    return 0;
}

int32_t stub_sceGnmSyncLoadable(void) {
    nvn_log("sceGnmSyncLoadable");
    return 0;
}

int32_t stub_sceGnmSyncTimestampConfident(uint64_t* out) {
    nvn_log("sceGnmSyncTimestampConfident(out=%p)", out);
    if (out) *out = 0;
    return 0;
}

/* ─── Memory / resource allocation ─────────────────────────────────────── */

/* sceGnmAllocateLocalDataBuffer — allocate GPU-local (GDDR on PS4, NMEM on Switch). */
void* stub_sceGnmAllocateLocalDataBuffer(void* gpuMem, size_t size, uint32_t flags) {
    nvn_log("sceGnmAllocateLocalDataBuffer(gpuMem=%p, size=%zu, flags=0x%x)",
            gpuMem, size, flags);
    /* Switch: allocate from NMEM (Tegra unified memory region) via nv::memAlloc */
    return NULL;  /* caller expects NULL on failure — must be patched */
}

/* sceGnmAllocatePriorityDirectDataBuffer — high-priority GPU memory. */
void* stub_sceGnmAllocatePriorityDirectDataBuffer(void* gpuMem, size_t size,
                                                   uint32_t priority, uint32_t flags) {
    nvn_log("sceGnmAllocatePriorityDirectDataBuffer(size=%zu, pri=%u, flags=0x%x)",
            size, priority, flags);
    return NULL;
}

/* sceGnmFreeLocalDataBuffer — free GPU memory. */
int32_t stub_sceGnmFreeLocalDataBuffer(void* addr) {
    nvn_log("sceGnmFreeLocalDataBuffer(addr=%p)", addr);
    return 0;
}

/* sceGnmRegisterResource — make a CPU pointer available to GPU. */
int32_t stub_sceGnmRegisterResource(void* hostPtr, size_t size, uint32_t flags,
                                    void* gpuAddr_out) {
    nvn_log("sceGnmRegisterResource(host=%p, size=%zu, flags=0x%x, gpu_out=%p)",
            hostPtr, size, flags, gpuAddr_out);
    if (gpuAddr_out) *(uint64_t*)gpuAddr_out = 0;
    return 0;
}

/* sceGnmUnregisterResource — unregister a resource. */
int32_t stub_sceGnmUnregisterResource(void* gpuAddr) {
    nvn_log("sceGnmUnregisterResource(gpuAddr=%p)", gpuAddr);
    return 0;
}

/* ─── Command buffer management ────────────────────────────────────────── */

/* sceGnmCommandBufferSizes — query required CB sizes. */
int32_t stub_sceGnmCommandBufferSizes(uint32_t* submit, uint32_t* total) {
    nvn_log("sceGnmCommandBufferSizes(submit=%p, total=%p)", submit, total);
    if (submit) *submit = 0x4000;  /* 16 KB submit */
    if (total)  *total  = 0x8000; /* 32 KB total */
    return 0;
}

/* sceGnmCreateCommandBuffer — allocate a command buffer. */
void* stub_sceGnmCreateCommandBuffer(void* cmdbuf, size_t size) {
    nvn_log("sceGnmCreateCommandBuffer(buf=%p, size=%zu)", cmdbuf, size);
    return cmdbuf;
}

/* sceGnmDestroyCommandBuffer — free command buffer. */
int32_t stub_sceGnmDestroyCommandBuffer(void* cmdbuf) {
    nvn_log("sceGnmDestroyCommandBuffer(buf=%p)", cmdbuf);
    return 0;
}

/* sceGnmBeginCommandBuffer — start recording commands. */
int32_t stub_sceGnmBeginCommandBuffer(void* cmdbuf, uint64_t flags) {
    nvn_log("sceGnmBeginCommandBuffer(buf=%p, flags=0x%llx)", cmdbuf, flags);
    return 0;
}

/* sceGnmEndCommandBuffer — finish recording. */
int32_t stub_sceGnmEndCommandBuffer(void* cmdbuf, uint64_t flags) {
    nvn_log("sceGnmEndCommandBuffer(buf=%p, flags=0x%llx)", cmdbuf, flags);
    return 0;
}

/* sceGnmSubmitCommandBuffers — submit command buffers to GPU. */
int32_t stub_sceGnmSubmitCommandBuffers(uint32_t count, const void* submissions) {
    nvn_log("sceGnmSubmitCommandBuffers(count=%u, subs=%p)", count, submissions);
    return 0;
}

/* ─── Initialization ───────────────────────────────────────────────────── */

void nvn_init(const char* log_path) {
    if (g_nvn_inited) return;
    if (log_path) {
        g_nvn_log = fopen(log_path, "wb");
    }
    nvn_log("nvn backend init (Switch/NVN target)");
    g_nvn_inited = true;
}

void nvn_shutdown(void) {
    if (!g_nvn_inited) return;
    nvn_log("nvn backend shutdown");
    if (g_nvn_log) { fclose(g_nvn_log); g_nvn_log = NULL; }
    g_nvn_inited = false;
}
