#define _GNU_SOURCE
#include "gpu_vk.h"
#include "gnm_state.h"
#include "wd2_gcn.h"
#include "wd2_gpu.h"
#include "wd2_tile.h"

#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <shaderc/shaderc.h>

/* ---- Vulkan entry points ------------------------------------------------ */
#define VK_FUNCS(X) \
    X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceFormatProperties) X(vkCreateDevice) \
    X(vkGetPhysicalDeviceFeatures2) X(vkGetDeviceQueue) X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) \
    X(vkAllocateMemory) X(vkBindBufferMemory) X(vkMapMemory) X(vkCreateImage) X(vkGetImageMemoryRequirements) \
    X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateSampler) X(vkCreateShaderModule) \
    X(vkDestroyShaderModule) X(vkCreateDescriptorSetLayout) X(vkCreatePipelineLayout) X(vkCreateGraphicsPipelines) \
    X(vkCreateComputePipelines) X(vkCreateDescriptorPool) X(vkResetDescriptorPool) X(vkAllocateDescriptorSets) \
    X(vkUpdateDescriptorSets) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) \
    X(vkEndCommandBuffer) X(vkQueueSubmit) X(vkCreateFence) X(vkWaitForFences) X(vkResetFences) \
    X(vkCmdPipelineBarrier) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdBindPipeline) \
    X(vkCmdBindDescriptorSets) X(vkCmdBindIndexBuffer) X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdDispatch) \
    X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdCopyImage) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) \
    X(vkCmdBlitImage) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) X(vkGetMemoryHostPointerPropertiesEXT) \
    X(vkDestroyBuffer) X(vkFreeMemory) X(vkDestroyImage) X(vkCmdSetBlendConstants) X(vkCreateDebugUtilsMessengerEXT) \
    X(vkCmdSetStencilReference) X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask)
#define X(f) static PFN_##f f##_;
VK_FUNCS(X)
#undef X

static shaderc_compiler_t (*sc_init)(void);
static shaderc_compile_options_t (*sc_opts)(void);
static void (*sc_opt_level)(shaderc_compile_options_t, shaderc_optimization_level);
static void (*sc_opt_env)(shaderc_compile_options_t, shaderc_target_env, uint32_t);
static shaderc_compilation_result_t (*sc_compile)(shaderc_compiler_t, const char*, size_t, shaderc_shader_kind,
                                                  const char*, const char*, shaderc_compile_options_t);
static shaderc_compilation_status (*sc_status)(shaderc_compilation_result_t);
static const char* (*sc_error)(shaderc_compilation_result_t);
static const char* (*sc_bytes)(shaderc_compilation_result_t);
static size_t (*sc_length)(shaderc_compilation_result_t);
static void (*sc_release)(shaderc_compilation_result_t);

/* ---- state -------------------------------------------------------------- */
typedef struct Area { uint64_t start, end; VkBuffer buffer; VkDeviceMemory memory; } Area;
typedef struct Surf {
    uint64_t addr;
    uint32_t w, h, d, mips, layers, bytes;
    bool bc, depth, display, bgr;
    VkFormat format;
    VkImage image;
    Wd2TileLevel level[16];
    uint64_t seq;             /* last write, 0 = never */
    uint64_t hash, hash_frame;
    uint64_t used_frame;
} Surf;
typedef struct Shader { uint64_t hash; VkShaderModule module; bool bad; } Shader;
typedef struct Pipe { uint64_t hash; VkPipeline pipeline; VkPipelineLayout layout; VkDescriptorSetLayout set; } Pipe;

enum { MAX_AREAS = 1024, MAX_SURFS = 4096, MAX_SHADERS = 8192, MAX_PIPES = 8192, UPLOAD_BYTES = 128 << 20, MAX_VIEWS = 256 };

static struct {
    Wd2VkConfig cfg;
    VkInstance instance;
    VkPhysicalDevice gpu;
    VkDevice dev;
    VkQueue queue;
    VkPhysicalDeviceMemoryProperties mem;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
    VkDescriptorPool descs;
    VkBuffer upload;
    uint8_t* upload_ptr;
    VkDeviceSize upload_at;
    shaderc_compiler_t compiler;
    shaderc_compile_options_t options;
    Area areas[MAX_AREAS];
    uint32_t area_count;
    Surf surfs[MAX_SURFS];
    uint32_t surf_count;
    Shader shaders[MAX_SHADERS];
    uint32_t shader_count;
    Pipe pipes[MAX_PIPES];
    uint32_t pipe_count;
    VkImageView views[MAX_VIEWS];
    uint32_t view_count;
    struct { uint32_t key[4]; VkSampler sampler; } samplers[1024];
    uint32_t sampler_count;
    uint64_t seq, frame;
    uint64_t draws, dispatches, skipped, errors, uploads, copies;
    uint64_t freed_cursor;
    bool recording, ready;
} G;

static void complain(const char* what, const char* detail) {
    if (G.errors++ < 60) fprintf(stderr, "[vk] %s: %s\n", what, detail);
}
static uint64_t hash_bytes(const void* p, size_t n, uint64_t h) {
    const uint8_t* b = (const uint8_t*)p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t v; memcpy(&v, b, 8); h = (h ^ v) * 0x9E3779B97F4A7C15ull; h ^= h >> 32; }
    for (; n; n--, b++) h = (h ^ *b) * 0x100000001B3ull;
    return h;
}

/* ---- guest memory ------------------------------------------------------- */
static bool readable(uint64_t a, uint64_t n) {
    uint64_t lo, hi;
    while (n) {
        if (!G.cfg.next_area(a, &lo, &hi) || lo > a) return false;
        if (hi - a >= n) return true;
        n -= hi - a;
        a = hi;
    }
    return true;
}
static bool guest_read(uint64_t a, void* dst, uint32_t n) {
    if (!a || !readable(a, n)) return false;
    memcpy(dst, (const void*)(uintptr_t)a, n);
    return true;
}

static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < G.mem.memoryTypeCount; i++)
        if ((bits >> i & 1) && (G.mem.memoryTypes[i].propertyFlags & want) == want) return i;
    for (uint32_t i = 0; i < G.mem.memoryTypeCount; i++) if (bits >> i & 1) return i;
    return 0;
}

/* Vulkan buffer over the guest area holding `a`. */
static Area* import_area(uint64_t a, uint64_t known_end) {
    if (G.area_count == MAX_AREAS) return NULL;
    /* Pieces of at most 1 GB. next_area() clips to its argument, so start from
     * the piece boundary to find where the area really begins. */
    const uint64_t chunk = 1ull << 30, s = a / chunk * chunk;
    uint64_t lo, hi = s;
    do {
        if (!G.cfg.next_area(hi, &lo, &hi) || lo > a) return NULL;
    } while (hi <= a);
    if (hi > s + chunk) hi = s + chunk;
    lo = (lo + 4095) & ~4095ull;
    hi &= ~4095ull;
    if (a < lo || a >= hi || hi <= known_end) return NULL;
    Area* e = &G.areas[G.area_count];
    memset(e, 0, sizeof *e);
    VkMemoryHostPointerPropertiesEXT hp = { VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT, NULL, 0 };
    const VkExternalMemoryHandleTypeFlagBits type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    if (vkGetMemoryHostPointerPropertiesEXT_(G.dev, type, (void*)(uintptr_t)lo, &hp) || !hp.memoryTypeBits) {
        complain("guest memory cannot be imported", "host pointer rejected");
        return NULL;
    }
    VkExternalMemoryBufferCreateInfo ext = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, NULL, type };
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &ext, .size = hi - lo,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
    if (vkCreateBuffer_(G.dev, &bi, NULL, &e->buffer)) return NULL;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements_(G.dev, e->buffer, &mr);
    VkImportMemoryHostPointerInfoEXT imp = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, NULL, type, (void*)(uintptr_t)lo };
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, hi - lo,
        memory_type(hp.memoryTypeBits & mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    VkResult r = vkAllocateMemory_(G.dev, &ai, NULL, &e->memory);
    if (r || vkBindBufferMemory_(G.dev, e->buffer, e->memory, 0)) {
        char t[96];
        snprintf(t, sizeof t, "%#llx+%#llx: %d", (unsigned long long)lo, (unsigned long long)(hi - lo), r);
        complain("guest memory import failed", t);
        vkDestroyBuffer_(G.dev, e->buffer, NULL);
        return NULL;
    }
    e->start = lo;
    e->end = hi;
    G.area_count++;
    return e;
}
static Area* area_for(uint64_t a, uint64_t n) {
    Area* best = NULL;
    for (uint32_t i = 0; i < G.area_count; i++)
        if (a >= G.areas[i].start && a < G.areas[i].end && (!best || G.areas[i].end > best->end)) best = &G.areas[i];
    if (best && best->end - a >= n) return best;
    Area* grown = import_area(a, best ? best->end : 0);
    return grown ? grown : best;
}

/* ---- commands ----------------------------------------------------------- */
static void begin(void) {
    if (G.recording) return;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vkBeginCommandBuffer_(G.cmd, &bi);
    G.recording = true;
}
static void barrier(void) {
    VkMemoryBarrier b = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
                          VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT };
    vkCmdPipelineBarrier_(G.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &b, 0, NULL, 0, NULL);
}
static bool finish(void);
/* Drops imports of guest ranges that were unmapped since the last call. */
static void forget_freed(void) {
    uint64_t lo, hi;
    while (G.cfg.next_freed && G.cfg.next_freed(&G.freed_cursor, &lo, &hi))
        for (uint32_t i = 0; i < G.area_count;) {
            Area* e = &G.areas[i];
            if (e->end <= lo || e->start >= hi) { i++; continue; }
            finish();
            vkDestroyBuffer_(G.dev, e->buffer, NULL);
            vkFreeMemory_(G.dev, e->memory, NULL);
            *e = G.areas[--G.area_count];
        }
}
/* Runs what was recorded and waits for it. */
static bool finish(void) {
    if (!G.recording) return true;
    barrier();
    vkEndCommandBuffer_(G.cmd);
    G.recording = false;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &G.cmd };
    VkResult r = vkQueueSubmit_(G.queue, 1, &si, G.fence);
    if (!r) r = vkWaitForFences_(G.dev, 1, &G.fence, VK_TRUE, 20000000000ull);
    if (r) {
        char t[32];
        snprintf(t, sizeof t, "%d", r);
        complain("GPU failure, rendering stopped", t);
        G.ready = false;
        return false;
    }
    vkResetFences_(G.dev, 1, &G.fence);
    vkResetDescriptorPool_(G.dev, G.descs, 0);
    for (uint32_t i = 0; i < G.view_count; i++) vkDestroyImageView_(G.dev, G.views[i], NULL);
    G.view_count = 0;
    G.upload_at = 0;
    return true;
}
/* Room in the upload buffer; runs pending work when it is full. */
static void* upload(VkDeviceSize n, VkDeviceSize* at) {
    if (n > UPLOAD_BYTES) return NULL;
    G.upload_at = (G.upload_at + 255) & ~(VkDeviceSize)255;
    if (G.upload_at + n > UPLOAD_BYTES) finish();
    begin();
    *at = G.upload_at;
    G.upload_at += n;
    return G.upload_ptr + *at;
}

