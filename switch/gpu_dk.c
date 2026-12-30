#include "gpu_dk.h"
#include "gnm_state.h"
#include "wd2_gcn.h"
#include "wd2_tile.h"

#include <deko3d.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <sys/stat.h>

typedef struct Area { uint64_t start, end; DkMemBlock mem; DkGpuAddr gpu; } Area;
/* GPU copy of an image in guest memory. */
typedef struct Surf {
    uint64_t addr, hash, hash_frame, seq, used_frame;
    uint32_t w, h, d, mips, layers, bytes, skip; /* skip: top levels left out (texture quality) */
    bool bc, depth, stencil, display, bgr;
    DkImageFormat format;
    Wd2TileLevel level[16];
    DkImage image;
    DkMemBlock mem;
} Surf;
typedef struct Shader { uint64_t hash; DkShader shader; bool bad; } Shader;
typedef struct Range { uint64_t start, end; } Range;

enum {
    MAX_AREAS = 1024, MAX_SURFS = 4096, SHADER_SLOTS = 1 << 14, MAX_RANGES = 256, MAX_SAMPLERS = 1024, MAX_IMAGES = 8192,
    UPLOAD_BYTES = 64 << 20, COMMAND_BYTES = 8 << 20, CODE_BYTES = 4 << 20, MAX_OPS = 256, SCREENS = 3
};

static struct {
    Wd2DkConfig cfg;
    DkDevice dev;
    DkQueue queue;
    DkCmdBuf cmd;
    DkMemBlock cmd_mem, upload_mem, desc_mem, code_mem;
    uint8_t *upload_ptr, *code_ptr;
    DkGpuAddr upload_gpu;
    uint32_t upload_at, code_at, image_at, ops;
    DkImageDescriptor* images;     /* refilled in every batch; 0 and 1 are empty 2D and 3D images */
    DkSamplerDescriptor* samplers;
    uint32_t sampler_key[MAX_SAMPLERS][4], sampler_count;
    Area areas[MAX_AREAS];
    uint32_t area_count;
    Surf* surfs[MAX_SURFS];
    uint32_t surf_count;
    Shader* shaders[SHADER_SLOTS];
    uint32_t shader_count, missing;
    Range written[MAX_RANGES], flushed[MAX_RANGES];
    uint32_t written_count, flushed_count;
    Range known; /* readable memory, until something is released */
    Surf empty2, empty3;
    DkShader present[2];
    DkSwapchain chain;
    DkImage screen[SCREENS];
    uint32_t screen_w, screen_h, screen_last;
    uint64_t seq, frame, last_target, image_bytes;
    uint64_t draws, dispatches, skipped, errors, uploads, copies, batches, shown;
    uint64_t t_translate, t_wait, t_hash, t_flush, t_packet; /* ticks */
    RMutex lock; /* the renderer queries the VM while it holds this */
    bool recording, ready;
} G;

extern const uint8_t wd2_present_vert[], wd2_present_vert_end[], wd2_present_frag[], wd2_present_frag_end[];

static void complain(const char* what, const char* detail) {
    if (G.errors++ < 60) fprintf(stderr, "[dk] %s: %s\n", what, detail);
}
static uint64_t hash_bytes(const void* p, size_t n, uint64_t h) {
    const uint8_t* b = (const uint8_t*)p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t v; memcpy(&v, b, 8); h = (h ^ v) * 0x9E3779B97F4A7C15ull; h ^= h >> 32; }
    for (; n; n--, b++) h = (h ^ *b) * 0x100000001B3ull;
    return h;
}
static void* host(uint64_t a) { return G.cfg.host ? G.cfg.host(a) : (void*)(uintptr_t)a; }

/* ---- commands ----------------------------------------------------------- */

static DkMemBlock new_block(uint64_t size, uint32_t flags, void* storage) {
    DkMemBlockMaker m;
    dkMemBlockMakerDefaults(&m, G.dev, (uint32_t)((size + DK_MEMBLOCK_ALIGNMENT - 1) & ~(uint64_t)(DK_MEMBLOCK_ALIGNMENT - 1)));
    m.flags = flags;
    m.storage = storage;
    return dkMemBlockCreate(&m);
}
static void barrier(void) {
    dkCmdBufBarrier(G.cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Shader | DkInvalidateFlags_L2Cache);
}
static void begin(void) {
    if (G.recording) return;
    G.recording = true;
    dkCmdBufBarrier(G.cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Shader | DkInvalidateFlags_Descriptors | DkInvalidateFlags_L2Cache);
    const DkGpuAddr d = dkMemBlockGetGpuAddr(G.desc_mem);
    dkCmdBufBindImageDescriptorSet(G.cmd, d, MAX_IMAGES);
    dkCmdBufBindSamplerDescriptorSet(G.cmd, d + MAX_IMAGES * sizeof(DkImageDescriptor), MAX_SAMPLERS);
}
/* Runs what was recorded and waits for it. */
static bool finish(void) {
    if (!G.recording) return G.ready;
    barrier();
    dkQueueSubmitCommands(G.queue, dkCmdBufFinishList(G.cmd));
    const uint64_t t0 = armGetSystemTick();
    dkQueueWaitIdle(G.queue);
    G.t_wait += armGetSystemTick() - t0;
    G.recording = false;
    G.batches++;
    if (dkQueueIsInErrorState(G.queue)) {
        complain("GPU failure", "rendering stopped");
        G.ready = false;
        return false;
    }
    dkCmdBufClear(G.cmd);
    /* Drop stale lines of what the GPU wrote. The ranges were clean before. */
    for (uint32_t i = 0; i < G.written_count; i++) armDCacheFlush(host(G.written[i].start), G.written[i].end - G.written[i].start);
    G.upload_at = G.written_count = G.flushed_count = G.ops = 0;
    G.image_at = 2;
    return true;
}
/* Room in the upload buffer; runs pending work when it is full. */
static void* upload(uint64_t n, DkGpuAddr* at) {
    if (n > UPLOAD_BYTES) return NULL;
    G.upload_at = (G.upload_at + 255) & ~255u;
    if (G.upload_at + n > UPLOAD_BYTES) { finish(); G.upload_at = 0; }
    begin();
    *at = G.upload_gpu + G.upload_at;
    void* p = G.upload_ptr + G.upload_at;
    G.upload_at += (uint32_t)n;
    return p;
}
/* Starts an operation; what it uploads must fit next to it in one batch. */
static void begin_op(void) {
    if (G.ops++ >= MAX_OPS || G.image_at > MAX_IMAGES - 128 || G.upload_at > UPLOAD_BYTES - (4u << 20)) finish();
}

/* ---- guest memory ------------------------------------------------------- */

static bool readable(uint64_t a, uint64_t n) {
    uint64_t lo, hi;
    if (a >= G.known.start && a + n <= G.known.end) return true;
    while (n) {
        if (!G.cfg.next_area(a, &lo, &hi) || lo > a) return false;
        if (hi - a >= n) { G.known = (Range){ lo, hi }; return true; }
        n -= hi - a;
        a = hi;
    }
    return true;
}
/* Waits for pending shaders that write to this range. */
static void settle(uint64_t a, uint64_t n) {
    for (uint32_t i = 0; i < G.written_count; i++)
        if (G.written[i].start < a + n && G.written[i].end > a) { finish(); return; }
}
void wd2_dk_hold(void) { rmutexLock(&G.lock); }
void wd2_dk_resume(void) { rmutexUnlock(&G.lock); }
void wd2_dk_sync(void) {
    rmutexLock(&G.lock);
    if (G.recording) finish();
    rmutexUnlock(&G.lock);
}
static bool guest_read(uint64_t a, void* dst, uint32_t n) {
    if (!a || !readable(a, n)) return false;
    settle(a, n);
    memcpy(dst, host(a), n);
    return true;
}
static void guest_write32(uint64_t a, uint32_t v) {
    settle(a, 4);
    *(volatile uint32_t*)host(a) = v;
    armDCacheFlush(host(a), 4);
}