/* ---- surfaces ----------------------------------------------------------- */
#define DEPTH_FORMAT VK_FORMAT_D32_SFLOAT_S8_UINT

/* Data format and number type of image descriptors and colour targets. */
static VkFormat image_format(uint32_t d, uint32_t n) {
    enum { UN, SN, US, SS, UI, SI, SRGB6, FL, X8, SRGB };
    if (n == SRGB6) n = SRGB;
    switch (d) {
    case 1: return n == UI ? VK_FORMAT_R8_UINT : n == SI ? VK_FORMAT_R8_SINT : n == SN ? VK_FORMAT_R8_SNORM
                 : n == SRGB ? VK_FORMAT_R8_SRGB : VK_FORMAT_R8_UNORM;
    case 2: return n == FL ? VK_FORMAT_R16_SFLOAT : n == UI ? VK_FORMAT_R16_UINT : n == SI ? VK_FORMAT_R16_SINT
                 : n == SN ? VK_FORMAT_R16_SNORM : VK_FORMAT_R16_UNORM;
    case 3: return n == UI ? VK_FORMAT_R8G8_UINT : n == SI ? VK_FORMAT_R8G8_SINT : n == SN ? VK_FORMAT_R8G8_SNORM : VK_FORMAT_R8G8_UNORM;
    case 4: return n == UI ? VK_FORMAT_R32_UINT : n == SI ? VK_FORMAT_R32_SINT : VK_FORMAT_R32_SFLOAT;
    case 5: return n == FL ? VK_FORMAT_R16G16_SFLOAT : n == UI ? VK_FORMAT_R16G16_UINT : n == SI ? VK_FORMAT_R16G16_SINT
                 : n == SN ? VK_FORMAT_R16G16_SNORM : VK_FORMAT_R16G16_UNORM;
    case 6: case 7: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 8: case 9: return n == UI ? VK_FORMAT_A2B10G10R10_UINT_PACK32 : VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 10: return n == UI ? VK_FORMAT_R8G8B8A8_UINT : n == SI ? VK_FORMAT_R8G8B8A8_SINT : n == SN ? VK_FORMAT_R8G8B8A8_SNORM
                  : n == SRGB ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    case 11: return n == UI ? VK_FORMAT_R32G32_UINT : n == SI ? VK_FORMAT_R32G32_SINT : VK_FORMAT_R32G32_SFLOAT;
    case 12: return n == FL ? VK_FORMAT_R16G16B16A16_SFLOAT : n == UI ? VK_FORMAT_R16G16B16A16_UINT : n == SI ? VK_FORMAT_R16G16B16A16_SINT
                  : n == SN ? VK_FORMAT_R16G16B16A16_SNORM : VK_FORMAT_R16G16B16A16_UNORM;
    case 14: return n == UI ? VK_FORMAT_R32G32B32A32_UINT : n == SI ? VK_FORMAT_R32G32B32A32_SINT : VK_FORMAT_R32G32B32A32_SFLOAT;
    case 16: return VK_FORMAT_R5G6B5_UNORM_PACK16;
    case 17: return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    case 34: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    case 35: return n == SRGB ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK : VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case 36: return n == SRGB ? VK_FORMAT_BC2_SRGB_BLOCK : VK_FORMAT_BC2_UNORM_BLOCK;
    case 37: return n == SRGB ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
    case 38: return n == SN ? VK_FORMAT_BC4_SNORM_BLOCK : VK_FORMAT_BC4_UNORM_BLOCK;
    case 39: return n == SN ? VK_FORMAT_BC5_SNORM_BLOCK : VK_FORMAT_BC5_UNORM_BLOCK;
    case 40: return n == SN || n == FL ? VK_FORMAT_BC6H_SFLOAT_BLOCK : VK_FORMAT_BC6H_UFLOAT_BLOCK;
    case 41: return n == SRGB ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC7_UNORM_BLOCK;
    default: return VK_FORMAT_UNDEFINED;
    }
}
static uint32_t format_bytes(uint32_t d) {
    static const uint8_t b[] = { 0, 1, 2, 2, 4, 4, 4, 4, 4, 4, 4, 8, 8, 12, 16, 0, 2, 2, 2, 2, 4 };
    if (d < sizeof b) return b[d];
    if (d == 34) return 4;
    if (d == 35 || d == 38) return 8;
    return d >= 36 && d <= 41 ? 16 : 0;
}
static VkImageAspectFlags aspect(const Surf* s) { return s->depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT; }

static uint64_t surf_bytes(const Surf* s) {
    const Wd2TileLevel* l = &s->level[s->mips - 1];
    return l->offset + l->layer_bytes * s->layers * s->d;
}
/* Hash of samples spread over the guest memory of a surface. */
static uint64_t surf_hash(const Surf* s) {
    uint64_t n = surf_bytes(s), h = n, step = n / 65536 / 64 * 64;
    if (!s->addr || !readable(s->addr, n)) return 0;
    if (step < 64) step = 64;
    for (uint64_t o = 0; o + 64 <= n; o += step) h = hash_bytes((const void*)(uintptr_t)(s->addr + o), 64, h);
    return h;
}

static void copy_from_memory(Surf* s) {
    if (s->depth) return; /* depth always comes from the GPU */
    for (uint32_t m = 0; m < s->mips; m++) {
        const Wd2TileLevel* l = &s->level[m];
        uint32_t depth = s->d >> m ? s->d >> m : 1, slices = s->layers * depth;
        uint64_t row = (uint64_t)l->w * s->bytes, one = row * l->h;
        for (uint32_t z = 0; z < slices; z++) {
            VkDeviceSize at;
            uint8_t* dst = upload(one, &at);
            if (!dst) { complain("texture too large", ""); return; }
            wd2_tile_read(l, s->bytes, s->display, z, (const void*)(uintptr_t)(s->addr + l->offset + l->layer_bytes * z), dst);
            uint32_t w = s->w >> m ? s->w >> m : 1, h = s->h >> m ? s->h >> m : 1;
            VkBufferImageCopy c = { .bufferOffset = at,
                .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, m, s->d > 1 ? 0 : z, 1 },
                .imageOffset = { 0, 0, s->d > 1 ? (int32_t)z : 0 }, .imageExtent = { w, h, 1 } };
            vkCmdCopyBufferToImage_(G.cmd, G.upload, s->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        }
    }
    barrier();
    G.uploads++;
}

/* Copies level 0 of `o` into level `m` of `s`. */
static void copy_surface(Surf* s, uint32_t m, Surf* o) {
    uint32_t w = s->w >> m ? s->w >> m : 1, h = s->h >> m ? s->h >> m : 1;
    if (o->w < w) w = o->w;
    if (o->h < h) h = o->h;
    uint32_t layers = s->layers < o->layers ? s->layers : o->layers, d = s->d < o->d ? s->d : o->d;
    begin();
    barrier();
    if (s->depth == o->depth) {
        VkImageCopy c = { .srcSubresource = { aspect(o), 0, 0, layers }, .dstSubresource = { aspect(s), m, 0, layers }, .extent = { w, h, d } };
        vkCmdCopyImage_(G.cmd, o->image, VK_IMAGE_LAYOUT_GENERAL, s->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    } else {
        VkDeviceSize at;
        if (!upload((VkDeviceSize)w * h * s->bytes, &at)) return;
        VkBufferImageCopy c = { .bufferOffset = at, .imageSubresource = { aspect(o), 0, 0, 1 }, .imageExtent = { w, h, 1 } };
        vkCmdCopyImageToBuffer_(G.cmd, o->image, VK_IMAGE_LAYOUT_GENERAL, G.upload, 1, &c);
        barrier();
        c.imageSubresource = (VkImageSubresourceLayers){ aspect(s), m, 0, 1 };
        vkCmdCopyBufferToImage_(G.cmd, G.upload, s->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }
    barrier();
    G.copies++;
}

/* Brings a surface up to date with guest memory and with newer surfaces that
 * alias its levels. */
static void refresh(Surf* s) {
    if (s->hash_frame != G.frame + 1) {
        s->hash_frame = G.frame + 1;
        uint64_t h = surf_hash(s);
        if (h && h != s->hash) {
            s->hash = h;
            copy_from_memory(s);
            s->seq = ++G.seq;
        }
    }
    uint64_t newest = s->seq;
    for (uint32_t m = 0; m < s->mips; m++) {
        Surf* best = NULL;
        for (uint32_t i = 0; i < G.surf_count; i++) {
            Surf* o = &G.surfs[i];
            if (o != s && o->addr == s->addr + s->level[m].offset && o->bytes == s->bytes && !o->bc && !s->bc && o->seq > s->seq &&
                (!best || o->seq > best->seq))
                best = o;
        }
        if (!best) continue;
        copy_surface(s, m, best);
        s->bgr = best->bgr;
        if (best->seq > newest) newest = best->seq;
    }
    s->seq = newest;
}

typedef struct SurfKey {
    uint64_t addr;
    uint32_t w, h, d, mips, layers, bytes, pitch, tile_index;
    bool bc, depth;
    VkFormat format;
} SurfKey;

static Surf* surface(const SurfKey* k) {
    for (uint32_t i = 0; i < G.surf_count; i++) {
        Surf* s = &G.surfs[i];
        if (s->addr == k->addr && s->w == k->w && s->h == k->h && s->d == k->d && s->mips == k->mips && s->layers == k->layers &&
            s->bytes == k->bytes && s->bc == k->bc && s->depth == k->depth && (!k->bc || s->format == k->format)) {
            s->used_frame = G.frame;
            return s;
        }
    }
    if (G.surf_count == MAX_SURFS || !k->w || !k->h || k->w > 16384 || k->h > 16384) return NULL;
    Surf* s = &G.surfs[G.surf_count];
    memset(s, 0, sizeof *s);
    s->addr = k->addr; s->w = k->w; s->h = k->h; s->d = k->d; s->mips = k->mips; s->layers = k->layers;
    s->bytes = k->bytes; s->bc = k->bc; s->depth = k->depth; s->format = k->format;
    s->used_frame = G.frame;
    Wd2Tile tile = wd2_tile_mode(k->tile_index, &s->display);
    uint32_t div = k->bc ? 4 : 1;
    wd2_tile_levels((k->w + div - 1) / div, (k->h + div - 1) / div, k->pitch / div, k->layers * k->d, k->mips, k->bytes, tile, s->level);
    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (k->depth) usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    else if (!k->bc && k->format != VK_FORMAT_E5B9G9R9_UFLOAT_PACK32) usage |= VK_IMAGE_USAGE_STORAGE_BIT | (k->d > 1 ? 0 : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = (k->depth ? 0u : (VkImageCreateFlags)VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT),
        .imageType = k->d > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, .format = k->format, .extent = { k->w, k->h, k->d },
        .mipLevels = k->mips, .arrayLayers = k->layers, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage };
    if (vkCreateImage_(G.dev, &ii, NULL, &s->image)) { complain("image creation failed", ""); return NULL; }
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements_(G.dev, s->image, &mr);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    VkDeviceMemory m;
    if (vkAllocateMemory_(G.dev, &ai, NULL, &m) || vkBindImageMemory_(G.dev, s->image, m, 0)) {
        complain("out of video memory", "");
        vkDestroyImage_(G.dev, s->image, NULL);
        return NULL;
    }
    G.surf_count++;
    begin();
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = s->image,
        .subresourceRange = { k->depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
                              0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS } };
    vkCmdPipelineBarrier_(G.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    if (k->depth) {
        VkClearDepthStencilValue v = { 0.0f, 0 };
        vkCmdClearDepthStencilImage_(G.cmd, s->image, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &b.subresourceRange);
    } else if (!k->bc && k->format != VK_FORMAT_E5B9G9R9_UFLOAT_PACK32) {
        VkClearColorValue v = { { 0 } };
        vkCmdClearColorImage_(G.cmd, s->image, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &b.subresourceRange);
    }
    barrier();
    return s;
}

static VkImageView make_view(Surf* s, VkImageViewType type, VkFormat f, uint32_t mip, uint32_t mips, uint32_t layer, uint32_t layers,
                             uint32_t swizzle, VkImageUsageFlags usage) {
    if (G.view_count == MAX_VIEWS) return VK_NULL_HANDLE;
    static const VkComponentSwizzle sw[8] = { VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO,
                                              VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A };
    VkImageViewUsageCreateInfo u = { VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, NULL, usage };
    bool ds = usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .pNext = &u, .image = s->image, .viewType = type,
        .format = s->depth ? DEPTH_FORMAT : f,
        .subresourceRange = { s->depth ? VK_IMAGE_ASPECT_DEPTH_BIT | (ds ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u) : VK_IMAGE_ASPECT_COLOR_BIT, mip, mips, layer, layers } };
    if (swizzle != ~0u) vi.components = (VkComponentMapping){ sw[swizzle & 7], sw[swizzle >> 3 & 7], sw[swizzle >> 6 & 7], sw[swizzle >> 9 & 7] };
    VkImageView v;
    if (vkCreateImageView_(G.dev, &vi, NULL, &v)) { complain("view creation failed", ""); return VK_NULL_HANDLE; }
    return G.views[G.view_count++] = v;
}

/* Surface behind an image descriptor. */
static Surf* image_surface(const uint32_t* t, VkFormat* fmt) {
    uint32_t type = t[3] >> 28, d = t[1] >> 20 & 63, n = t[1] >> 26 & 15, tile = t[3] >> 20 & 31;
    if (type < 8) return NULL;
    SurfKey k = { .addr = (t[0] | (uint64_t)(t[1] & 0xFF) << 32) << 8, .w = (t[2] & 0x3FFF) + 1, .h = (t[2] >> 14 & 0x3FFF) + 1,
                  .d = 1, .mips = 1, .layers = 1, .pitch = (t[4] >> 13 & 0x3FFF) + 1, .tile_index = tile };
    *fmt = image_format(d, n);
    k.format = *fmt;
    k.bytes = format_bytes(d);
    k.bc = d >= 35 && d <= 41;
    if (*fmt == VK_FORMAT_UNDEFINED || !k.bytes || !k.addr) {
        char s[64];
        snprintf(s, sizeof s, "dfmt=%u nfmt=%u type=%u addr=%#llx", d, n, type, (unsigned long long)k.addr);
        if (k.addr) complain("unsupported image format", s);
        return NULL;
    }
    if (type == 8 || type == 12) k.h = 1;
    if (type == 10) k.d = (t[4] & 0x1FFF) + 1;
    else if (type == 11) k.layers = ((t[4] & 0x1FFF) + 1) * 6;
    else if (type == 12 || type == 13 || type == 15) k.layers = (t[4] & 0x1FFF) + 1;
    if (type < 14) k.mips = (t[3] >> 16 & 15) + 1;
    uint32_t big = k.w > k.h ? k.w : k.h, max = 1;
    if (k.d > big) big = k.d;
    while (big >> max) max++;
    if (k.mips > max) k.mips = max;
    /* A depth buffer read back as a texture keeps its own image. */
    if (k.bytes == 4 && k.mips == 1 && k.layers == 1)
        for (uint32_t i = 0; i < G.surf_count; i++) {
            Surf* s = &G.surfs[i];
            if (!s->depth || s->addr != k.addr || s->w != k.w || s->h != k.h) continue;
            bool newer = false;
            for (uint32_t j = 0; j < G.surf_count; j++)
                if (j != i && G.surfs[j].addr == k.addr && G.surfs[j].seq > s->seq) newer = true;
            if (!newer) return s;
        }
    Surf* s = surface(&k);
    if (s) refresh(s);
    return s;
}

static VkSampler sampler(const uint32_t* d) {
    for (uint32_t i = 0; i < G.sampler_count; i++) if (!memcmp(G.samplers[i].key, d, 16)) return G.samplers[i].sampler;
    if (G.sampler_count == 1024) return G.samplers[0].sampler;
    static const VkSamplerAddressMode am[8] = { VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
        VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE };
    static const VkBorderColor bc[4] = { VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK,
        VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE, VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK };
    uint32_t mag = d[2] >> 20 & 3, min = d[2] >> 22 & 3, mip = d[2] >> 26 & 3, an = d[0] >> 9 & 7;
    VkSamplerCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = mag & 1 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST, .minFilter = min & 1 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = mip == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = am[d[0] & 7], .addressModeV = am[d[0] >> 3 & 7], .addressModeW = am[d[0] >> 6 & 7],
        .mipLodBias = (float)((int32_t)(d[2] << 18) >> 18) / 256.0f, .anisotropyEnable = min >= 2 && an, .maxAnisotropy = (float)(1u << (an > 4 ? 4 : an)),
        .minLod = (float)(d[1] & 0xFFF) / 256.0f, .maxLod = mip ? (float)(d[1] >> 12 & 0xFFF) / 256.0f : 0.0f, .borderColor = bc[d[3] >> 30] };
    if (si.mipLodBias > 15.0f) si.mipLodBias = 15.0f;
    if (si.mipLodBias < -15.0f) si.mipLodBias = -15.0f;
    if (si.maxLod < si.minLod) si.maxLod = si.minLod;
    VkSampler s;
    if (vkCreateSampler_(G.dev, &si, NULL, &s)) return VK_NULL_HANDLE;
    memcpy(G.samplers[G.sampler_count].key, d, 16);
    return G.samplers[G.sampler_count++].sampler = s;
}

/* ---- shaders and descriptors -------------------------------------------- */
static bool g_trace;
static double seconds(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}
static void report_slow(const char* what, uint64_t code, double since) {
    double d = seconds() - since;
    if (d > 1.0) fprintf(stderr, "[vk] %s of shader %#llx took %.1f s\n", what, (unsigned long long)code, d);
}
static VkShaderModule compile(const char* text, shaderc_shader_kind kind, uint64_t* hash) {
    size_t n = strlen(text);
    uint64_t h = hash_bytes(text, n, (uint64_t)kind + 1);
    *hash = h;
    for (uint32_t i = 0; i < G.shader_count; i++) if (G.shaders[i].hash == h) return G.shaders[i].module;
    if (G.shader_count == MAX_SHADERS) return VK_NULL_HANDLE;
    Shader* s = &G.shaders[G.shader_count++];
    s->hash = h;
    shaderc_compilation_result_t r = sc_compile(G.compiler, text, n, kind, "gcn", "main", G.options);
    if (sc_status(r) != shaderc_compilation_status_success) {
        char msg[400], path[600];
        snprintf(msg, sizeof msg, "%.380s", sc_error(r));
        complain("shader does not compile", msg);
        if (G.cfg.dump_dir) {
            snprintf(path, sizeof path, "%s/bad_%016llx.glsl", G.cfg.dump_dir, (unsigned long long)h);
            FILE* f = fopen(path, "w");
            if (f) { fputs(text, f); fclose(f); }
        }
    } else {
        VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sc_length(r), (const uint32_t*)(const void*)sc_bytes(r) };
        vkCreateShaderModule_(G.dev, &mi, NULL, &s->module);
    }
    sc_release(r);
    return s->module;
}

typedef struct Binds {
    VkDescriptorSetLayoutBinding layout[2 * (WD2_GCN_MAX_RES + 1)];
    VkWriteDescriptorSet write[2 * (WD2_GCN_MAX_RES + 1)];
    union { VkDescriptorBufferInfo b; VkDescriptorImageInfo i; } info[2 * (WD2_GCN_MAX_RES + 1)];
    Surf* stored[WD2_GCN_MAX_RES];
    uint32_t n, stored_count;
    uint64_t hash;
} Binds;