/* Memory block over the guest area holding `a`. */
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
    DkMemBlock m = new_block(hi - lo, DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached, host(lo));
    if (!m) {
        char t[64];
        snprintf(t, sizeof t, "%#llx+%#llx", (unsigned long long)lo, (unsigned long long)(hi - lo));
        complain("guest memory import failed", t);
        return NULL;
    }
    Area* e = &G.areas[G.area_count++];
    *e = (Area){ lo, hi, m, dkMemBlockGetGpuAddr(m) };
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
void wd2_dk_release(uint64_t lo, uint64_t hi) {
    if (!G.dev) return;
    rmutexLock(&G.lock);
    G.known = (Range){ 0, 0 };
    for (uint32_t i = 0; i < G.area_count;) {
        Area* e = &G.areas[i];
        if (e->end <= lo || e->start >= hi) { i++; continue; }
        finish();
        dkMemBlockDestroy(e->mem);
        *e = G.areas[--G.area_count];
    }
    rmutexUnlock(&G.lock);
}

/* GPU address of guest memory; *n is cut to what is mapped. 0 on failure. */
static DkGpuAddr gpu_range(uint64_t a, uint64_t* n, bool written) {
    Area* m = a && *n ? area_for(a, *n) : NULL;
    if (!m) return 0;
    if (*n > m->end - a) *n = m->end - a;
    const uint64_t e = a + *n;
    uint32_t i = 0;
    while (i < G.flushed_count && !(G.flushed[i].start <= a && G.flushed[i].end >= e)) i++;
    if (i == G.flushed_count) {
        if (i == MAX_RANGES) { finish(); i = 0; }
        const uint64_t t0 = armGetSystemTick();
        armDCacheFlush(host(a), *n);
        G.t_flush += armGetSystemTick() - t0;
        G.flushed[i] = (Range){ a, e };
        G.flushed_count = i + 1;
    }
    if (written) {
        if (G.written_count == MAX_RANGES) finish();
        G.written[G.written_count++] = (Range){ a, e };
    }
    return m->gpu + (a - m->start);
}

/* ---- surfaces ----------------------------------------------------------- */

/* Data format and number type of image descriptors and colour targets. */
static DkImageFormat image_format(uint32_t d, uint32_t n) {
    enum { UN, SN, US, SS, UI, SI, SRGB6, FL, X8, SRGB };
#define PICK(p) (n == UI ? DkImageFormat_##p##_Uint : n == SI ? DkImageFormat_##p##_Sint : n == SN ? DkImageFormat_##p##_Snorm : DkImageFormat_##p##_Unorm)
#define PICK32(p) (n == UI ? DkImageFormat_##p##_Uint : n == SI ? DkImageFormat_##p##_Sint : DkImageFormat_##p##_Float)
    if (n == SRGB6) n = SRGB;
    switch (d) {
    case 1: return PICK(R8);
    case 2: return n == FL ? DkImageFormat_R16_Float : PICK(R16);
    case 3: return PICK(RG8);
    case 4: return PICK32(R32);
    case 5: return n == FL ? DkImageFormat_RG16_Float : PICK(RG16);
    case 6: case 7: return DkImageFormat_RG11B10_Float;
    case 8: case 9: return n == UI ? DkImageFormat_RGB10A2_Uint : DkImageFormat_RGB10A2_Unorm;
    case 10: return n == SRGB ? DkImageFormat_RGBA8_Unorm_sRGB : PICK(RGBA8);
    case 11: return PICK32(RG32);
    case 12: return n == FL ? DkImageFormat_RGBA16_Float : PICK(RGBA16);
    case 14: return PICK32(RGBA32);
    case 16: return DkImageFormat_RGB565_Unorm;
    case 17: return DkImageFormat_RGB5A1_Unorm;
    case 34: return DkImageFormat_E5BGR9_Float;
    case 35: return n == SRGB ? DkImageFormat_RGBA_BC1_sRGB : DkImageFormat_RGBA_BC1;
    case 36: return n == SRGB ? DkImageFormat_RGBA_BC2_sRGB : DkImageFormat_RGBA_BC2;
    case 37: return n == SRGB ? DkImageFormat_RGBA_BC3_sRGB : DkImageFormat_RGBA_BC3;
    case 38: return n == SN ? DkImageFormat_R_BC4_Snorm : DkImageFormat_R_BC4_Unorm;
    case 39: return n == SN ? DkImageFormat_RG_BC5_Snorm : DkImageFormat_RG_BC5_Unorm;
    case 40: return n == SN || n == FL ? DkImageFormat_RGBA_BC6H_SF16_Float : DkImageFormat_RGBA_BC6H_UF16_Float;
    case 41: return n == SRGB ? DkImageFormat_RGBA_BC7_Unorm_sRGB : DkImageFormat_RGBA_BC7_Unorm;
    default: return DkImageFormat_None;
    }
#undef PICK
#undef PICK32
}
static uint32_t format_bytes(uint32_t d) {
    static const uint8_t b[] = { 0, 1, 2, 2, 4, 4, 4, 4, 4, 4, 4, 8, 8, 12, 16, 0, 2, 2, 2, 2, 4 };
    if (d < sizeof b) return b[d];
    if (d == 34) return 4;
    if (d == 35 || d == 38) return 8;
    return d >= 36 && d <= 41 ? 16 : 0;
}

static uint64_t surf_bytes(const Surf* s) {
    const Wd2TileLevel* l = &s->level[s->mips - 1];
    return l->offset + l->layer_bytes * s->layers * s->d;
}
/* Hash of samples spread over the guest memory of a surface. */
static uint64_t surf_hash(const Surf* s) {
    uint64_t n = surf_bytes(s), h = n, step = n / 65536 / 64 * 64;
    if (!s->addr || !readable(s->addr, n)) return 0;
    settle(s->addr, n);
    if (step < 64) step = 64;
    const uint8_t* p = host(s->addr);
    for (uint64_t o = 0; o + 64 <= n; o += step) h = hash_bytes(p + o, 64, h);
    return h;
}

/* View of level m of the guest image, one layer or slice. */
static DkImageRect slice(const Surf* s, uint32_t m, uint32_t z, DkImageView* v) {
    dkImageViewDefaults(v, &s->image);
    v->mipLevelOffset = (uint8_t)(m - s->skip);
    v->mipLevelCount = 1;
    if (s->d == 1) {
        v->type = DkImageType_2D;
        v->layerOffset = (uint16_t)z;
        v->layerCount = 1;
    }
    return (DkImageRect){ 0, 0, s->d > 1 ? z : 0, s->w >> m ? s->w >> m : 1, s->h >> m ? s->h >> m : 1, 1 };
}

static void copy_from_memory(Surf* s) {
    if (s->depth) return; /* depth always comes from the GPU */
    for (uint32_t m = s->skip; m < s->mips; m++) {
        const Wd2TileLevel* l = &s->level[m];
        uint32_t depth = s->d >> m ? s->d >> m : 1, slices = s->layers * depth;
        uint64_t one = (uint64_t)l->w * s->bytes * l->h;
        for (uint32_t z = 0; z < slices; z++) {
            DkGpuAddr at;
            uint8_t* dst = upload(one, &at);
            if (!dst) { complain("texture too large", ""); return; }
            wd2_tile_read(l, s->bytes, s->display, z, host(s->addr + l->offset + l->layer_bytes * z), dst);
            DkImageView v;
            DkImageRect r = slice(s, m, z, &v);
            DkCopyBuf c = { at, 0, 0 };
            dkCmdBufCopyBufferToImage(G.cmd, &c, &v, &r, 0);
        }
    }
    barrier();
    G.uploads++;
}

/* Copies level 0 of `o` into level `m` of `s`. */
static void copy_surface(Surf* s, uint32_t m, Surf* o) {
    if (m < s->skip || o->skip) return;
    if (s->stencil != o->stencil) { complain("copy between depth formats", "not supported"); return; }
    uint32_t w = s->w >> m ? s->w >> m : 1, h = s->h >> m ? s->h >> m : 1;
    if (o->w < w) w = o->w;
    if (o->h < h) h = o->h;
    uint32_t layers = s->layers < o->layers ? s->layers : o->layers, d = s->d < o->d ? s->d : o->d;
    begin();
    barrier();
    for (uint32_t z = 0; z < (d > 1 ? d : layers); z++) {
        DkImageView a, b;
        DkImageRect ra = slice(o, 0, z, &a), rb = slice(s, m, z, &b);
        ra.width = rb.width = w;
        ra.height = rb.height = h;
        if (s->depth == o->depth) {
            a.format = b.format;
            dkCmdBufCopyImage(G.cmd, &a, &ra, &b, &rb, 0);
        } else {
            DkCopyBuf c = { 0, 0, 0 };
            if (!upload((uint64_t)w * h * s->bytes, &c.addr)) return;
            dkCmdBufCopyImageToBuffer(G.cmd, &a, &ra, &c, 0);
            barrier();
            dkCmdBufCopyBufferToImage(G.cmd, &c, &b, &rb, 0);
        }
    }
    barrier();
    G.copies++;
}