static bool bind_shader(Binds* b, const Wd2GcnOutput* o, uint32_t base, VkShaderStageFlags stage) {
    for (uint32_t r = 0; r <= o->res_count; r++) {
        uint32_t k = b->n++;
        VkDescriptorType type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        memset(&b->info[k], 0, sizeof b->info[k]);
        if (!r) {
            VkDeviceSize at;
            void* dst = upload(sizeof(uint32_t) * o->const_count, &at);
            if (!dst) return false;
            memcpy(dst, o->consts, sizeof(uint32_t) * o->const_count);
            b->info[k].b = (VkDescriptorBufferInfo){ G.upload, at, sizeof(uint32_t) * o->const_count };
        } else {
            const Wd2GcnRes* e = &o->res[r - 1];
            const uint32_t* d = e->desc;
            if (e->kind == WD2_RES_BUFFER) {
                uint64_t a = d[0] | (uint64_t)(d[1] & 0xFFF) << 32, stride = d[1] >> 16 & 0x3FFF;
                uint64_t n = (uint64_t)d[2] * (stride ? stride : 1);
                Area* m = a && n ? area_for(a, n) : NULL;
                if (m) {
                    if (n > m->end - a) n = m->end - a;
                    if (a & 3) complain("unaligned buffer", "");
                    b->info[k].b = (VkDescriptorBufferInfo){ m->buffer, (a & ~3ull) - m->start, (n + 3) & ~3ull };
                    if (b->info[k].b.offset + b->info[k].b.range > m->end - m->start) b->info[k].b.range = m->end - m->start - b->info[k].b.offset;
                } else {
                    b->info[k].b = (VkDescriptorBufferInfo){ VK_NULL_HANDLE, 0, VK_WHOLE_SIZE };
                }
            } else if (e->kind == WD2_RES_SAMPLER) {
                type = VK_DESCRIPTOR_TYPE_SAMPLER;
                b->info[k].i.sampler = sampler(d);
            } else {
                bool st = e->kind == WD2_RES_STORAGE_IMAGE;
                type = st ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                b->info[k].i.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                VkFormat f = VK_FORMAT_UNDEFINED;
                Surf* s = image_surface(d, &f);
                if (s && !(st && (s->bc || s->depth))) {
                    uint32_t t = d[3] >> 28, first = d[3] >> 12 & 15, last = d[3] >> 16 & 15;
                    if (t >= 14) first = last = 0;
                    if (last >= s->mips) last = s->mips - 1;
                    if (first > last) first = last;
                    uint32_t l0 = d[5] & 0x1FFF, l1 = d[5] >> 13 & 0x1FFF;
                    if (t == 11) { l0 *= 6; l1 = l1 * 6 + 5; }
                    if (l1 >= s->layers) l1 = s->layers - 1;
                    if (l0 > l1) l0 = l1;
                    VkImageViewType vt = t == 10 ? VK_IMAGE_VIEW_TYPE_3D : e->array_view ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
                    if (st) {
                        /* sRGB formats cannot be stored to; keep the raw layout. */
                        if (f == VK_FORMAT_R8G8B8A8_SRGB) f = VK_FORMAT_R8G8B8A8_UNORM;
                        first += (uint32_t)e->storage_mip;
                        if (first >= s->mips) first = s->mips - 1;
                        last = first;
                    }
                    if (t == 10 && s->d == 1) s = NULL; /* one-slice volumes are created as 2D images */
                    if (s) b->info[k].i.imageView = make_view(s, vt, f, first, last - first + 1, l0, e->array_view ? l1 - l0 + 1 : 1,
                        st ? ~0u : d[3] & 0xFFF, st ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT);
                    if (s && st) b->stored[b->stored_count++] = s;
                }
            }
        }
        b->layout[k] = (VkDescriptorSetLayoutBinding){ base + r, type, 1, stage, NULL };
        b->write[k] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = base + r, .descriptorCount = 1,
            .descriptorType = type, .pImageInfo = &b->info[k].i, .pBufferInfo = &b->info[k].b };
        b->hash = hash_bytes(&(uint32_t[]){ base + r, type, stage }, 12, b->hash);
    }
    return true;
}
static VkDescriptorSet write_set(Binds* b, VkDescriptorSetLayout layout) {
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, G.descs, 1, &layout };
    VkDescriptorSet set;
    if (vkAllocateDescriptorSets_(G.dev, &ai, &set)) return VK_NULL_HANDLE;
    for (uint32_t i = 0; i < b->n; i++) b->write[i].dstSet = set;
    vkUpdateDescriptorSets_(G.dev, b->n, b->write, 0, NULL);
    return set;
}
static Pipe* find_pipe(uint64_t hash) {
    for (uint32_t i = 0; i < G.pipe_count; i++) if (G.pipes[i].hash == hash) return &G.pipes[i];
    return NULL;
}
static Pipe* new_pipe(uint64_t hash, const Binds* b) {
    if (G.pipe_count == MAX_PIPES) return NULL;
    Pipe* p = &G.pipes[G.pipe_count++];
    memset(p, 0, sizeof *p);
    p->hash = hash;
    VkDescriptorSetLayoutCreateInfo li = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = b->n, .pBindings = b->layout };
    vkCreateDescriptorSetLayout_(G.dev, &li, NULL, &p->set);
    VkPipelineLayoutCreateInfo pi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &p->set };
    vkCreatePipelineLayout_(G.dev, &pi, NULL, &p->layout);
    return p;
}

static void trace_shader(const Wd2GcnInput* in, const Wd2GcnOutput* o);

/* With WD2_SWITCH_SHADERS=DIR: the Switch version of every shader used, for
 * tools/build_shaders.py. */
static void export_text(const char* glsl, uint32_t kind) {
    static const char* const ext[] = { "frag", "vert", "comp", "geom" };
    const char* dir = getenv("WD2_SWITCH_SHADERS");
    if (!dir || !glsl) return;
    char path[600];
    snprintf(path, sizeof path, "%s/%016llx.%s", dir, (unsigned long long)wd2_gcn_hash(glsl, kind), ext[kind]);
    FILE* f = fopen(path, "rb");
    if (!f && (f = fopen(path, "wb"))) fputs(glsl, f);
    if (f) fclose(f);
}
static void export_shader(const Wd2GcnInput* in) {
    static Wd2GcnOutput o;
    if (!getenv("WD2_SWITCH_SHADERS")) return;
    Wd2GcnInput k = *in;
    k.deko = true;
    /* Also checks the cache the Switch renderer relies on. */
    static Wd2GcnOutput c;
    const bool ok = wd2_gcn_translate(&k, &o), cached = wd2_gcn_translate_cached(&k, &c);
    if (ok != cached || (ok && (strcmp(o.glsl, c.glsl) || o.hash != c.hash || o.const_count != c.const_count || o.res_count != c.res_count ||
                                memcmp(o.consts, c.consts, 4ull * o.const_count) || memcmp(o.res, c.res, o.res_count * sizeof o.res[0]) ||
                                o.tex_count != c.tex_count || memcmp(o.tex, c.tex, o.tex_count * sizeof o.tex[0]) ||
                                o.params != c.params || o.flat_params != c.flat_params)))
        complain("the shader cache differs", "");
    if (ok) export_text(o.glsl, k.stage);
    else complain("no Switch version of a shader", o.error);
    free(o.glsl);
    o.glsl = NULL;
}
static Wd2GcnOutput* translate(const Wd2GcnInput* in) {
    static Wd2GcnOutput out[3];
    Wd2GcnOutput* o = &out[in->stage];
    free(o->glsl);
    if (!wd2_gcn_translate(in, o)) {
        char t[200];
        snprintf(t, sizeof t, "%#llx: %s", (unsigned long long)in->code, o->error);
        complain("shader not translated", t);
        return NULL;
    }
    trace_shader(in, o);
    export_shader(in);
    return o;
}

/* With WD2_VK_TRACE set: the text and the resources of every shader used. */
static void trace_shader(const Wd2GcnInput* in, const Wd2GcnOutput* o) {
    static const char* const kind[] = { "buffer", "image", "storage", "sampler" };
    if (!g_trace) return;
    fprintf(stderr, "[vk] op %llu stage %d shader %#llx\n", (unsigned long long)(G.draws + G.dispatches), in->stage, (unsigned long long)in->code);
    for (uint32_t i = 0; i < o->res_count; i++) {
        const uint32_t* d = o->res[i].desc;
        fprintf(stderr, "[vk]   %u %s%s %08x %08x %08x %08x %08x %08x\n", i, kind[o->res[i].kind], o->res[i].written ? " w" : "", d[0], d[1], d[2], d[3], d[4], d[5]);
    }
    if (!G.cfg.dump_dir) return;
    char path[600];
    snprintf(path, sizeof path, "%s/%llx.glsl", G.cfg.dump_dir, (unsigned long long)in->code);
    FILE* f = fopen(path, "w");
    if (f) { fputs(o->glsl, f); fclose(f); }
}

/* ---- drawing ------------------------------------------------------------ */
static VkSampleCountFlagBits one_sample = VK_SAMPLE_COUNT_1_BIT;

static float f32(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }

static VkShaderModule rect_shader(uint32_t params, uint32_t flat, uint64_t* hash) {
    char* t = wd2_gcn_rect_shader(params, flat);
    VkShaderModule m = t ? compile(t, shaderc_glsl_geometry_shader, hash) : VK_NULL_HANDLE;
    export_text(t, 3);
    free(t);
    return m;
}