/* Brings a surface up to date with guest memory and with newer surfaces that
 * alias its levels. */
static void refresh(Surf* s) {
    if (s->hash_frame != G.frame + 1) {
        s->hash_frame = G.frame + 1;
        const uint64_t t0 = armGetSystemTick();
        uint64_t h = s->depth ? 0 : surf_hash(s);
        G.t_hash += armGetSystemTick() - t0;
        if (h && h != s->hash) {
            s->hash = h;
            copy_from_memory(s);
            s->seq = ++G.seq;
        }
    }
    if (s->bc) return;
    uint64_t newest = s->seq;
    for (uint32_t m = 0; m < s->mips; m++) {
        Surf* best = NULL;
        for (uint32_t i = 0; i < G.surf_count; i++) {
            Surf* o = G.surfs[i];
            if (o->seq > s->seq && o != s && o->addr == s->addr + s->level[m].offset && o->bytes == s->bytes && !o->bc && (!best || o->seq > best->seq))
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
    bool bc, depth, stencil;
    DkImageFormat format;
} SurfKey;
static bool create_image(Surf* s) {
    DkImageLayoutMaker lm;
    dkImageLayoutMakerDefaults(&lm, G.dev);
    lm.type = s->d > 1 ? DkImageType_3D : s->layers > 1 ? DkImageType_2DArray : DkImageType_2D;
    /* sRGB images allow no storage access, so sRGB is only used in views. */
    lm.format = s->format == DkImageFormat_RGBA8_Unorm_sRGB ? DkImageFormat_RGBA8_Unorm : s->format;
    lm.flags = s->d > 1 ? 0 : DkImageFlags_Usage2DEngine;
    if (s->depth) lm.flags = DkImageFlags_UsageRender;
    else if (s->format == DkImageFormat_RGB565_Unorm || s->format == DkImageFormat_RGB5A1_Unorm) lm.flags |= DkImageFlags_UsageRender;
    else if (!s->bc && s->format != DkImageFormat_E5BGR9_Float) lm.flags |= DkImageFlags_UsageRender | DkImageFlags_UsageLoadStore;
    lm.dimensions[0] = s->w >> s->skip;
    lm.dimensions[1] = s->h >> s->skip;
    lm.dimensions[2] = s->d > 1 ? s->d : s->layers;
    lm.mipLevels = s->mips - s->skip;
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &lm);
    uint64_t size = dkImageLayoutGetSize(&layout);
    s->mem = new_block(size, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image | DkMemBlockFlags_ZeroFillInit, NULL);
    if (!s->mem) return false;
    G.image_bytes += size;
    dkImageInitialize(&s->image, &layout, s->mem, 0);
    return true;
}
static Surf* surface(const SurfKey* k) {
    for (uint32_t i = 0; i < G.surf_count; i++) {
        Surf* s = G.surfs[i];
        if (s->addr == k->addr && s->w == k->w && s->h == k->h && s->d == k->d && s->mips == k->mips && s->layers == k->layers &&
            s->bytes == k->bytes && s->bc == k->bc && s->depth == k->depth && (s->stencil || !k->stencil) && (!k->bc || s->format == k->format)) {
            s->used_frame = G.frame;
            return s;
        }
    }
    if (G.surf_count == MAX_SURFS || !k->w || !k->h || k->w > 16384 || k->h > 16384) return NULL;
    Surf* s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->addr = k->addr; s->w = k->w; s->h = k->h; s->d = k->d; s->mips = k->mips; s->layers = k->layers;
    s->bytes = k->bytes; s->bc = k->bc; s->depth = k->depth; s->stencil = k->stencil; s->format = k->format;
    s->used_frame = G.frame;
    /* Texture quality: leave out levels above the limit. */
    static const uint32_t limit[] = { 512, 1024, 16384 };
    if (k->bc && k->d == 1)
        while (s->skip + 1 < k->mips && (k->w >> s->skip > limit[G.cfg.settings.textures] || k->h >> s->skip > limit[G.cfg.settings.textures])) s->skip++;
    Wd2Tile tile = wd2_tile_mode(k->tile_index, &s->display);
    uint32_t div = k->bc ? 4 : 1;
    wd2_tile_levels((k->w + div - 1) / div, (k->h + div - 1) / div, k->pitch / div, k->layers * k->d, k->mips, k->bytes, tile, s->level);
    if (!create_image(s)) {
        complain("out of video memory", "");
        free(s);
        return NULL;
    }
    return G.surfs[G.surf_count++] = s;
}

static uint32_t new_image(const DkImageView* v, bool storage) {
    if (G.image_at == MAX_IMAGES) return 0;
    begin();
    dkImageDescriptorInitialize(&G.images[G.image_at], v, storage, false);
    return G.image_at++;
}

/* Surface behind an image descriptor. */
static Surf* image_surface(const uint32_t* t, DkImageFormat* fmt) {
    uint32_t type = t[3] >> 28, d = t[1] >> 20 & 63, n = t[1] >> 26 & 15, tile = t[3] >> 20 & 31;
    if (type < 8) return NULL;
    SurfKey k = { .addr = (t[0] | (uint64_t)(t[1] & 0xFF) << 32) << 8, .w = (t[2] & 0x3FFF) + 1, .h = (t[2] >> 14 & 0x3FFF) + 1,
                  .d = 1, .mips = 1, .layers = 1, .pitch = (t[4] >> 13 & 0x3FFF) + 1, .tile_index = tile };
    *fmt = image_format(d, n);
    k.format = *fmt;
    k.bytes = format_bytes(d);
    k.bc = d >= 35 && d <= 41;
    if (*fmt == DkImageFormat_None || !k.bytes || !k.addr) {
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
            Surf* s = G.surfs[i];
            if (!s->depth || s->addr != k.addr || s->w != k.w || s->h != k.h) continue;
            bool newer = false;
            for (uint32_t j = 0; j < G.surf_count; j++)
                if (j != i && G.surfs[j]->addr == k.addr && G.surfs[j]->seq > s->seq) newer = true;
            if (!newer) return s;
        }
    Surf* s = surface(&k);
    if (s) refresh(s);
    return s;
}

static uint32_t sampler(const uint32_t* d) {
    for (uint32_t i = 1; i < G.sampler_count; i++) if (!memcmp(G.sampler_key[i], d, 16)) return i;
    if (G.sampler_count == MAX_SAMPLERS) return 0;
    static const uint8_t wrap[8] = { DkWrapMode_Repeat, DkWrapMode_MirroredRepeat, DkWrapMode_ClampToEdge, DkWrapMode_MirrorClampToEdge,
        DkWrapMode_Clamp, DkWrapMode_MirrorClamp, DkWrapMode_ClampToBorder, DkWrapMode_MirrorClampToBorder };
    uint32_t mag = d[2] >> 20 & 3, min = d[2] >> 22 & 3, mip = d[2] >> 26 & 3, an = d[0] >> 9 & 7;
    DkSampler s;
    dkSamplerDefaults(&s);
    s.magFilter = mag & 1 ? DkFilter_Linear : DkFilter_Nearest;
    s.minFilter = min & 1 ? DkFilter_Linear : DkFilter_Nearest;
    s.mipFilter = !mip ? DkMipFilter_None : mip == 2 ? DkMipFilter_Linear : DkMipFilter_Nearest;
    for (int i = 0; i < 3; i++) s.wrapMode[i] = (DkWrapMode)wrap[d[0] >> 3 * i & 7];
    s.lodBias = (float)((int32_t)(d[2] << 18) >> 18) / 256.0f;
    s.lodClampMin = (float)(d[1] & 0xFFF) / 256.0f;
    s.lodClampMax = (float)(d[1] >> 12 & 0xFFF) / 256.0f;
    if (s.lodClampMax < s.lodClampMin) s.lodClampMax = s.lodClampMin;
    if (min >= 2 && an) {
        uint32_t a = 1u << (an > 4 ? 4 : an);
        s.maxAnisotropy = (float)(a < G.cfg.settings.anisotropy ? a : G.cfg.settings.anisotropy);
    }
    uint32_t border = d[3] >> 30;
    for (int i = 0; i < 4; i++) s.borderColor[i].value_f = border == 2 || (border == 1 && i == 3) ? 1.0f : 0.0f;
    begin();
    memcpy(G.sampler_key[G.sampler_count], d, 16);
    dkSamplerDescriptorInitialize(&G.samplers[G.sampler_count], &s);
    dkCmdBufBarrier(G.cmd, DkBarrier_None, DkInvalidateFlags_Descriptors);
    return G.sampler_count++;
}

/* ---- shaders and descriptors -------------------------------------------- */

/* Uploads a compiled shader. */
static bool load_code(DkShader* out, const void* data, uint32_t n) {
    if (n > CODE_BYTES - DK_SHADER_CODE_UNUSABLE_SIZE) return false;
    if (!G.code_mem || G.code_at + n > CODE_BYTES - DK_SHADER_CODE_UNUSABLE_SIZE) { /* full blocks stay in use */
        G.code_mem = new_block(CODE_BYTES, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code, NULL);
        if (!G.code_mem) return false;
        G.code_ptr = dkMemBlockGetCpuAddr(G.code_mem);
        G.code_at = 0;
    }
    memcpy(G.code_ptr + G.code_at, data, n);
    DkShaderMaker m;
    dkShaderMakerDefaults(&m, G.code_mem, G.code_at);
    dkShaderInitialize(out, &m);
    G.code_at += (n + DK_SHADER_CODE_ALIGNMENT - 1) & ~(DK_SHADER_CODE_ALIGNMENT - 1u);
    return dkShaderIsValid(out);
}
static const DkShader* compiled(const char* text, uint64_t h, uint32_t kind) {
    static const char* const ext[] = { "frag", "vert", "comp", "geom" };
    if (!text) return NULL;
    uint32_t i = (uint32_t)h & (SHADER_SLOTS - 1);
    while (G.shaders[i] && G.shaders[i]->hash != h) i = (i + 1) & (SHADER_SLOTS - 1);
    if (G.shaders[i]) return G.shaders[i]->bad ? NULL : &G.shaders[i]->shader;
    if (G.shader_count >= SHADER_SLOTS / 2) return NULL;
    Shader* s = calloc(1, sizeof *s);
    if (!s) return NULL;
    G.shaders[i] = s;
    G.shader_count++;
    s->hash = h;
    s->bad = true;
    char path[300];
    snprintf(path, sizeof path, "%s/%016llx.dksh", G.cfg.shader_dir, (unsigned long long)h);
    FILE* f = fopen(path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        rewind(f);
        void* d = n > 0 ? malloc((size_t)n) : NULL;
        if (d && fread(d, 1, (size_t)n, f) == (size_t)n) s->bad = !load_code(&s->shader, d, (uint32_t)n);
        free(d);
        fclose(f);
        if (s->bad) complain("bad shader file", path);
        return s->bad ? NULL : &s->shader;
    }
    G.missing++;
    snprintf(path, sizeof path, "%s/missing/%016llx.%s", G.cfg.shader_dir, (unsigned long long)h, ext[kind]);
    if ((f = fopen(path, "wb"))) { fputs(text, f); fclose(f); }
    complain("shader not compiled yet", path);
    return NULL;
}

typedef struct Binds { Surf* stored[2 * 8]; uint32_t stored_count; } Binds;

static uint32_t bind_image(Binds* b, const Wd2GcnRes* e) {
    const uint32_t *d = e->desc, t = d[3] >> 28;
    const bool st = e->kind == WD2_RES_STORAGE_IMAGE;
    DkImageFormat f = DkImageFormat_None;
    Surf* s = image_surface(d, &f);
    if (!s || (st && (s->bc || s->depth)) || (t == 10) != (s->d > 1)) return t == 10; /* an empty image */
    uint32_t first = d[3] >> 12 & 15, last = d[3] >> 16 & 15;
    if (t >= 14) first = last = 0;
    if (last >= s->mips) last = s->mips - 1;
    if (first > last) first = last;
    if (first < s->skip) first = s->skip;
    if (last < first) last = first;
    uint32_t l0 = d[5] & 0x1FFF, l1 = d[5] >> 13 & 0x1FFF;
    if (t == 11) { l0 *= 6; l1 = l1 * 6 + 5; }
    if (l1 >= s->layers) l1 = s->layers - 1;
    if (l0 > l1) l0 = l1;
    DkImageView v;
    dkImageViewDefaults(&v, &s->image);
    if (!s->depth) v.format = f;
    if (st) {
        /* sRGB formats cannot be stored to; keep the raw layout. */
        if (f == DkImageFormat_RGBA8_Unorm_sRGB) v.format = DkImageFormat_RGBA8_Unorm;
        first += (uint32_t)e->storage_mip;
        if (first >= s->mips) first = s->mips - 1;
        last = first;
        if (b->stored_count < 16) b->stored[b->stored_count++] = s;
    } else {
        static const uint8_t sw[8] = { DkImageSwizzle_Zero, DkImageSwizzle_One, DkImageSwizzle_Zero, DkImageSwizzle_Zero,
                                       DkImageSwizzle_Red, DkImageSwizzle_Green, DkImageSwizzle_Blue, DkImageSwizzle_Alpha };
        for (int i = 0; i < 4; i++) v.swizzle[i] = (DkImageSwizzle)sw[d[3] >> 3 * i & 7];
    }
    v.mipLevelOffset = (uint8_t)(first - s->skip);
    v.mipLevelCount = (uint8_t)(last - first + 1);
    if (t != 10) {
        v.type = e->array_view ? DkImageType_2DArray : DkImageType_2D;
        v.layerOffset = (uint16_t)l0;
        v.layerCount = (uint16_t)(e->array_view ? l1 - l0 + 1 : 1);
    }
    return new_image(&v, st);
}

static bool bind_shader(Binds* b, const Wd2GcnOutput* o, DkStage stage, uint32_t first_instance) {
    DkBufExtents bufs[DK_NUM_STORAGE_BUFS], ubo = { 0, (((o->const_count + 3) & ~3u) + 4) * 4 };
    DkResHandle tex[DK_NUM_TEXTURE_BINDINGS], img[DK_NUM_IMAGE_BINDINGS];
    uint32_t nb = 0, ni = 0;
    /* Surfaces first: they may run pending work, which starts a new batch. */
    for (uint32_t i = 0; i < o->tex_count; i++) {
        uint32_t s = o->tex[i].sampler >= 0 ? sampler(o->res[o->tex[i].sampler].desc) : 0;
        tex[i] = dkMakeTextureHandle(bind_image(b, &o->res[o->tex[i].image]), s);
    }
    for (uint32_t r = 0; r < o->res_count; r++) if (o->res[r].kind == WD2_RES_STORAGE_IMAGE) img[ni++] = dkMakeImageHandle(bind_image(b, &o->res[r]));
    for (uint32_t r = 0; r < o->res_count; r++) {
        const Wd2GcnRes* e = &o->res[r];
        if (e->kind != WD2_RES_BUFFER) continue;
        uint64_t a = e->desc[0] | (uint64_t)(e->desc[1] & 0xFFF) << 32, stride = e->desc[1] >> 16 & 0x3FFF;
        uint64_t n = (uint64_t)e->desc[2] * (stride ? stride : 1);
        if (a & 3) complain("unaligned buffer", "");
        n = (n + 3) & ~3ull;
        DkGpuAddr g = gpu_range(a & ~3ull, &n, e->written);
        bufs[nb++] = g ? (DkBufExtents){ g, (uint32_t)n } : (DkBufExtents){ G.upload_gpu, 0 };
    }
    uint32_t* k = upload(ubo.size, &ubo.addr);
    if (!k) return false;
    memcpy(k, o->consts, 4ull * o->const_count);
    k[ubo.size / 4 - 4] = first_instance;
    dkCmdBufBindUniformBuffers(G.cmd, stage, 0, &ubo, 1);
    if (nb) dkCmdBufBindStorageBuffers(G.cmd, stage, 0, bufs, nb);
    if (o->tex_count) dkCmdBufBindTextures(G.cmd, stage, 0, tex, o->tex_count);
    if (ni) dkCmdBufBindImages(G.cmd, stage, 0, img, ni);
    return true;
}

static Wd2GcnOutput* translate(Wd2GcnInput* in) {
    static Wd2GcnOutput out[3];
    Wd2GcnOutput* o = &out[in->stage];
    in->deko = true;
    const uint64_t t0 = armGetSystemTick();
    const bool good = wd2_gcn_translate_cached(in, o);
    G.t_translate += armGetSystemTick() - t0;
    if (!good) {
        char t[200];
        snprintf(t, sizeof t, "%#llx: %s", (unsigned long long)in->code, o->error);
        complain("shader not translated", t);
        return NULL;
    }
    return o;
}

/* ---- drawing ------------------------------------------------------------ */

static float f32(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }

static const DkShader* rect_shader(uint32_t params, uint32_t flat) {
    char* t = wd2_gcn_rect_shader(params, flat);
    const DkShader* s = compiled(t, wd2_gcn_hash(t, 3), 3);
    free(t);
    return s;
}

static void scissor_min(DkScissor* r, uint32_t tl, uint32_t br) {
    uint32_t x0 = tl & 0x7FFF, y0 = tl >> 16 & 0x7FFF, x1 = br & 0x7FFF, y1 = br >> 16 & 0x7FFF;
    if (!x1 && !y1) return; /* never set */
    uint32_t rx = r->x + r->width, ry = r->y + r->height;
    if (x0 > r->x) r->x = x0;
    if (y0 > r->y) r->y = y0;
    if (x1 < rx) rx = x1;
    if (y1 < ry) ry = y1;
    r->width = rx > r->x ? rx - r->x : 0;
    r->height = ry > r->y ? ry - r->y : 0;
}
static DkStencilOp stencil_op(uint32_t v) {
    static const uint8_t o[10] = { DkStencilOp_Keep, DkStencilOp_Zero, DkStencilOp_Replace, DkStencilOp_Replace, DkStencilOp_Replace,
        DkStencilOp_Incr, DkStencilOp_Decr, DkStencilOp_Invert, DkStencilOp_IncrWrap, DkStencilOp_DecrWrap };
    return v < 10 ? (DkStencilOp)o[v] : DkStencilOp_Keep;
}
static DkBlendFactor blend_factor(uint32_t v) {
    static const uint8_t f[32] = { DkBlendFactor_Zero, DkBlendFactor_One, DkBlendFactor_SrcColor, DkBlendFactor_InvSrcColor, DkBlendFactor_SrcAlpha,
        DkBlendFactor_InvSrcAlpha, DkBlendFactor_DstAlpha, DkBlendFactor_InvDstAlpha, DkBlendFactor_DstColor, DkBlendFactor_InvDstColor,
        DkBlendFactor_SrcAlphaSaturate, 0, 0, DkBlendFactor_ConstColor, DkBlendFactor_InvConstColor, DkBlendFactor_Src1Color,
        DkBlendFactor_InvSrc1Color, DkBlendFactor_Src1Alpha, DkBlendFactor_InvSrc1Alpha, DkBlendFactor_ConstAlpha, DkBlendFactor_InvConstAlpha };
    v = f[v & 31];
    return (DkBlendFactor)(v ? v : DkBlendFactor_Zero);
}
static DkBlendOp blend_op(uint32_t v) {
    static const uint8_t o[8] = { DkBlendOp_Add, DkBlendOp_Sub, DkBlendOp_Min, DkBlendOp_Max, DkBlendOp_RevSub, DkBlendOp_Add, DkBlendOp_Add, DkBlendOp_Add };
    return (DkBlendOp)o[v & 7];
}

static DkImageView target_view(const Surf* s, DkImageFormat f, uint32_t layer) {
    DkImageView v;
    dkImageViewDefaults(&v, &s->image);
    v.type = DkImageType_2D;
    if (!s->depth) v.format = f;
    v.layerOffset = (uint16_t)layer;
    v.layerCount = 1;
    v.mipLevelCount = 1;
    return v;
}
static void full_scissor(const Surf* s) {
    DkScissor r = { 0, 0, s->w, s->h };
    DkViewport v = { 0, 0, (float)s->w, (float)s->h, 0, 1 };
    dkCmdBufSetViewports(G.cmd, 0, &v, 1);
    dkCmdBufSetScissors(G.cmd, 0, &r, 1);
}

static bool save_surface(Surf* s, const char* path);

static void draw(const uint32_t* R, const Wd2DrawCall* dc) {
    G.draws++;
    if (!dc->count || !dc->instances) return;
    if (R[0xA2D5] & 0xFF) { G.skipped++; complain("draw skipped", "geometry or tessellation stages"); return; }
    uint64_t vs_addr = (R[0x2C48] | (uint64_t)R[0x2C49] << 32) << 8, ps_addr = (R[0x2C08] | (uint64_t)R[0x2C09] << 32) << 8;
    if (!vs_addr) { G.skipped++; return; }
    DkPrimitive prim;
    const bool rect = R[0xC242] == 17;
    switch (R[0xC242]) {
    case 1: prim = DkPrimitive_Points; break;
    case 2: prim = DkPrimitive_Lines; break;
    case 3: prim = DkPrimitive_LineStrip; break;
    case 4: case 17: prim = DkPrimitive_Triangles; break;
    case 5: prim = DkPrimitive_TriangleFan; break;
    case 6: prim = DkPrimitive_TriangleStrip; break;
    case 19: prim = DkPrimitive_Quads; break;
    default: G.skipped++; complain("draw skipped", "primitive type"); return;
    }
    begin_op();

    /* Render targets. */
    Surf* rt[8] = { 0 };
    DkImageView rt_view[8], ds_view;
    const DkImageView* rt_ptr[8] = { 0 };
    uint32_t targets = 0, ew = 16384, eh = 16384, cb_mode = R[0xA202] >> 4 & 7;
    DkColorState color;
    DkColorWriteState color_write = { 0 };
    DkBlendState blend[8];
    dkColorStateDefaults(&color);
    for (int i = 0; i < 8; i++) dkBlendStateDefaults(&blend[i]);
    Wd2GcnInput pi = { .stage = WD2_GCN_PS, .read = guest_read };
    for (uint32_t i = 0; i < 8; i++) {
        const uint32_t* c = &R[0xA318 + 15 * i];
        uint32_t info = c[4], f = info >> 2 & 31, nt = info >> 8 & 7, mask = R[0xA08E] >> 4 * i & R[0xA08F] >> 4 * i & 15;
        if (!f || !c[0] || (!mask && cb_mode != 2)) continue;
        SurfKey k = { .addr = (uint64_t)c[0] << 8, .d = 1, .mips = 1, .layers = 1, .bytes = format_bytes(f), .format = image_format(f, nt),
                      .pitch = ((c[1] & 0x7FF) + 1) * 8, .tile_index = c[5] & 31 };
        uint32_t size = R[WD2_REG_TARGET_SIZE + i];
        k.w = size & 0xFFFF;
        k.h = size >> 16;
        if (!k.w || !k.h) { k.w = k.pitch; k.h = ((c[2] & 0x3FFFFF) + 1) * 64 / k.pitch; }
        uint32_t layer = c[3] & 0x7FF;
        k.layers = (c[3] >> 13 & 0x7FF) + 1;
        if (k.layers <= layer) k.layers = layer + 1;
        if (k.format == DkImageFormat_None || !k.bytes) { complain("unsupported target format", ""); continue; }
        Surf* s = surface(&k);
        if (!s) continue;
        refresh(s);
        s->bgr = (info >> 11 & 3) == 1;
        /* Fast clear: a zero CMASK marks the whole surface as cleared. */
        uint32_t v;
        if (info >> 13 & 1 && c[7] && guest_read((uint64_t)c[7] << 8, &v, 4) && !v) {
            float cv[4] = { 0 };
            if (f == 12 && nt == 7) for (int e = 0; e < 4; e++) {
                uint32_t hv = c[11 + e / 2] >> (e & 1 ? 16 : 0) & 0xFFFF, ex = hv >> 10 & 31;
                float m = (float)(hv & 1023) / 1024.0f;
                cv[e] = (hv >> 15 ? -1.0f : 1.0f) * (ex ? (1.0f + m) * (float)(1u << ex) / 32768.0f : m / 16384.0f);
            } else if (f == 10) for (int e = 0; e < 4; e++) cv[e] = (float)(c[11] >> 8 * e & 255) / 255.0f;
            guest_write32((uint64_t)c[7] << 8, ~0u); /* expanded */
            begin();
            for (uint32_t l = 0; l < s->layers; l++) {
                DkImageView view = target_view(s, k.format, l);
                dkCmdBufBindRenderTarget(G.cmd, &view, NULL);
                full_scissor(s);
                dkCmdBufClearColor(G.cmd, 0, DkColorMask_RGBA, cv);
            }
            barrier();
            s->seq = ++G.seq;
        }
        if (!mask) continue;
        rt[i] = s;
        rt_view[i] = target_view(s, k.format, layer);
        rt_ptr[i] = &rt_view[i];
        targets = i + 1;
        color_write.masks |= mask << 4 * i;
        pi.rt_type[i] = nt == 4 ? 2 : nt == 5 ? 3 : 1;
        pi.rt_swap[i] = info >> 11 & 3;
        uint32_t b = R[0xA1E0 + i], a = b >> 29 & 1 ? b >> 16 : b;
        dkColorStateSetBlendEnable(&color, i, (b >> 30 & 1) && pi.rt_type[i] == 1);
        dkBlendStateSetOps(&blend[i], blend_op(b >> 5), blend_op(a >> 5));
        dkBlendStateSetFactors(&blend[i], blend_factor(b), blend_factor(b >> 8), blend_factor(a), blend_factor(a >> 8));
        if (k.w < ew) ew = k.w;
        if (k.h < eh) eh = k.h;
    }
    if (rt[0]) G.last_target = rt[0]->addr;
    if (cb_mode == 2) return; /* fast clear elimination: done above */

    /* Depth. */
    Surf* ds = NULL;
    uint32_t zinfo = R[0xA010], ctl = 0;
    if ((zinfo & 3) && R[0xA014]) {
        SurfKey k = { .addr = (uint64_t)R[0xA014] << 8, .d = 1, .mips = 1, .layers = 1, .bytes = 4, .depth = true, .stencil = R[0xA011] & 1,
                      .pitch = ((R[0xA016] & 0x7FF) + 1) * 8, .tile_index = 2 };
        k.format = k.stencil ? DkImageFormat_ZF32_X24S8 : DkImageFormat_ZF32;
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
            bool clear = R[0xA000] & 1;
            if (zinfo >> 29 & 1 && ht && guest_read(ht, &v, 4) && !(v & 15)) {
                clear = true;
                guest_write32(ht, v | 15);
            }
            ds_view = target_view(ds, DkImageFormat_None, 0);
            if (clear) {
                begin();
                dkCmdBufBindRenderTargets(G.cmd, NULL, 0, &ds_view);
                full_scissor(ds);
                dkCmdBufClearDepthStencil(G.cmd, true, f32(R[0xA00B]), ds->stencil ? 0xFF : 0, (uint8_t)R[0xA00A]);
                barrier();
                ds->seq = ++G.seq;
            } else {
                refresh(ds);
            }
            ctl = R[0xA200];
            if (k.w < ew) ew = k.w;
            if (k.h < eh) eh = k.h;
        }
    }
    if ((!targets && !(ds && (ctl & 7))) || ew == 16384) return;

    /* Shaders. */
    Wd2GcnInput vi = { .stage = WD2_GCN_VS, .code = vs_addr, .rsrc2 = R[0x2C4B], .read = guest_read, .gl_clip_space = !(R[0xA204] >> 19 & 1) };
    memcpy(vi.user, &R[0x2C4C], sizeof vi.user);
    Wd2GcnOutput *vo = translate(&vi), *po = NULL;
    if (!vo) { G.skipped++; return; }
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
    const DkShader* sh[3];
    uint32_t sn = 0;
    bool bad = !(sh[sn++] = compiled(vo->glsl, vo->hash, WD2_GCN_VS));
    if (rect) bad |= !(sh[sn++] = rect_shader(vo->params, po ? po->flat_params & vo->params : 0));
    if (po) bad |= !(sh[sn++] = compiled(po->glsl, po->hash, WD2_GCN_PS));
    if (bad) { G.skipped++; return; }

    /* Indices are read in place. */
    DkGpuAddr ib = 0;
    const bool wide = R[WD2_REG_INDEX_TYPE] & 1;
    if (dc->indexed) {
        uint64_t n = (uint64_t)dc->count * (wide ? 4 : 2), want = n;
        ib = gpu_range(dc->index_addr + (uint64_t)dc->first * (wide ? 4 : 2), &n, false);
        if (!ib || n < want) { G.skipped++; return; }
    }
    Binds b = { .stored_count = 0 };
    if (!bind_shader(&b, vo, DkStage_Vertex, dc->first_instance) || (po && !bind_shader(&b, po, DkStage_Fragment, 0))) { G.skipped++; return; }

    begin();
    barrier();
    dkCmdBufBindRenderTargets(G.cmd, rt_ptr, targets, ds ? &ds_view : NULL);
    dkCmdBufBindShaders(G.cmd, DkStageFlag_GraphicsMask, sh, sn);
    dkCmdBufBindColorState(G.cmd, &color);
    dkCmdBufBindColorWriteState(G.cmd, &color_write);
    dkCmdBufBindBlendStates(G.cmd, 0, blend, 8);
    dkCmdBufSetBlendConst(G.cmd, f32(R[0xA105]), f32(R[0xA106]), f32(R[0xA107]), f32(R[0xA108]));

    DkRasterizerState rs;
    dkRasterizerStateDefaults(&rs);
    const uint32_t cull = R[0xA205];
    rs.depthClampEnable = (R[0xA204] >> 26 & 3) != 0;
    rs.cullMode = rect ? DkFace_None : (DkFace)(cull & 3);
    rs.frontFace = cull & 4 ? DkFrontFace_CW : DkFrontFace_CCW;
    rs.provokingVertex = DkProvokingVertex_First;
    dkCmdBufBindRasterizerState(G.cmd, &rs);

    DkDepthStencilState z;
    dkDepthStencilStateDefaults(&z);
    const uint32_t sc = R[0xA10B];
    z.depthTestEnable = ctl >> 1 & 1;
    z.depthWriteEnable = ctl >> 2 & 1;
    z.stencilTestEnable = ctl & 1;
    z.depthCompareOp = (DkCompareOp)((ctl >> 4 & 7) + 1);
    z.stencilFrontFailOp = z.stencilBackFailOp = stencil_op(sc & 15);
    z.stencilFrontPassOp = z.stencilBackPassOp = stencil_op(sc >> 4 & 15);
    z.stencilFrontDepthFailOp = z.stencilBackDepthFailOp = stencil_op(sc >> 8 & 15);
    z.stencilFrontCompareOp = z.stencilBackCompareOp = (DkCompareOp)((ctl >> 8 & 7) + 1);
    if (ctl >> 7 & 1) {
        z.stencilBackFailOp = stencil_op(sc >> 12 & 15);
        z.stencilBackPassOp = stencil_op(sc >> 16 & 15);
        z.stencilBackDepthFailOp = stencil_op(sc >> 20 & 15);
        z.stencilBackCompareOp = (DkCompareOp)((ctl >> 20 & 7) + 1);
    }
    dkCmdBufBindDepthStencilState(G.cmd, &z);
    for (uint32_t i = 0; i < 2; i++) {
        uint32_t v = R[0xA10C + i];
        dkCmdBufSetStencil(G.cmd, i ? DkFace_Back : DkFace_Front, (uint8_t)(v >> 16), (uint8_t)v, (uint8_t)(v >> 8));
    }

    float xs = f32(R[0xA10F]), xo = f32(R[0xA110]), ys = f32(R[0xA111]), yo = f32(R[0xA112]), zs = f32(R[0xA113]), zo = f32(R[0xA114]);
    if (!(R[0xA206] & 1) || xs == 0.0f) { xs = xo = (float)ew / 2; ys = yo = (float)eh / 2; }
    float z0 = zo, z1 = zo + zs;
    if (vi.gl_clip_space) z0 = zo - zs;
    if (!(z0 >= 0.0f && z0 <= 1.0f)) z0 = 0.0f;
    if (!(z1 >= 0.0f && z1 <= 1.0f)) z1 = 1.0f;
    /* deko3d puts y = +1 at the top. The hardware's scale is negative then. */
    const float ay = ys < 0 ? -ys : ys;
    DkViewport view = { xo - xs, yo - ay, 2 * xs, 2 * ay, z0, z1 };
    DkViewportSwizzle flip = { DkSwizzle_PositiveX, ys < 0 ? DkSwizzle_PositiveY : DkSwizzle_NegativeY, DkSwizzle_PositiveZ, DkSwizzle_PositiveW };
    DkScissor cut = { 0, 0, ew, eh };
    scissor_min(&cut, R[0xA00C], R[0xA00D]);
    scissor_min(&cut, R[0xA081], R[0xA082]);
    scissor_min(&cut, R[0xA090], R[0xA091]);
    if (R[0xA292] >> 1 & 1) scissor_min(&cut, R[0xA094], R[0xA095]);
    dkCmdBufSetViewports(G.cmd, 0, &view, 1);
    dkCmdBufSetViewportSwizzles(G.cmd, 0, &flip, 1);
    dkCmdBufSetScissors(G.cmd, 0, &cut, 1);
    if (ib) {
        dkCmdBufBindIdxBuffer(G.cmd, wide ? DkIdxFormat_Uint32 : DkIdxFormat_Uint16, ib);
        dkCmdBufDrawIndexed(G.cmd, prim, dc->count, dc->instances, 0, dc->base + (int32_t)R[0xA102], 0);
    } else {
        dkCmdBufDraw(G.cmd, prim, dc->count, dc->instances, dc->first + R[0xA102], 0);
    }
    if (ys >= 0) {
        flip.y = DkSwizzle_PositiveY;
        dkCmdBufSetViewportSwizzles(G.cmd, 0, &flip, 1);
    }
    for (uint32_t i = 0; i < 8; i++) if (rt[i]) rt[i]->seq = ++G.seq;
    if (ds && (ctl & 5)) ds->seq = ++G.seq;
    for (uint32_t i = 0; i < b.stored_count; i++) b.stored[i]->seq = ++G.seq;
    if (G.cfg.dump_dir && rt[0]) {
        char path[300];
        snprintf(path, sizeof path, "%s/draw%03llu_%llx.raw", G.cfg.dump_dir, (unsigned long long)G.draws, (unsigned long long)rt[0]->addr);
        save_surface(rt[0], path);
    }
}