static void scissor_min(VkRect2D* r, uint32_t tl, uint32_t br) {
    int32_t x0 = (int32_t)(tl & 0x7FFF), y0 = (int32_t)(tl >> 16 & 0x7FFF), x1 = (int32_t)(br & 0x7FFF), y1 = (int32_t)(br >> 16 & 0x7FFF);
    if (!x1 && !y1) return; /* never set */
    int32_t rx = r->offset.x + (int32_t)r->extent.width, ry = r->offset.y + (int32_t)r->extent.height;
    if (x0 > r->offset.x) r->offset.x = x0;
    if (y0 > r->offset.y) r->offset.y = y0;
    if (x1 < rx) rx = x1;
    if (y1 < ry) ry = y1;
    r->extent.width = rx > r->offset.x ? (uint32_t)(rx - r->offset.x) : 0;
    r->extent.height = ry > r->offset.y ? (uint32_t)(ry - r->offset.y) : 0;
}
static VkStencilOp stencil_op(uint32_t v) {
    static const VkStencilOp o[10] = { VK_STENCIL_OP_KEEP, VK_STENCIL_OP_ZERO, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
        VK_STENCIL_OP_INCREMENT_AND_CLAMP, VK_STENCIL_OP_DECREMENT_AND_CLAMP, VK_STENCIL_OP_INVERT, VK_STENCIL_OP_INCREMENT_AND_WRAP, VK_STENCIL_OP_DECREMENT_AND_WRAP };
    return v < 10 ? o[v] : VK_STENCIL_OP_KEEP;
}

typedef Wd2DrawCall DrawCall;

/* Everything that ends up in the pipeline object besides the shaders. */
typedef struct PipeState {
    uint32_t targets, topology, ctl, stencil, cull, clip_z, write_mask, depth;
    uint32_t blend[8];
    VkFormat format[8];
} PipeState;

static void save_target(const uint32_t* R, uint64_t n);