/* ---- compute ------------------------------------------------------------ */

static void dispatch(const uint32_t* R, uint32_t x, uint32_t y, uint32_t z) {
    G.dispatches++;
    if (!x || !y || !z) return;
    begin_op();
    Wd2GcnInput in = { .stage = WD2_GCN_CS, .code = (R[0x2E0C] | (uint64_t)R[0x2E0D] << 32) << 8, .rsrc2 = R[0x2E13], .read = guest_read };
    if (!in.code) { G.skipped++; return; }
    for (int i = 0; i < 3; i++) { in.threads[i] = R[0x2E07 + i] & 0xFFFF; if (!in.threads[i]) in.threads[i] = 1; }
    memcpy(in.user, &R[0x2E40], sizeof in.user);
    Wd2GcnOutput* o = translate(&in);
    const DkShader* s = o ? compiled(o->glsl, o->hash, WD2_GCN_CS) : NULL;
    Binds b = { .stored_count = 0 };
    if (!s || !bind_shader(&b, o, DkStage_Compute, 0)) { G.skipped++; return; }
    begin();
    barrier();
    dkCmdBufBindShaders(G.cmd, DkStageFlag_Compute, &s, 1);
    dkCmdBufDispatchCompute(G.cmd, x, y, z);
    for (uint32_t i = 0; i < b.stored_count; i++) b.stored[i]->seq = ++G.seq;
    /* Raw buffer writes may have changed the memory of a surface. */
    for (uint32_t r = 0; r < o->res_count; r++)
        if (o->res[r].kind == WD2_RES_BUFFER && o->res[r].written) {
            const uint32_t* d = o->res[r].desc;
            uint64_t a = d[0] | (uint64_t)(d[1] & 0xFFF) << 32, stride = d[1] >> 16 & 0x3FFF, e = a + (uint64_t)d[2] * (stride ? stride : 1);
            for (uint32_t i = 0; i < G.surf_count; i++)
                if (G.surfs[i]->addr < e && G.surfs[i]->addr + surf_bytes(G.surfs[i]) > a) G.surfs[i]->hash_frame = 0;
        }
}

static void skip_draw(const char* what, const char* detail) { G.skipped++; complain(what, detail); }

void wd2_dk_packet(int queue, uint32_t op, const uint32_t* p, uint32_t n) {
    static const Wd2GnmSink sink = { draw, dispatch, guest_read, skip_draw };
    if (!G.ready) return;
    rmutexLock(&G.lock);
    const uint64_t t0 = armGetSystemTick();
    wd2_gnm_state_packet(&sink, queue, op, p, n);
    G.t_packet += armGetSystemTick() - t0;
    rmutexUnlock(&G.lock);
}

/* ---- pictures ----------------------------------------------------------- */

static Surf* newest_at(uint64_t address) {
    Surf* best = NULL;
    for (uint32_t i = 0; i < G.surf_count; i++)
        if (G.surfs[i]->addr == address && !G.surfs[i]->depth && (!best || G.surfs[i]->seq > best->seq)) best = G.surfs[i];
    return best;
}
static bool save_image(const DkImageView* v, const DkImageRect* r, uint32_t bytes, uint32_t format, const char* path) {
    DkCopyBuf c = { 0, 0, 0 };
    const uint64_t n = (uint64_t)r->width * r->height * bytes;
    const void* d = upload(n, &c.addr);
    if (!d) return false;
    barrier();
    dkCmdBufCopyImageToBuffer(G.cmd, v, r, &c, 0);
    if (!finish()) return false;
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    const uint32_t head[4] = { r->width, r->height, bytes, format };
    fwrite("WD2RAW1", 1, 8, f);
    fwrite(head, 1, sizeof head, f);
    const bool ok = fwrite(d, 1, n, f) == n;
    fclose(f);
    return ok;
}
static bool save_surface(Surf* s, const char* path) {
    DkImageView v;
    if (s->bc || s->depth) return false;
    DkImageRect r = slice(s, 0, 0, &v);
    return save_image(&v, &r, s->bytes, (uint32_t)s->format | (s->bgr ? 0x10000 : 0), path);
}
bool wd2_dk_save(uint64_t address, const char* path) {
    rmutexLock(&G.lock);
    Surf* s = G.ready ? newest_at(address) : NULL;
    const bool ok = s && save_surface(s, path);
    rmutexUnlock(&G.lock);
    return ok;
}
bool wd2_dk_save_screen(const char* path) {
    rmutexLock(&G.lock);
    bool ok = false;
    if (G.ready && G.chain) {
        DkImageView v;
        dkImageViewDefaults(&v, &G.screen[G.screen_last]);
        const DkImageRect r = { 0, 0, 0, G.screen_w, G.screen_h, 1 };
        ok = save_image(&v, &r, 4, DkImageFormat_RGBA8_Unorm, path);
    }
    rmutexUnlock(&G.lock);
    return ok;
}
uint64_t wd2_dk_last_target(void) { return G.last_target; }