static void draw(const uint32_t* R, const DrawCall* dc) {
    G.draws++;
    forget_freed();
    if (!dc->count || !dc->instances) return;
    if (R[0xA2D5] & 0xFF) { G.skipped++; complain("draw skipped", "geometry or tessellation stages"); return; }
    uint64_t vs_addr = (R[0x2C48] | (uint64_t)R[0x2C49] << 32) << 8, ps_addr = (R[0x2C08] | (uint64_t)R[0x2C09] << 32) << 8;
    if (!vs_addr) { G.skipped++; return; }
    uint32_t prim = R[0xC242], topo;
    bool quads = prim == 19, rect = prim == 17;
    switch (prim) {
    case 1: topo = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
    case 2: topo = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
    case 3: topo = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
    case 4: case 17: case 19: topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
    case 5: topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; break;
    case 6: topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
    default: G.skipped++; complain("draw skipped", "primitive type"); return;
    }

    /* Render targets. */
    PipeState st;
    memset(&st, 0, sizeof st);
    st.topology = topo;
    Surf* rt[8] = { 0 };
    uint32_t rt_layer[8] = { 0 };
    Wd2GcnInput pi = { .stage = WD2_GCN_PS, .read = guest_read, .binding_base = 100 };
    uint32_t ew = 16384, eh = 16384;
    uint32_t cb_mode = R[0xA202] >> 4 & 7;
    for (uint32_t i = 0; i < 8; i++) {
        const uint32_t* c = &R[0xA318 + 15 * i];
        uint32_t info = c[4], f = info >> 2 & 31, nt = info >> 8 & 7, mask = R[0xA08E] >> 4 * i & R[0xA08F] >> 4 * i & 15;
        if (!f || !c[0] || (!mask && cb_mode != 2)) continue;
        SurfKey k = { .addr = (uint64_t)c[0] << 8, .d = 1, .mips = 1, .layers = 1, .bytes = format_bytes(f), .format = image_format(f, nt),
                      .pitch = ((c[1] & 0x7FF) + 1) * 8, .tile_index = c[5] & 31 };
        uint32_t size = R[0x10000 + i];
        k.w = size & 0xFFFF;
        k.h = size >> 16;
        if (!k.w || !k.h) { k.w = k.pitch; k.h = ((c[2] & 0x3FFFFF) + 1) * 64 / k.pitch; }
        uint32_t layer = c[3] & 0x7FF;
        k.layers = (c[3] >> 13 & 0x7FF) + 1;
        if (k.layers <= layer) k.layers = layer + 1;
        if (k.format == VK_FORMAT_UNDEFINED || !k.bytes) { complain("unsupported target format", ""); continue; }
        Surf* s = surface(&k);
        if (!s) continue;
        refresh(s);
        s->bgr = (info >> 11 & 3) == 1;
        /* Fast clear: a zero CMASK marks the whole surface as cleared. */
        if (info >> 13 & 1 && c[7]) {
            uint64_t cm = (uint64_t)c[7] << 8;
            uint32_t v;
            if (guest_read(cm, &v, 4) && !v) {
                VkClearColorValue cv = { { 0 } };
                if (f == 12 && nt == 7) for (int e = 0; e < 4; e++) {
                    uint32_t hv = c[11 + e / 2] >> (e & 1 ? 16 : 0) & 0xFFFF, ex = hv >> 10 & 31;
                    float m = (float)(hv & 1023) / 1024.0f;
                    cv.float32[e] = (hv >> 15 ? -1.0f : 1.0f) * (ex ? (1.0f + m) * (float)(1u << ex) / 32768.0f : m / 16384.0f);
                } else if (f == 10) for (int e = 0; e < 4; e++) cv.float32[e] = (float)(c[11] >> 8 * e & 255) / 255.0f;
                VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, s->layers };
                begin();
                vkCmdClearColorImage_(G.cmd, s->image, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &all);
                barrier();
                *(volatile uint32_t*)(uintptr_t)cm = ~0u; /* expanded */
                s->seq = ++G.seq;
            }
        }
        if (!mask) continue;
        rt[i] = s;
        rt_layer[i] = layer;
        st.targets = i + 1;
        st.format[i] = k.format;
        st.blend[i] = R[0xA1E0 + i];
        st.write_mask |= mask << 4 * i;
        pi.rt_type[i] = nt == 4 ? 2 : nt == 5 ? 3 : 1;
        pi.rt_swap[i] = info >> 11 & 3;
        if (k.w < ew) ew = k.w;
        if (k.h < eh) eh = k.h;
    }
    if (cb_mode == 2) return; /* fast clear elimination: done above */

    /* Depth. */
    Surf* ds = NULL;
    uint32_t zinfo = R[0xA010];
    if ((zinfo & 3) && R[0xA014]) {
        SurfKey k = { .addr = (uint64_t)R[0xA014] << 8, .d = 1, .mips = 1, .layers = 1, .bytes = 4, .depth = true, .format = DEPTH_FORMAT,
                      .pitch = ((R[0xA016] & 0x7FF) + 1) * 8, .tile_index = 2 };
        k.w = k.pitch;
        k.h = ((R[0xA016] >> 11 & 0x7FF) + 1) * 8;
        uint32_t sx = R[0xA00D] & 0x7FFF, sy = R[0xA00D] >> 16 & 0x7FFF;
        /* The descriptor holds padded sizes; the scissor has the real one. */
        if (ew != 16384 && ew <= k.w && eh <= k.h) { k.w = ew; k.h = eh; }
        else if (sx && sy && sx <= k.w && sy <= k.h) { k.w = sx; k.h = sy; }
        ds = surface(&k);
        if (ds) {
            uint64_t ht = (uint64_t)R[0xA005] << 8;
            uint32_t v;
            bool clear = false;
            if (zinfo >> 29 & 1 && ht && guest_read(ht, &v, 4) && !(v & 15)) {
                clear = true;
                *(volatile uint32_t*)(uintptr_t)ht = v | 15;
            }
            if (R[0xA000] & 1) clear = true;
            if (clear) {
                VkClearDepthStencilValue cv = { f32(R[0xA00B]), R[0xA00A] & 255 };
                VkImageSubresourceRange all = { VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1 };
                begin();
                vkCmdClearDepthStencilImage_(G.cmd, ds->image, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &all);
                barrier();
                ds->seq = ++G.seq;
            } else {
                refresh(ds);
            }
            st.depth = 1;
            st.ctl = R[0xA200];
            st.stencil = R[0xA10B];
            if (k.w < ew) ew = k.w;
            if (k.h < eh) eh = k.h;
        }
    }
    if (!st.targets && !(ds && (st.ctl & 7))) { finish(); return; }
    if (ew == 16384) return;

    /* Shaders. */
    Wd2GcnInput vi = { .stage = WD2_GCN_VS, .code = vs_addr, .rsrc2 = R[0x2C4B], .read = guest_read, .binding_base = 0,
                       .gl_clip_space = !(R[0xA204] >> 19 & 1) };
    memcpy(vi.user, &R[0x2C4C], sizeof vi.user);
    Wd2GcnOutput* vo = translate(&vi);
    if (!vo) { G.skipped++; return; }
    Wd2GcnOutput* po = NULL;
    if (ps_addr) {
        pi.code = ps_addr;
        pi.rsrc2 = R[0x2C0B];
        pi.ps_ena = R[0xA1B3];
        pi.ps_addr = R[0xA1B4];
        pi.col_format = R[0xA1C5];
        memcpy(pi.user, &R[0x2C0C], sizeof pi.user);
        memcpy(pi.ps_input_cntl, &R[0xA191], sizeof pi.ps_input_cntl);
        po = translate(&pi);
        if (!po) { G.skipped++; return; }
    }
    uint64_t h[3] = { 0 };
    double t0 = seconds();
    VkShaderModule vm = compile(vo->glsl, shaderc_glsl_vertex_shader, &h[0]);
    VkShaderModule pm = po ? compile(po->glsl, shaderc_glsl_fragment_shader, &h[1]) : VK_NULL_HANDLE;
    VkShaderModule gm = rect ? rect_shader(vo->params, po ? po->flat_params & vo->params : 0, &h[2]) : VK_NULL_HANDLE;
    if (!vm || (po && !pm) || (rect && !gm)) { G.skipped++; return; }

    report_slow("compilation", ps_addr, t0);

    static Binds b;
    b.n = b.stored_count = 0;
    b.hash = 0;
    if (!bind_shader(&b, vo, 0, VK_SHADER_STAGE_VERTEX_BIT) || (po && !bind_shader(&b, po, 100, VK_SHADER_STAGE_FRAGMENT_BIT))) { G.skipped++; return; }

    /* A target that is also sampled must be read from a copy. Vulkan allows
     * GENERAL layout feedback only without overlap; AMD hardware tolerates it. */
    st.cull = R[0xA205] & 7;
    st.clip_z = R[0xA204] >> 26 & 3;
    uint64_t hash = hash_bytes(&st, sizeof st, hash_bytes(h, sizeof h, b.hash));
    Pipe* p = find_pipe(hash);
    if (!p) {
        p = new_pipe(hash, &b);
        if (!p) return;
        VkPipelineShaderStageCreateInfo ss[3];
        uint32_t sn = 0;
        ss[sn++] = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vm, .pName = "main" };
        if (gm) ss[sn++] = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_GEOMETRY_BIT, .module = gm, .pName = "main" };
        if (pm) ss[sn++] = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = pm, .pName = "main" };
        VkPipelineVertexInputStateCreateInfo vin = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
        VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = (VkPrimitiveTopology)topo };
        VkPipelineViewportStateCreateInfo vp = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1 };
        VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1.0f,
            .depthClampEnable = st.clip_z != 0, .cullMode = rect ? 0 : (VkCullModeFlags)((st.cull & 1 ? VK_CULL_MODE_FRONT_BIT : 0) | (st.cull & 2 ? VK_CULL_MODE_BACK_BIT : 0)),
            .frontFace = st.cull & 4 ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE };
        VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = one_sample };
        uint32_t c = st.ctl, sc = st.stencil;
        VkStencilOpState f = { stencil_op(sc & 15), stencil_op(sc >> 4 & 15), stencil_op(sc >> 8 & 15), (VkCompareOp)(c >> 8 & 7), 0, 0, 0 }, bk = f;
        if (c >> 7 & 1) bk = (VkStencilOpState){ stencil_op(sc >> 12 & 15), stencil_op(sc >> 16 & 15), stencil_op(sc >> 20 & 15), (VkCompareOp)(c >> 20 & 7), 0, 0, 0 };
        VkPipelineDepthStencilStateCreateInfo dsi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
            .depthTestEnable = c >> 1 & 1, .depthWriteEnable = c >> 2 & 1, .depthCompareOp = (VkCompareOp)(c >> 4 & 7), .stencilTestEnable = c & 1, .front = f, .back = bk };
        static const VkBlendFactor bf[32] = { VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
            VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
            VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, 0, 0, VK_BLEND_FACTOR_CONSTANT_COLOR,
            VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR, 0, 0, 0, 0, VK_BLEND_FACTOR_CONSTANT_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA };
        static const VkBlendOp bo[8] = { VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_MIN, VK_BLEND_OP_MAX, VK_BLEND_OP_REVERSE_SUBTRACT };
        VkPipelineColorBlendAttachmentState at[8];
        memset(at, 0, sizeof at);
        for (uint32_t i = 0; i < st.targets; i++) {
            uint32_t v = st.blend[i], a = v >> 29 & 1 ? v >> 16 : v;
            at[i] = (VkPipelineColorBlendAttachmentState){ (v >> 30 & 1) && pi.rt_type[i] == 1, bf[v & 31], bf[v >> 8 & 31], bo[v >> 5 & 7],
                bf[a & 31], bf[a >> 8 & 31], bo[a >> 5 & 7], st.write_mask >> 4 * i & 15 };
        }
        VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = st.targets, .pAttachments = at };
        VkDynamicState dy[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
            VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK };
        VkPipelineDynamicStateCreateInfo di = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 6, dy };
        VkPipelineRenderingCreateInfo ri = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = st.targets, .pColorAttachmentFormats = st.format,
            .depthAttachmentFormat = ds ? DEPTH_FORMAT : 0, .stencilAttachmentFormat = ds ? DEPTH_FORMAT : 0 };
        VkGraphicsPipelineCreateInfo gi = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = sn, .pStages = ss,
            .pVertexInputState = &vin, .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
            .pDepthStencilState = &dsi, .pColorBlendState = &cb, .pDynamicState = &di, .layout = p->layout };
        t0 = seconds();
        if (vkCreateGraphicsPipelines_(G.dev, VK_NULL_HANDLE, 1, &gi, NULL, &p->pipeline)) { p->pipeline = VK_NULL_HANDLE; complain("pipeline creation failed", ""); }
        report_slow("pipeline", ps_addr, t0);
    }
    if (!p->pipeline) { G.skipped++; return; }

    /* Indices. */
    VkBuffer ib = VK_NULL_HANDLE;
    VkDeviceSize ib_at = 0;
    uint32_t count = dc->count;
    if (dc->indexed || quads) {
        bool wide = R[0x10010] & 1;
        uint32_t quad_n = count / 4, n = quads ? quad_n * 6 : count;
        uint32_t* d = upload(4ull * n, &ib_at);
        uint64_t src = dc->index_addr + (uint64_t)dc->first * (wide ? 4 : 2);
        if (!d || (dc->indexed && !readable(src, (uint64_t)count * (wide ? 4 : 2)))) { G.skipped++; return; }
        static const uint8_t q[6] = { 0, 1, 2, 0, 2, 3 };
        for (uint32_t i = 0; i < n; i++) {
            uint32_t k = quads ? i / 6 * 4 + q[i % 6] : i;
            d[i] = !dc->indexed ? k + dc->first : wide ? ((const uint32_t*)(uintptr_t)src)[k] : ((const uint16_t*)(uintptr_t)src)[k];
        }
        ib = G.upload;
        count = n;
    }
    VkDescriptorSet set = write_set(&b, p->set);
    if (!set) return;

    VkRenderingAttachmentInfo ca[8], da;
    memset(ca, 0, sizeof ca);
    for (uint32_t i = 0; i < st.targets; i++) {
        ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        if (!rt[i]) continue;
        ca[i].imageView = make_view(rt[i], VK_IMAGE_VIEW_TYPE_2D, st.format[i], 0, 1, rt_layer[i], 1, ~0u, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    if (ds) da = (VkRenderingAttachmentInfo){ .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = make_view(ds, VK_IMAGE_VIEW_TYPE_2D, DEPTH_FORMAT, 0, 1, 0, 1, ~0u, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT),
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE };
    begin();
    barrier();
    VkRenderingInfo ri = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = { { 0, 0 }, { ew, eh } }, .layerCount = 1,
        .colorAttachmentCount = st.targets, .pColorAttachments = ca, .pDepthAttachment = ds ? &da : NULL, .pStencilAttachment = ds ? &da : NULL };
    vkCmdBeginRendering_(G.cmd, &ri);
    vkCmdBindPipeline_(G.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pipeline);
    vkCmdBindDescriptorSets_(G.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, 0, 1, &set, 0, NULL);
    float xs = f32(R[0xA10F]), xo = f32(R[0xA110]), ys = f32(R[0xA111]), yo = f32(R[0xA112]), zs = f32(R[0xA113]), zo = f32(R[0xA114]);
    if (!(R[0xA206] & 1) || xs == 0.0f) { xs = xo = (float)ew / 2; ys = yo = (float)eh / 2; }
    if (g_trace) fprintf(stderr, "[vk] draw %llu prim %u count %u viewport %g %g %g %g z %g %g vte %#x clip %#x mode %#x ctl %#x mask %#x extent %ux%u\n",
                         (unsigned long long)G.draws, prim, dc->count, xs, xo, ys, yo, zs, zo, R[0xA206], R[0xA204], R[0xA205], R[0xA200], st.write_mask, ew, eh);
    float z0 = zo, z1 = zo + zs;
    if (vi.gl_clip_space) z0 = zo - zs;
    if (!(z0 >= 0.0f && z0 <= 1.0f)) z0 = 0.0f;
    if (!(z1 >= 0.0f && z1 <= 1.0f)) z1 = 1.0f;
    VkViewport view = { xo - xs, yo - ys, 2 * xs, 2 * ys, z0, z1 };
    VkRect2D sc = { { 0, 0 }, { ew, eh } };
    scissor_min(&sc, R[0xA00C], R[0xA00D]);
    scissor_min(&sc, R[0xA081], R[0xA082]);
    scissor_min(&sc, R[0xA090], R[0xA091]);
    if (R[0xA292] >> 1 & 1) scissor_min(&sc, R[0xA094], R[0xA095]);
    if (g_trace) fprintf(stderr, "[vk]   scissor %d,%d %ux%u first %u+%u inst %u\n", sc.offset.x, sc.offset.y, sc.extent.width, sc.extent.height, dc->first, R[0xA102], dc->instances);
    vkCmdSetViewport_(G.cmd, 0, 1, &view);
    vkCmdSetScissor_(G.cmd, 0, 1, &sc);
    float bc[4] = { f32(R[0xA105]), f32(R[0xA106]), f32(R[0xA107]), f32(R[0xA108]) };
    vkCmdSetBlendConstants_(G.cmd, bc);
    for (uint32_t i = 0; i < 2; i++) {
        uint32_t v = R[0xA10C + i];
        VkStencilFaceFlags face = i ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
        vkCmdSetStencilReference_(G.cmd, face, v & 255);
        vkCmdSetStencilCompareMask_(G.cmd, face, v >> 8 & 255);
        vkCmdSetStencilWriteMask_(G.cmd, face, v >> 16 & 255);
    }
    if (ib) {
        vkCmdBindIndexBuffer_(G.cmd, ib, ib_at, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed_(G.cmd, count, dc->instances, 0, dc->base + (int32_t)R[0xA102], dc->first_instance);
    } else {
        vkCmdDraw_(G.cmd, count, dc->instances, dc->first + R[0xA102], dc->first_instance);
    }
    vkCmdEndRendering_(G.cmd);
    for (uint32_t i = 0; i < 8; i++) if (rt[i]) rt[i]->seq = ++G.seq;
    if (ds && (st.ctl & 5)) ds->seq = ++G.seq;
    for (uint32_t i = 0; i < b.stored_count; i++) b.stored[i]->seq = ++G.seq;
    if (finish() && G.cfg.dump_dir && rt[0]) save_target(R, G.draws);
}

static void dispatch(const uint32_t* R, uint32_t x, uint32_t y, uint32_t z) {
    G.dispatches++;
    forget_freed();
    if (!x || !y || !z) return;
    Wd2GcnInput in = { .stage = WD2_GCN_CS, .code = (R[0x2E0C] | (uint64_t)R[0x2E0D] << 32) << 8, .rsrc2 = R[0x2E13], .read = guest_read };
    if (!in.code) { G.skipped++; return; }
    for (int i = 0; i < 3; i++) { in.threads[i] = R[0x2E07 + i] & 0xFFFF; if (!in.threads[i]) in.threads[i] = 1; }
    memcpy(in.user, &R[0x2E40], sizeof in.user);
    Wd2GcnOutput* o = translate(&in);
    uint64_t h = 0;
    VkShaderModule m = o ? compile(o->glsl, shaderc_glsl_compute_shader, &h) : VK_NULL_HANDLE;
    if (!m) { G.skipped++; return; }
    static Binds b;
    b.n = b.stored_count = 0;
    b.hash = h;
    if (!bind_shader(&b, o, 0, VK_SHADER_STAGE_COMPUTE_BIT)) { G.skipped++; return; }
    Pipe* p = find_pipe(b.hash);
    if (!p) {
        p = new_pipe(b.hash, &b);
        if (!p) return;
        VkComputePipelineCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main" }, .layout = p->layout };
        double t0 = seconds();
        if (vkCreateComputePipelines_(G.dev, VK_NULL_HANDLE, 1, &ci, NULL, &p->pipeline)) { p->pipeline = VK_NULL_HANDLE; complain("compute pipeline creation failed", ""); }
        report_slow("pipeline", in.code, t0);
    }
    if (!p->pipeline) { G.skipped++; return; }
    VkDescriptorSet set = write_set(&b, p->set);
    if (!set) return;
    begin();
    barrier();
    vkCmdBindPipeline_(G.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipeline);
    vkCmdBindDescriptorSets_(G.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->layout, 0, 1, &set, 0, NULL);
    vkCmdDispatch_(G.cmd, x, y, z);
    for (uint32_t i = 0; i < b.stored_count; i++) b.stored[i]->seq = ++G.seq;
    /* Raw buffer writes may have changed the memory of a surface. */
    for (uint32_t r = 0; r < o->res_count; r++)
        if (o->res[r].kind == WD2_RES_BUFFER && o->res[r].written) {
            const uint32_t* d = o->res[r].desc;
            uint64_t a = d[0] | (uint64_t)(d[1] & 0xFFF) << 32, stride = d[1] >> 16 & 0x3FFF, e = a + (uint64_t)d[2] * (stride ? stride : 1);
            for (uint32_t i = 0; i < G.surf_count; i++)
                if (G.surfs[i].addr < e && G.surfs[i].addr + surf_bytes(&G.surfs[i]) > a) G.surfs[i].hash_frame = 0;
        }
    finish();
}

/* ---- packets ------------------------------------------------------------ */
static void skip_draw(const char* what, const char* detail) { G.skipped++; complain(what, detail); }

static bool g_no_draws;
void wd2_vk_draws(bool on) { g_no_draws = !on; }
static void ignore_draw(const uint32_t* R, const Wd2DrawCall* d) { (void)R; (void)d; }
void wd2_vk_packet(int queue, uint32_t op, const uint32_t* p, uint32_t n) {
    static const Wd2GnmSink sink = { draw, dispatch, guest_read, skip_draw }, compute = { ignore_draw, dispatch, guest_read, skip_draw };
    if (G.ready) wd2_gnm_state_packet(g_no_draws ? &compute : &sink, queue, op, p, n);
}

void wd2_vk_next_frame(void) { G.frame++; }

/* ---- pictures ----------------------------------------------------------- */
static uint32_t crc32_of(uint32_t c, const uint8_t* p, size_t n) {
    static uint32_t t[256];
    if (!t[1]) for (uint32_t i = 0; i < 256; i++) { uint32_t v = i; for (int k = 0; k < 8; k++) v = v & 1 ? 0xEDB88320u ^ v >> 1 : v >> 1; t[i] = v; }
    c = ~c;
    while (n--) c = t[(c ^ *p++) & 255] ^ c >> 8;
    return ~c;
}
static void be32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void chunk(FILE* f, const char* name, const uint8_t* d, uint32_t n) {
    uint8_t b[8];
    be32(b, n);
    memcpy(b + 4, name, 4);
    fwrite(b, 1, 8, f);
    if (n) fwrite(d, 1, n, f);
    be32(b, crc32_of(crc32_of(0, (const uint8_t*)name, 4), d, n));
    fwrite(b, 1, 4, f);
}
/* RGB PNG with stored (uncompressed) blocks. */
static bool write_png(const char* path, const uint8_t* rgba, uint32_t w, uint32_t h, bool bgr) {
    size_t row = 1 + 3ull * w, raw = row * h, blocks = raw / 65535 + 1;
    uint8_t *z = malloc(raw + blocks * 5 + 6), *o = z, *line = malloc(raw);
    FILE* f = z && line ? fopen(path, "wb") : NULL;
    if (!f) { free(z); free(line); return false; }
    uint32_t a = 1, b = 0;
    for (uint32_t y = 0; y < h; y++) {
        uint8_t* d = line + y * row;
        *d++ = 0;
        for (uint32_t x = 0; x < w; x++, d += 3) {
            const uint8_t* s = rgba + 4ull * (y * (size_t)w + x);
            d[0] = s[bgr ? 2 : 0]; d[1] = s[1]; d[2] = s[bgr ? 0 : 2];
        }
    }
    for (size_t i = 0; i < raw; i++) { a = (a + line[i]) % 65521; b = (b + a) % 65521; }
    *o++ = 0x78; *o++ = 1;
    for (size_t at = 0; at < raw;) {
        size_t n = raw - at < 65535 ? raw - at : 65535;
        *o++ = at + n == raw; *o++ = (uint8_t)n; *o++ = (uint8_t)(n >> 8); *o++ = (uint8_t)~n; *o++ = (uint8_t)(~n >> 8);
        memcpy(o, line + at, n);
        o += n;
        at += n;
    }
    be32(o, b << 16 | a);
    o += 4;
    uint8_t ih[13] = { 0 };
    be32(ih, w);
    be32(ih + 4, h);
    ih[8] = 8;
    ih[9] = 2;
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    chunk(f, "IHDR", ih, 13);
    chunk(f, "IDAT", z, (uint32_t)(o - z));
    chunk(f, "IEND", NULL, 0);
    bool ok = !ferror(f);
    if (fclose(f)) ok = false;
    free(z);
    free(line);
    return ok;
}

static bool save_surface(Surf* s, const char* path) {
    SurfKey k = { .addr = 1, .w = s->w, .h = s->h, .d = 1, .mips = 1, .layers = 1, .bytes = 4, .format = VK_FORMAT_R8G8B8A8_UNORM };
    if (s->depth) return false;
    Surf* t = surface(&k); /* scratch image, address 1 is never a guest surface */
    if (!t) return false;
    t->hash_frame = ~0ull;
    begin();
    barrier();
    VkImageSubresourceLayers l = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    if (s->bytes == 4 && (s->format == VK_FORMAT_R8G8B8A8_SRGB || s->format == VK_FORMAT_R8G8B8A8_UNORM)) {
        VkImageCopy c = { l, { 0, 0, 0 }, l, { 0, 0, 0 }, { s->w, s->h, 1 } };
        vkCmdCopyImage_(G.cmd, s->image, VK_IMAGE_LAYOUT_GENERAL, t->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    } else {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties_(G.gpu, s->format, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) || !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)) return false;
        VkImageBlit c = { l, { { 0, 0, 0 }, { (int32_t)s->w, (int32_t)s->h, 1 } }, l, { { 0, 0, 0 }, { (int32_t)s->w, (int32_t)s->h, 1 } } };
        vkCmdBlitImage_(G.cmd, s->image, VK_IMAGE_LAYOUT_GENERAL, t->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c, VK_FILTER_NEAREST);
    }
    barrier();
    VkDeviceSize at;
    uint8_t* d = upload(4ull * s->w * s->h, &at);
    if (!d) return false;
    VkBufferImageCopy c = { .bufferOffset = at, .imageSubresource = l, .imageExtent = { s->w, s->h, 1 } };
    vkCmdCopyImageToBuffer_(G.cmd, t->image, VK_IMAGE_LAYOUT_GENERAL, G.upload, 1, &c);
    return finish() && write_png(path, d, s->w, s->h, s->bgr);
}
static Surf* newest_at(uint64_t address) {
    Surf* best = NULL;
    for (uint32_t i = 0; i < G.surf_count; i++)
        if (G.surfs[i].addr == address && !G.surfs[i].depth && (!best || G.surfs[i].seq > best->seq)) best = &G.surfs[i];
    return best;
}
bool wd2_vk_save(uint64_t address, const char* path) {
    Surf* s = G.ready ? newest_at(address) : NULL;
    return s && save_surface(s, path);
}
/* WD2_VK_STATS=DRAW: from that draw on, the range of values in every colour target. */
static void print_stats(const uint32_t* R, uint64_t n) {
    static int64_t from = -1;
    if (from < 0) { const char* e = getenv("WD2_VK_STATS"); from = e ? atoll(e) : INT64_MAX; }
    if ((int64_t)n < from) return;
    for (uint32_t t = 0; t < 8; t++) {
        const uint64_t at_ = (uint64_t)R[0xA318 + 15 * t] << 8;
        Surf* s = at_ && (R[0xA08E] >> 4 * t & 15) ? newest_at(at_) : NULL;
        if (!s) continue;
        const uint32_t f = s->format, half = f == VK_FORMAT_R16_SFLOAT ? 1 : f == VK_FORMAT_R16G16_SFLOAT ? 2 : f == VK_FORMAT_R16G16B16A16_SFLOAT ? 4 : 0;
        const uint32_t c = half ? half : f == VK_FORMAT_R32_SFLOAT ? 1 : s->bytes == 4 ? 4 : 0;
        if (!c) { fprintf(stderr, "[stats] %llu rt%u %llx f%u %ux%u\n", (unsigned long long)n, t, (unsigned long long)at_, f, s->w, s->h); continue; }
        begin();
        barrier();
        VkDeviceSize at;
        const uint8_t* d = upload((uint64_t)s->bytes * s->w * s->h, &at);
        if (!d) return;
        VkBufferImageCopy copy = { .bufferOffset = at, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { s->w, s->h, 1 } };
        vkCmdCopyImageToBuffer_(G.cmd, s->image, VK_IMAGE_LAYOUT_GENERAL, G.upload, 1, &copy);
        if (!finish()) return;
        float lo[4], hi[4];
        double sum[4] = { 0 };
        uint64_t bad[4] = { 0 }, total = (uint64_t)s->w * s->h;
        for (uint32_t i = 0; i < 4; i++) { lo[i] = 1e38f; hi[i] = -1e38f; }
        for (uint64_t i = 0; i < total; i++) for (uint32_t k = 0; k < c; k++) {
            float v;
            if (half) { _Float16 h; memcpy(&h, d + i * s->bytes + 2 * k, 2); v = (float)h; }
            else if (f == VK_FORMAT_R32_SFLOAT) memcpy(&v, d + 4 * i, 4);
            else v = d[4 * i + k] / 255.0f;
            if (v - v != 0) { bad[k]++; continue; }
            if (v < lo[k]) lo[k] = v;
            if (v > hi[k]) hi[k] = v;
            sum[k] += v;
        }
        fprintf(stderr, "[stats] %llu rt%u %llx f%u %ux%u", (unsigned long long)n, t, (unsigned long long)at_, f, s->w, s->h);
        for (uint32_t k = 0; k < c; k++) fprintf(stderr, " | %.4g..%.4g avg %.4g nan %llu", lo[k], hi[k], sum[k] / (double)total, (unsigned long long)bad[k]);
        fprintf(stderr, "\n");
    }
}
static void save_target(const uint32_t* R, uint64_t n) {
    char path[600];
    print_stats(R, n);
    Surf* s = newest_at((uint64_t)R[0xA318] << 8);
    if (!s) return;
    snprintf(path, sizeof path, "%s/draw%03llu_%llx_f%d.png", G.cfg.dump_dir, (unsigned long long)n, (unsigned long long)s->addr, s->format);
    save_surface(s, path);
}