static bool create_screen(uint32_t w, uint32_t h) {
    DkImageLayoutMaker lm;
    DkImageLayout layout;
    dkImageLayoutMakerDefaults(&lm, G.dev);
    lm.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_HwCompression;
    lm.format = DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = w;
    lm.dimensions[1] = h;
    dkImageLayoutInitialize(&layout, &lm);
    const uint32_t align = dkImageLayoutGetAlignment(&layout), size = ((uint32_t)dkImageLayoutGetSize(&layout) + align - 1) & ~(align - 1);
    DkMemBlock m = new_block((uint64_t)size * SCREENS, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image, NULL);
    if (!m) return false;
    DkImage const* list[SCREENS];
    for (uint32_t i = 0; i < SCREENS; i++) {
        dkImageInitialize(&G.screen[i], &layout, m, i * size);
        list[i] = &G.screen[i];
    }
    DkSwapchainMaker sm;
    dkSwapchainMakerDefaults(&sm, G.dev, nwindowGetDefault(), list, SCREENS);
    G.chain = dkSwapchainCreate(&sm);
    G.screen_w = w;
    G.screen_h = h;
    return G.chain != NULL;
}

static void present(Surf* s) {
    if (!G.chain) {
        const bool docked = appletGetOperationMode() == AppletOperationMode_Console;
        if (G.cfg.before_screen) G.cfg.before_screen();
        if (!create_screen(docked ? 1920 : 1280, docked ? 1080 : 720)) {
            complain("no screen", "");
            G.ready = false;
            return;
        }
        dkSwapchainSetSwapInterval(G.chain, G.cfg.settings.vsync ? 1 : 0);
    }
    struct { float tx, ty, mode, bgr; } params = { 1.0f / (float)s->w, 1.0f / (float)s->h, (float)G.cfg.settings.upscale, s->bgr };
    DkGpuAddr at;
    const int slot = dkQueueAcquireImage(G.queue, G.chain);
    void* p = upload(sizeof params, &at);
    memcpy(p, &params, sizeof params);
    /* The stored values go to the screen as they are, without sRGB conversion. */
    DkImageView from, to;
    dkImageViewDefaults(&from, &s->image);
    dkImageViewDefaults(&to, &G.screen[slot]);
    const DkResHandle tex = dkMakeTextureHandle(new_image(&from, false), G.cfg.settings.upscale == WD2_UPSCALE_NEAREST ? 0 : 1);
    DkRasterizerState rs;
    DkColorState cs;
    DkColorWriteState cw;
    DkDepthStencilState z;
    dkRasterizerStateDefaults(&rs);
    dkColorStateDefaults(&cs);
    dkColorWriteStateDefaults(&cw);
    dkDepthStencilStateDefaults(&z);
    rs.cullMode = DkFace_None;
    z.depthTestEnable = z.depthWriteEnable = 0;
    const DkViewport view = { 0, 0, (float)G.screen_w, (float)G.screen_h, 0, 1 };
    const DkScissor cut = { 0, 0, G.screen_w, G.screen_h };
    const DkShader* sh[2] = { &G.present[0], &G.present[1] };
    barrier();
    dkCmdBufBindRenderTarget(G.cmd, &to, NULL);
    dkCmdBufSetViewports(G.cmd, 0, &view, 1);
    dkCmdBufSetScissors(G.cmd, 0, &cut, 1);
    dkCmdBufBindShaders(G.cmd, DkStageFlag_GraphicsMask, sh, 2);
    dkCmdBufBindRasterizerState(G.cmd, &rs);
    dkCmdBufBindColorState(G.cmd, &cs);
    dkCmdBufBindColorWriteState(G.cmd, &cw);
    dkCmdBufBindDepthStencilState(G.cmd, &z);
    dkCmdBufBindUniformBuffer(G.cmd, DkStage_Fragment, 0, at, 256);
    dkCmdBufBindTexture(G.cmd, DkStage_Fragment, 0, tex);
    dkCmdBufDraw(G.cmd, DkPrimitive_Triangles, 3, 1, 0, 0);
    finish();
    dkQueuePresentImage(G.queue, G.chain, slot);
    G.screen_last = (uint32_t)slot;
    G.shown++;
}
void wd2_dk_flip(uint64_t address) {
    if (!G.ready) return;
    rmutexLock(&G.lock);
    Surf* s = newest_at(address);
    if (s) present(s);
    else finish();
    G.frame++;
    rmutexUnlock(&G.lock);
}

void wd2_dk_dump(FILE* out) {
    fprintf(out, "[dk] frames=%llu shown=%llu draws=%llu dispatches=%llu skipped=%llu errors=%llu batches=%llu surfaces=%u (%llu MB) shaders=%u (%u not compiled) uploads=%llu copies=%llu areas=%u\n",
            (unsigned long long)G.frame, (unsigned long long)G.shown, (unsigned long long)G.draws, (unsigned long long)G.dispatches,
            (unsigned long long)G.skipped, (unsigned long long)G.errors, (unsigned long long)G.batches, G.surf_count,
            (unsigned long long)(G.image_bytes >> 20), G.shader_count, G.missing, (unsigned long long)G.uploads, (unsigned long long)G.copies, G.area_count);
    fprintf(out, "[dk] ms since the start: packets %llu, of that translation %llu, hashes %llu, cache flushes %llu; waiting for the GPU %llu\n",
            (unsigned long long)armTicksToNs(G.t_packet) / 1000000, (unsigned long long)armTicksToNs(G.t_translate) / 1000000,
            (unsigned long long)armTicksToNs(G.t_hash) / 1000000, (unsigned long long)armTicksToNs(G.t_flush) / 1000000,
            (unsigned long long)armTicksToNs(G.t_wait) / 1000000);
}