void wd2_vk_dump(FILE* out) {
    fprintf(out, "[vk] draws=%llu dispatches=%llu skipped=%llu errors=%llu surfaces=%u shaders=%u pipelines=%u uploads=%llu copies=%llu areas=%u\n",
            (unsigned long long)G.draws, (unsigned long long)G.dispatches, (unsigned long long)G.skipped, (unsigned long long)G.errors,
            G.surf_count, G.shader_count, G.pipe_count, (unsigned long long)G.uploads, (unsigned long long)G.copies, G.area_count);
}

/* ---- set-up ------------------------------------------------------------- */
static VKAPI_ATTR VkBool32 VKAPI_CALL on_message(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                                 const VkDebugUtilsMessengerCallbackDataEXT* d, void* u) {
    (void)sev; (void)type; (void)u;
    static struct { int32_t id; int n; } seen[64];
    for (int i = 0; i < 64; i++) {
        if (seen[i].n && seen[i].id != d->messageIdNumber) continue;
        seen[i].id = d->messageIdNumber;
        if (seen[i].n++ < 1) fprintf(stderr, "[vk] validation: %.700s\n", d->pMessage);
        break;
    }
    return VK_FALSE;
}

static bool load_shaderc(void) {
    const char* sdk = getenv("VULKAN_SDK");
    char path[600];
    void* h = NULL;
    if (sdk) { snprintf(path, sizeof path, "%s/Bin/shaderc_shared.dll", sdk); h = dlopen(path, RTLD_NOW); }
    if (!h) h = dlopen("shaderc_shared.dll", RTLD_NOW);
    if (!h) { fprintf(stderr, "[vk] shaderc_shared.dll not found (set VULKAN_SDK)\n"); return false; }
#define L(v, n) if (!(*(void**)&v = dlsym(h, n))) { fprintf(stderr, "[vk] shaderc: no %s\n", n); return false; }
    L(sc_init, "shaderc_compiler_initialize") L(sc_opts, "shaderc_compile_options_initialize")
    L(sc_opt_level, "shaderc_compile_options_set_optimization_level") L(sc_opt_env, "shaderc_compile_options_set_target_env")
    L(sc_compile, "shaderc_compile_into_spv") L(sc_status, "shaderc_result_get_compilation_status")
    L(sc_error, "shaderc_result_get_error_message") L(sc_bytes, "shaderc_result_get_bytes")
    L(sc_length, "shaderc_result_get_length") L(sc_release, "shaderc_result_release")
#undef L
    G.compiler = sc_init();
    G.options = sc_opts();
    sc_opt_level(G.options, shaderc_optimization_level_zero);
    sc_opt_env(G.options, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
    return G.compiler && G.options;
}

bool wd2_vk_init(const Wd2VkConfig* config) {
    G.cfg = *config;
    g_trace = getenv("WD2_VK_TRACE") != NULL;
    if (!load_shaderc()) return false;
    void* h = dlopen("vulkan-1.dll", RTLD_NOW);
    PFN_vkGetInstanceProcAddr get = h ? (PFN_vkGetInstanceProcAddr)dlsym(h, "vkGetInstanceProcAddr") : NULL;
    if (!get) { fprintf(stderr, "[vk] no Vulkan loader\n"); return false; }
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)get(NULL, "vkCreateInstance");
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3 };
    const char *layer = "VK_LAYER_KHRONOS_validation", *iext = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    VkInstanceCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
        .enabledLayerCount = config->validate, .ppEnabledLayerNames = &layer, .enabledExtensionCount = config->validate, .ppEnabledExtensionNames = &iext };
    VkResult r = create(&ii, NULL, &G.instance);
    if (r) { fprintf(stderr, "[vk] vkCreateInstance: %d\n", r); return false; }