/* ---- set-up ------------------------------------------------------------- */

static void on_debug(void* user, const char* context, DkResult result, const char* message) {
    (void)user;
    fprintf(stderr, "[dk] %s: %s (%d)\n", context, message ? message : "error", (int)result);
    fflush(stderr);
    if (result != DkResult_Success) G.ready = false;
}

bool wd2_dk_init(const Wd2DkConfig* cfg) {
    char path[300];
    G.cfg = *cfg;
    mkdir(cfg->shader_dir, 0777);
    snprintf(path, sizeof path, "%s/missing", cfg->shader_dir);
    mkdir(path, 0777);
    DkDeviceMaker dm;
    dkDeviceMakerDefaults(&dm);
    dm.cbDebug = on_debug;
    G.dev = dkDeviceCreate(&dm);
    if (!G.dev) return false;
    const uint32_t shared = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    G.cmd_mem = new_block(COMMAND_BYTES, shared, NULL);
    G.upload_mem = new_block(UPLOAD_BYTES, shared, NULL);
    G.desc_mem = new_block(MAX_IMAGES * sizeof(DkImageDescriptor) + MAX_SAMPLERS * sizeof(DkSamplerDescriptor), shared, NULL);
    if (!G.cmd_mem || !G.upload_mem || !G.desc_mem) return false;
    G.upload_ptr = dkMemBlockGetCpuAddr(G.upload_mem);
    G.upload_gpu = dkMemBlockGetGpuAddr(G.upload_mem);
    G.images = dkMemBlockGetCpuAddr(G.desc_mem);
    G.samplers = (DkSamplerDescriptor*)(G.images + MAX_IMAGES);
    DkCmdBufMaker cm;
    dkCmdBufMakerDefaults(&cm, G.dev);
    G.cmd = dkCmdBufCreate(&cm);
    DkQueueMaker qm;
    dkQueueMakerDefaults(&qm, G.dev);
    qm.flags = DkQueueFlags_Graphics | DkQueueFlags_Compute | DkQueueFlags_DisableZcull;
    qm.perWarpScratchMemorySize = 0x21000; /* shaders that keep all registers in arrays */
    G.queue = dkQueueCreate(&qm);
    if (!G.cmd || !G.queue) return false;
    dkCmdBufAddMemory(G.cmd, G.cmd_mem, 0, COMMAND_BYTES);
    if (!load_code(&G.present[0], wd2_present_vert, (uint32_t)(wd2_present_vert_end - wd2_present_vert)) ||
        !load_code(&G.present[1], wd2_present_frag, (uint32_t)(wd2_present_frag_end - wd2_present_frag))) return false;

    /* Sampler 0: nearest, 1: linear. Images 0 and 1: empty. */
    DkSampler s;
    dkSamplerDefaults(&s);
    s.wrapMode[0] = s.wrapMode[1] = s.wrapMode[2] = DkWrapMode_ClampToEdge;
    s.mipFilter = DkMipFilter_Nearest;
    dkSamplerDescriptorInitialize(&G.samplers[0], &s);
    s.minFilter = s.magFilter = DkFilter_Linear;
    dkSamplerDescriptorInitialize(&G.samplers[1], &s);
    memset(G.sampler_key, 0xFF, 2 * sizeof G.sampler_key[0]);
    G.sampler_count = 2;
    G.empty2 = (Surf){ .w = 1, .h = 1, .d = 1, .mips = 1, .layers = 1, .bytes = 4, .format = DkImageFormat_RGBA8_Unorm };
    G.empty3 = G.empty2;
    G.empty3.d = 2;
    if (!create_image(&G.empty2) || !create_image(&G.empty3)) return false;
    DkImageView v;
    dkImageViewDefaults(&v, &G.empty2.image);
    dkImageDescriptorInitialize(&G.images[0], &v, false, false);
    dkImageViewDefaults(&v, &G.empty3.image);
    dkImageDescriptorInitialize(&G.images[1], &v, false, false);
    G.image_at = 2;

    G.ready = true;
    return true;
}