#define X(f) f##_ = (PFN_##f)get(G.instance, #f);
    VK_FUNCS(X)
#undef X
    if (config->validate && vkCreateDebugUtilsMessengerEXT_) {
        VkDebugUtilsMessengerCreateInfoEXT mi = { .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT, .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT, .pfnUserCallback = on_message };
        VkDebugUtilsMessengerEXT m;
        vkCreateDebugUtilsMessengerEXT_(G.instance, &mi, NULL, &m);
    }
    uint32_t n = 1;
    vkEnumeratePhysicalDevices_(G.instance, &n, &G.gpu);
    if (!n) { fprintf(stderr, "[vk] no GPU\n"); return false; }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties_(G.gpu, &props);
    vkGetPhysicalDeviceMemoryProperties_(G.gpu, &G.mem);
    VkQueueFamilyProperties fam[16];
    uint32_t fn = 16, family = 0;
    vkGetPhysicalDeviceQueueFamilyProperties_(G.gpu, &fn, fam);
    while (family < fn && (fam[family].queueFlags & 3) != 3) family++;
    if (family == fn) return false;

    VkPhysicalDeviceRobustness2FeaturesEXT have_rb = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT };
    VkPhysicalDeviceVulkan13Features have13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &have_rb };
    VkPhysicalDeviceFeatures2 have = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &have13 };
    vkGetPhysicalDeviceFeatures2_(G.gpu, &have);
    if (!have13.dynamicRendering || !have_rb.nullDescriptor || !have.features.geometryShader || !have.features.shaderStorageImageWriteWithoutFormat) {
        fprintf(stderr, "[vk] %s lacks a required feature\n", props.deviceName);
        return false;
    }
    VkPhysicalDeviceRobustness2FeaturesEXT rb = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT,
        .robustBufferAccess2 = have_rb.robustBufferAccess2, .robustImageAccess2 = have_rb.robustImageAccess2, .nullDescriptor = VK_TRUE };
    VkPhysicalDeviceVulkan13Features f13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &rb, .dynamicRendering = VK_TRUE,
        .maintenance4 = have13.maintenance4, .shaderDemoteToHelperInvocation = have13.shaderDemoteToHelperInvocation };
    VkPhysicalDeviceVulkan12Features f12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13, .samplerMirrorClampToEdge = VK_TRUE };
    VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12, .features = {
        .robustBufferAccess = VK_TRUE, .independentBlend = VK_TRUE, .geometryShader = VK_TRUE, .depthClamp = have.features.depthClamp,
        .samplerAnisotropy = have.features.samplerAnisotropy, .textureCompressionBC = have.features.textureCompressionBC,
        .vertexPipelineStoresAndAtomics = have.features.vertexPipelineStoresAndAtomics, .fragmentStoresAndAtomics = have.features.fragmentStoresAndAtomics,
        .shaderImageGatherExtended = have.features.shaderImageGatherExtended, .shaderStorageImageWriteWithoutFormat = VK_TRUE,
        .shaderStorageImageReadWithoutFormat = have.features.shaderStorageImageReadWithoutFormat } };
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &prio };
    const char* ext[] = { VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME };
    VkDeviceCreateInfo di = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f2, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi,
        .enabledExtensionCount = 2, .ppEnabledExtensionNames = ext };
    r = vkCreateDevice_(G.gpu, &di, NULL, &G.dev);
    if (r) { fprintf(stderr, "[vk] vkCreateDevice: %d\n", r); return false; }
    vkGetDeviceQueue_(G.dev, family, 0, &G.queue);
    VkCommandPoolCreateInfo pi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family };
    vkCreateCommandPool_(G.dev, &pi, NULL, &G.pool);
    VkCommandBufferAllocateInfo ca = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, G.pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    vkAllocateCommandBuffers_(G.dev, &ca, &G.cmd);
    VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    vkCreateFence_(G.dev, &fi, NULL, &G.fence);
    VkDescriptorPoolSize ps[] = { { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 512 }, { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 512 },
                                  { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 256 }, { VK_DESCRIPTOR_TYPE_SAMPLER, 512 } };
    VkDescriptorPoolCreateInfo dp = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 8, 4, ps };
    vkCreateDescriptorPool_(G.dev, &dp, NULL, &G.descs);
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = UPLOAD_BYTES,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    vkCreateBuffer_(G.dev, &bi, NULL, &G.upload);
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements_(G.dev, G.upload, &mr);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
        memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT) };
    VkDeviceMemory um;
    if (vkAllocateMemory_(G.dev, &ai, NULL, &um) || vkBindBufferMemory_(G.dev, G.upload, um, 0) ||
        vkMapMemory_(G.dev, um, 0, VK_WHOLE_SIZE, 0, (void**)&G.upload_ptr)) return false;
    fprintf(stderr, "[vk] %s, Vulkan %u.%u\n", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion));
    G.ready = true;
    return true;
}
