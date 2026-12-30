#include "wd2_libc_data.h"
#include "wd2_pad.h"
#include "wd2_savedata.h"
#include "wd2_settings.h"
#include "orbis_fios2.h"
#include "orbis_kernel.h"
#include "orbis_libc.h"
#include "wd2_format.h"
#include "wd2_gcn.h"
#include "wd2_gpu.h"
#include "wd2_runtime.h"
#include "wd2_tile.h"
#include "wd2_vmem.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * Self-contained checks of runtime pieces the engine depends on: guest memory
 * map, guest printf/scanf, qsort, stat layout and path mapping. Needs no game data.
 */
static int g_failures, g_checks;
#define CHECK(cond, what) do { g_checks++; if (cond) printf("  PASS  %s\n", what); \
    else { g_failures++; printf("  FAIL  %s (line %d)\n", what, __LINE__); } } while (0)

#define PG WD2_VMEM_PAGE

static void test_vmem(void) {
    Wd2VmemInfo q;
    uint64_t r = 0;
    int64_t phys = 0, phys2 = 0;
    CHECK(wd2_vmem_reserve(&r, 16 * PG, 0, 0x200000) == 0 && !(r & 0x1FFFFF), "reserve honours alignment");
    CHECK(wd2_vmem_query(r + PG, 0, &q) == 0 && q.start == r && q.end == r + 16 * PG && q.flags == 0,
          "reserved range is not committed");
    CHECK(wd2_vmem_alloc_phys(4 * PG, 0, 3, &phys) == 0, "allocate direct memory");
    uint64_t a = r + 4 * PG;
    CHECK(wd2_vmem_map_direct(&a, 4 * PG, 3, WD2_VMEM_FIXED, phys, 0) == 0 && a == r + 4 * PG, "fixed map in reservation");
    memset((void*)(uintptr_t)a, 0xAB, 4 * PG);
    CHECK(wd2_vmem_query(a + PG + 5, 0, &q) == 0 && q.start == a && q.end == a + 4 * PG &&
          q.offset == phys && q.prot == 3 && q.memory_type == 3 && (q.flags & 2), "query reports the direct mapping");
    CHECK(wd2_vmem_protect(a + PG, PG, 1) == 0 && wd2_vmem_query(a + PG, 0, &q) == 0 &&
          q.start == a + PG && q.end == a + 2 * PG && q.offset == phys + (int64_t)PG && q.prot == 1, "protect splits the area");
    CHECK(wd2_vmem_protect(a + PG, PG, 3) == 0 && wd2_vmem_query(a, 0, &q) == 0 && q.end == a + 4 * PG,
          "equal neighbours are reported merged");
    CHECK(wd2_vmem_release_phys(phys + (int64_t)PG, PG) == 0 && wd2_vmem_query(a + PG, 0, &q) == 0 && q.flags == 0,
          "releasing direct memory returns its pages to the reservation");
    CHECK(*(volatile uint8_t*)(uintptr_t)(a + 2 * PG) == 0xAB, "neighbouring pages survive");
    CHECK(wd2_vmem_alloc_phys(PG, 0, 0, &phys2) == 0 && phys2 != phys, "second physical range");
    Wd2VmemBatchEntry e = { a + PG, phys2, PG, 3, 0, 0, 0 };
    int done = 0;
    CHECK(wd2_vmem_batch(&e, 1, &done) == 0 && done == 1 && *(volatile uint8_t*)(uintptr_t)(a + PG) == 0,
          "batch map gives zeroed memory");
    uint64_t cursor = 0, lo, hi, freed = 0;
    while (wd2_vmem_next_freed(&cursor, &lo, &hi)) { }
    CHECK(wd2_vmem_unmap(r, 16 * PG) == 0 && wd2_vmem_query(r, 0, &q) == WD2_VMEM_EACCES, "unmap across mixed areas");
    while (wd2_vmem_next_freed(&cursor, &lo, &hi)) if (lo >= a && hi <= a + 4 * PG) freed += hi - lo;
    CHECK(freed == 4 * PG, "freed ranges are reported");
    CHECK(wd2_vmem_query(r + PG + 1, 0, &q) == WD2_VMEM_EACCES, "unmapped address fails the query");
    uint64_t f = r;
    CHECK(wd2_vmem_map_flexible(&f, PG, 3, WD2_VMEM_FIXED) == 0 && wd2_vmem_unmap(f, PG) == 0, "freed range can be mapped again");
    uint64_t h = 0xB000000000ULL;
    CHECK(wd2_vmem_reserve(&h, 0x1000000, WD2_VMEM_FIXED, 0) == 0 && wd2_vmem_unmap(h, 0x1000000) == 0,
          "engine heap base 0xB000000000 is mappable");
    CHECK(wd2_vmem_alloc_phys(6ULL << 30, 0, 0, &phys2) == WD2_VMEM_EAGAIN, "direct memory is limited");
    CHECK(wd2_vmem_release_phys(phys, 4 * PG) == 0 && wd2_vmem_release_phys(phys, 4 * PG) == 0 &&
          wd2_vmem_release_phys(phys2, PG) == 0 && wd2_vmem_alloc_phys(5ULL << 30, 0, 0, &phys2) == 0,
          "accounting survives a double release");
    wd2_vmem_release_phys(phys2, 5ULL << 30);
}

static int fmt(char* out, size_t cap, const char* f, const uint64_t* gp, const double* fp) {
    Wd2VaFrame fr;
    uint64_t xmm[16] = {0};
    for (int i = 0; fp && i < 8; i++) memcpy(&xmm[i * 2], &fp[i], 8);
    wd2_va_from_call(&fr, gp, xmm, gp + 6, 0);
    return wd2_format_va(out, cap, f, &fr.va);
}

static void test_format(void) {
    char b[128];
    double d[8] = { 1.5, -2.25 };
    uint64_t g[10] = { (uint64_t)(uintptr_t)"abc", (uint64_t)-7, 0xBEEF, 3, 4, 5, 6, 7, 8, 9 };
    CHECK(fmt(b, sizeof b, "%s|%d|%04x|%.2f|%g", g, d) == 22 && !strcmp(b, "abc|-7|beef|1.50|-2.25"),
          "printf mixes integer and float arguments");
    CHECK(fmt(b, sizeof b, "%s %d %d %d %d %d %d %d %d %d", g, NULL) > 0 && strstr(b, " 5 6 7 8 9"),
          "printf reads stack arguments past the registers");
    CHECK(fmt(b, 4, "%s%s", (uint64_t[10]){ g[0], g[0] }, NULL) == 6 && !strcmp(b, "abc"), "printf truncates and returns full length");
    uint16_t w[] = { 'h', 'i', 0 };
    g[0] = (uint64_t)(uintptr_t)w;
    CHECK(fmt(b, sizeof b, "%ls", g, NULL) == 2 && !strcmp(b, "hi"), "printf handles 16-bit wide strings");
    int x = 0; float y = 0; char s[8] = "";
    uint64_t sg[10] = { (uint64_t)(uintptr_t)&x, (uint64_t)(uintptr_t)&y, (uint64_t)(uintptr_t)s };
    Wd2VaFrame fr;
    wd2_va_from_call(&fr, sg, NULL, sg + 6, 0);
    CHECK(wd2_scan_va("-12 0.5 key", "%d %f %7s", &fr.va) == 3 && x == -12 && y == 0.5f && !strcmp(s, "key"), "scanf");
}

static uint64_t cmp_call(uint64_t fn, uint64_t a, uint64_t b) {
    (void)fn;
    int x = *(int*)(uintptr_t)a, y = *(int*)(uintptr_t)b;
    return (uint32_t)((x > y) - (x < y));
}

static void test_libc(void) {
    int v[257], ok = 1;
    unsigned seed = 1;
    for (int i = 0; i < 257; i++) { seed = seed * 1103515245u + 12345u; v[i] = (int)(seed >> 8) - 0x400000; }
    wd2_libc_set_guest_call2(cmp_call);
    wd2_libc_qsort(v, 257, sizeof v[0], 1);
    for (int i = 1; i < 257; i++) ok &= v[i - 1] <= v[i];
    CHECK(ok, "qsort with a guest comparator");
}

/* Orbis wchar_t has 2 bytes, whatever the host uses. */
static void test_wide(void) {
    static const uint16_t font[] = u"Hack Font", *src = u" -42x";
    uint16_t b[16], *end;
    char t[16];
    CHECK(wd2_libc_wcslen(font) == 9 && !wd2_libc_wcscmp(font, u"Hack Font") && wd2_libc_wcscmp(font, u"Hack") > 0 &&
          wd2_libc_wcscmp(u"A", font) < 0, "wide length and compare");
    memset(b, 0xFF, sizeof b);
    CHECK(wd2_libc_wcscpy(b, font) == b && b[9] == 0 && b[10] == 0xFFFF && wd2_libc_wcschr(b, 'F') == b + 5 && !wd2_libc_wcschr(b, 'z') &&
          wd2_libc_wcsstr(b, u"ck F") == b + 2 && !wd2_libc_wcsstr(b, u"Fonts"), "wide copy and search");
    memset(b, 0xFF, sizeof b);
    CHECK(wd2_libc_wcsncpy(b, u"ab", 4) == b && b[1] == 'b' && !b[2] && !b[3] && b[4] == 0xFFFF && wd2_libc_wcstol(src, &end, 10) == -42 && end == src + 4,
          "wide bounded copy and number");
    CHECK(wd2_libc_mbstowcs(b, "\xD0\x96\xE2\x82\xAC\xF0\x9F\x98\x80", 16) == 4 && b[0] == 0x416 && b[1] == 0x20AC && b[2] == 0xD83D && b[3] == 0xDE00 && !b[4] &&
          wd2_libc_wcstombs(t, b, sizeof t) == 9 && !strcmp(t, "\xD0\x96\xE2\x82\xAC\xF0\x9F\x98\x80") && wd2_libc_mbstowcs(NULL, "\xFF", 0) == (size_t)-1,
          "UTF-8 and wide text");
}

static void test_settings(void) {
    Wd2Settings d, s;
    wd2_settings_defaults(&d);
    memset(&s, 0, sizeof s);
    CHECK(wd2_settings_load(&s, WD2_SETTINGS_TEMPLATE, stderr) == 0 && s.handheld.width == d.handheld.width &&
          s.handheld.height == d.handheld.height && s.docked.width == d.docked.width && s.docked.height == d.docked.height &&
          s.fps_limit == d.fps_limit && s.vsync == d.vsync && s.upscale == d.upscale && s.textures == d.textures &&
          s.shadows == d.shadows && s.anisotropy == d.anisotropy, "settings template holds the defaults");
    FILE* f = fopen("wd2_smoke.ini", "wb");
    fputs("\xEF\xBB\xBF[Display]\r\nresolution_handheld=960x540 ; comment\r\nresolution_docked = 4000x9\r\n"
          "fps_limit = 45\r\nvsync = OFF\r\n[graphics]\r\nanisotropy = 3\r\ntextures = high\r\nnonsense\r\nshadows=low", f);
    fclose(f);
    wd2_settings_defaults(&s);
    CHECK(wd2_settings_load(&s, "wd2_smoke.ini", NULL) == 4, "bad settings are counted");
    remove("wd2_smoke.ini");
    CHECK(wd2_settings_resolution(&s, false).width == 960 && wd2_settings_resolution(&s, false).height == 540 && !s.vsync &&
          s.textures == WD2_QUALITY_HIGH && s.shadows == WD2_QUALITY_LOW, "good settings are applied");
    CHECK(wd2_settings_resolution(&s, true).width == 1920 && s.fps_limit == 30 && s.anisotropy == 4, "bad settings keep the old value");
    CHECK(wd2_settings_load(&s, "no_such_file.ini", NULL) == -1, "missing settings file is reported");
}

static void test_files(void) {
    char p[256];
    uint8_t st[120];
    wd2_vfs_mount("/app0", ".");
    CHECK(wd2_vfs_resolve("/app0/data_orbis/a.dat", p, sizeof p) && !strcmp(p, "./a.dat"), "data path mapping");
    CHECK(!wd2_vfs_resolve_write("/app0/data_orbis/a.dat", p, sizeof p), "game data is read-only");
    CHECK(!wd2_vfs_resolve("/savedata0/../../x", p, sizeof p), "parent traversal rejected");
    CHECK(wd2_vfs_resolve_write("/savedata0/x", p, sizeof p) && strstr(p, "/savedata0/x"), "savedata goes to the user root");
    FILE* f = fopen("wd2_smoke.tmp", "wb");
    if (f) { fwrite("12345", 1, 5, f); fclose(f); }
    int64_t size = 0;
    CHECK(wd2_kernel_stat("/app0/data_orbis/wd2_smoke.tmp", (void*)st) == 0 && (memcpy(&size, st + 72, 8), size == 5),
          "st_size lives at offset 72");
    CHECK(wd2_kernel_open("/app0/data_orbis/wd2_smoke.tmp", 0x601, 0777) < 0, "opening game data for writing fails");
    remove("wd2_smoke.tmp");
}

static struct { void* cb; void* ctx; SceFiosOp op; int32_t event, err; int count; } g_post;
static void fake_poster(void* cb, void* ctx, SceFiosOp op, int32_t event, int32_t err) {
    g_post.cb = cb; g_post.ctx = ctx; g_post.op = op; g_post.event = event; g_post.err = err; g_post.count++;
    /* The guest callback deletes its op, so the lock must be free here. */
    sceFiosOpDelete(op);
}

static void test_fios_callback(void) {
    FILE* f = fopen("wd2_smoke.tmp", "wb");
    if (f) { fwrite("0123456789", 1, 10, f); fclose(f); }
    SceFiosFH fh = -1;
    char buf[4] = { 0 };
    int ctx = 0;
    SceFiosOpAttr attr;
    memset(&attr, 0, sizeof attr);
    attr.pCallback = buf; /* any non-NULL value: the fake poster does not call it */
    attr.pCallbackContext = &ctx;
    wd2_fios_set_callback_poster(fake_poster);
    CHECK(sceFiosFHOpenSync(NULL, &fh, "/app0/data_orbis/wd2_smoke.tmp", NULL) == 0, "fios opens the file");
    SceFiosOp op = sceFiosFHPread(&attr, fh, buf, 3, 4);
    CHECK(op > 0 && !memcmp(buf, "456", 3), "fios pread data");
    CHECK(g_post.count == 1 && g_post.cb == (void*)buf && g_post.ctx == &ctx && g_post.op == op &&
          g_post.event == SCE_FIOS_OPEVENT_COMPLETE && g_post.err == 0, "fios pread posts its completion callback");
    CHECK(sceFiosOpWait(op) < 0, "callback may delete its op");
    op = sceFiosFHPread(NULL, fh, buf, 3, 0);
    CHECK(op > 0 && g_post.count == 1 && sceFiosOpGetActualCount(op) == 3, "no callback without an attribute");
    sceFiosOpDelete(op);
    sceFiosFHCloseSync(NULL, fh);
    wd2_fios_set_callback_poster(NULL);
    remove("wd2_smoke.tmp");
}

static volatile uint32_t g_mem[64];
static int mem_check(uint64_t a, uint64_t n) {
    (void)n;
    return a != 0xDEAD0000u;
}
/* Waits up to a second for the GPU thread. */
static int gpu_wrote(volatile uint32_t* p, uint32_t v) {
    for (int i = 0; i < 1000 && *p != v; i++) nanosleep(&(struct timespec){ 0, 1000000 }, NULL);
    return *p == v;
}
#define PKT(op, n) (0xC0000000u | ((uint32_t)(n) - 1) << 16 | (uint32_t)(op) << 8)
#define LO(p) (uint32_t)(uintptr_t)(p)
#define HI(p) (uint32_t)((uint64_t)(uintptr_t)(p) >> 32)

static void test_gpu(void) {
    static uint32_t dcb[256], ib[16], ring[64] __attribute__((aligned(256)));
    uint32_t n = 0, bytes, regs[2] = { 1, 2 };
    uint64_t addr = (uintptr_t)dcb;
    wd2_gpu_set_memory_check(mem_check);

    CHECK(wd2_gnm_emit(dcb, 9, WD2_GNM_DRAW, regs, 2) && dcb[0] == PKT(0x10, 8) && !dcb[8], "gnm call packet fills its size");
    CHECK(!wd2_gnm_emit(dcb, 3, WD2_GNM_DRAW, regs, 2), "gnm call packet rejects a short buffer");
    n = 9;
    /* An indirect buffer that writes mem[0], then an end-of-pipe label. */
    uint32_t w[] = { PKT(0x37, 4), 5u << 8, LO(&g_mem[0]), HI(&g_mem[0]), 0x1234 };
    memcpy(ib, w, sizeof w);
    uint32_t a[] = { PKT(0x3F, 3), LO(ib), HI(ib), 5,
                     PKT(0x47, 5), 0x500, LO(&g_mem[2]), HI(&g_mem[2]) | 2u << 29, 7, 8 };
    memcpy(dcb + n, a, sizeof a); n += 10;
    /* Wait for mem[4] == 1, then write mem[5]. */
    uint32_t b[] = { PKT(0x3C, 6), 0x13, LO(&g_mem[4]), HI(&g_mem[4]), 1, ~0u, 10,
                     PKT(0x37, 4), 5u << 8, LO(&g_mem[5]), HI(&g_mem[5]), 9 };
    memcpy(dcb + n, b, sizeof b); n += 12;
    bytes = n * 4;
    CHECK(wd2_gpu_submit(1, &addr, &bytes), "gpu accepts a command buffer");
    CHECK(gpu_wrote(&g_mem[2], 7) && g_mem[3] == 8 && g_mem[0] == 0x1234, "gpu runs indirect buffers and labels");
    nanosleep(&(struct timespec){ 0, 20000000 }, NULL);
    CHECK(g_mem[5] == 0, "gpu blocks on a memory wait");
    g_mem[4] = 1;
    CHECK(gpu_wrote(&g_mem[5], 9), "gpu resumes after the wait");

    /* Compute ring: a write, then wrap around to a second one. */
    int q = wd2_gpu_map_compute((uintptr_t)ring, 64, (uintptr_t)&g_mem[8]);
    uint32_t r1[] = { PKT(0x37, 4), 5u << 8, LO(&g_mem[9]), HI(&g_mem[9]), 1, PKT(0x10, 58) };
    uint32_t r2[] = { PKT(0x37, 4), 5u << 8, LO(&g_mem[9]), HI(&g_mem[9]), 2 };
    memcpy(ring, r1, sizeof r1);
    CHECK(q > 0 && wd2_gpu_dingdong(q, 64) && gpu_wrote(&g_mem[9], 1), "compute ring runs");
    memcpy(ring, r2, sizeof r2);
    CHECK(wd2_gpu_dingdong(q, 5) && gpu_wrote(&g_mem[9], 2) && gpu_wrote(&g_mem[8], 5), "compute ring wraps");

    /* Two frames per buffer: each waits for its buffer to leave the screen. */
    static uint32_t frame[4][16];
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t f[2] = { 1, i & 1 };
        wd2_gnm_emit(frame[i], 7, WD2_GNM_WAIT_FLIP_DONE, f, 2);
        uint32_t l[] = { PKT(0x37, 4), 5u << 8, LO(&g_mem[12]), HI(&g_mem[12]), i + 1 };
        memcpy(frame[i] + 7, l, sizeof l);
        addr = (uintptr_t)frame[i];
        bytes = 12 * 4;
        wd2_gpu_submit(1, &addr, &bytes);
        wd2_gpu_submit_flip((int32_t)(i & 1), 0);
    }
    CHECK(gpu_wrote(&g_mem[12], 4), "flips release their buffers");

    Wd2GpuStats before, after;
    wd2_gpu_get_stats(&before);
    static uint32_t bad[] = { PKT(0x37, 4), 5u << 8, 0xDEAD0000u, 0, 1, 0x7FFF0000u };
    addr = (uintptr_t)bad;
    bytes = sizeof bad;
    wd2_gpu_submit(1, &addr, &bytes);
    for (int i = 0; i < 1000; i++) {
        wd2_gpu_get_stats(&after);
        if (after.bad >= before.bad + 2) break;
        nanosleep(&(struct timespec){ 0, 1000000 }, NULL);
    }
    CHECK(after.bad == before.bad + 2 && after.draws == 1, "bad address and packet are refused");
}

/* Every element of a layer needs its own place inside the layer. */
static void test_tiling(void) {
    bool unique = true, inside = true, same = true;
    for (uint32_t bytes = 1; bytes <= 16; bytes *= 2)
        for (int tile = WD2_TILE_1D; tile <= WD2_TILE_2D; tile++) {
            Wd2TileLevel l[3];
            wd2_tile_levels(500, 300, 0, 2, 3, bytes, (Wd2Tile)tile, l);
            uint8_t *used = calloc(1, l[0].layer_bytes), *src = malloc(l[0].layer_bytes), *dst = malloc(500 * 300 * bytes);
            for (uint64_t i = 0; i < l[0].layer_bytes; i++) src[i] = (uint8_t)(i * 7 + i / 251);
            wd2_tile_read(&l[0], bytes, false, 1, src, dst);
            for (uint32_t y = 0; y < l[0].h; y++)
                for (uint32_t x = 0; x < l[0].w; x++) {
                    uint64_t o = wd2_tile_offset(&l[0], bytes, false, 1, x, y);
                    if (o + bytes > l[0].layer_bytes) { inside = false; continue; }
                    if (used[o]++) unique = false;
                    /* wd2_tile_offset() is only exact for tiles that fit one interleave */
                    if (bytes <= 4 && memcmp(dst + (y * 500ull + x) * bytes, src + o, bytes)) same = false;
                }
            free(used); free(src); free(dst);
        }
    CHECK(inside, "tiled elements stay inside their layer");
    CHECK(unique, "tiled elements do not overlap");
    CHECK(same, "detiling follows the element offsets");
    Wd2TileLevel fb;
    wd2_tile_levels(1920, 1080, 1920, 1, 1, 4, WD2_TILE_2D, &fb);
    CHECK(fb.pitch == 1920 && fb.rows == 1088, "display buffer padding");
    wd2_tile_levels(2880, 1088, 2880, 1, 1, 1, WD2_TILE_LINEAR, &fb);
    CHECK(fb.pitch == 2880 && fb.layer_bytes == 2880 * 1088, "explicit linear pitch is not padded");
}

static bool shader_read(uint64_t a, void* dst, uint32_t n) { memcpy(dst, (const void*)(uintptr_t)a, n); return true; }
static void test_shader(void) {
    static uint32_t data[512];
    static Wd2GcnOutput out;
    const uint32_t code[] = {
        0xC20404FF, 0x113,      /* s_buffer_load_dword s8, s[4:7], dword 0x113 */
        0xD3020001, 0x20000100, /* v_mov_b32_e64 v1, -v0 */
        0xBF810000 };
    Wd2GcnInput in = { .stage = WD2_GCN_CS, .code = (uint64_t)(uintptr_t)code, .rsrc2 = 16 << 1, .threads = { 64, 1, 1 }, .read = shader_read };
    in.user[4] = (uint32_t)(uintptr_t)data;
    in.user[5] = (uint32_t)((uint64_t)(uintptr_t)data >> 32) | 16u << 16;
    in.user[6] = 128;
    bool ok = wd2_gcn_translate(&in, &out);
    CHECK(ok && !out.error[0] && out.res_count == 1 && out.res[0].desc[0] == in.user[4], "shader translates with its buffer");
    CHECK(ok && strstr(out.glsl, "t0=275u;"), "literal scalar offsets count dwords");
    CHECK(ok && strstr(out.glsl, "(-F(v"), "a move can negate");
    free(out.glsl);
}

static void test_pad(void) {
    uint8_t d[WD2_PAD_DATA_SIZE + 1], info[WD2_PAD_INFO_SIZE + 1];
    uint32_t buttons;
    memset(d, 0xAA, sizeof d);
    memset(info, 0xAA, sizeof info);
    const int32_t h = wd2_pad_open(0x10000000, 0, 0);
    CHECK(h > 0 && wd2_pad_open(0x10000000, 0, 1) < 0 && wd2_pad_read_state(h + 1, d) < 0, "one pad per user");
    CHECK(wd2_pad_read_state(h, d) == 0 && !d[0x4C] && d[4] == 128 && d[7] == 128, "no backend means no controller");
    CHECK(!wd2_pad_set_script("12") && !wd2_pad_set_script("0:zz") && !wd2_pad_set_script("0:4000:5x"), "bad pad scripts are refused");
    CHECK(wd2_pad_set_script("0:4100:60000,3600000:8"), "pad script is accepted");
    CHECK(wd2_pad_read_state(h, d) == 0 && (memcpy(&buttons, d, 4), buttons == (WD2_PAD_CROSS | WD2_PAD_L2)) && d[8] == 255 && d[9] == 0 && d[0x4C] == 1, "scripted buttons arrive");
    CHECK(wd2_pad_info(h, info) == 0 && info[12] == 1 && d[WD2_PAD_DATA_SIZE] == 0xAA && info[WD2_PAD_INFO_SIZE] == 0xAA, "pad structures keep their size");
}

static void push_stick(Wd2PadInput* in) { *in = (Wd2PadInput){ .connected = true, .lx = -32767, .ly = 32767, .rx = 32767, .ry = -32768 }; }
static void test_pad_sticks(void) {
    static const Wd2PadBackend backend = { push_stick, NULL };
    uint8_t d[WD2_PAD_DATA_SIZE];
    wd2_pad_set_backend(&backend);
    CHECK(wd2_pad_read_state(1, d) == 0 && d[4] == 1 && d[5] == 1 && d[6] == 255 && d[7] == 255, "stick axes: up is small, right is large");
    wd2_pad_set_backend(NULL);
}

/* A guest streambuf: overflow appends, underflow / uflow read. */
typedef struct { const uint64_t* vptr; char text[64]; unsigned at; } FakeBuf;
static uint64_t fake_overflow(uint64_t b, uint64_t c) { FakeBuf* f = (FakeBuf*)(uintptr_t)b; if (f->at > 60) return ~0ull; f->text[f->at++] = (char)c; f->text[f->at] = 0; return c; }
static uint64_t fake_underflow(uint64_t b, uint64_t c) { FakeBuf* f = (FakeBuf*)(uintptr_t)b; (void)c; return f->text[f->at] ? (uint8_t)f->text[f->at] : ~0ull; }
static uint64_t fake_uflow(uint64_t b, uint64_t c) { uint64_t r = fake_underflow(b, c); if (r != ~0ull) ((FakeBuf*)(uintptr_t)b)->at++; return r; }
static uint64_t fake_call2(uint64_t fn, uint64_t a, uint64_t b) { return ((uint64_t (*)(uint64_t, uint64_t))(uintptr_t)fn)(a, b); }
static uint32_t g_ios[16];
static void ios_set(uint32_t flags, uint32_t precision, uint32_t width) { g_ios[6] = flags; g_ios[7] = precision; g_ios[8] = width; }

static void test_number_facets(void) {
    uint64_t vt[16] = { 0 };
    vt[4] = (uint64_t)(uintptr_t)fake_overflow; vt[7] = (uint64_t)(uintptr_t)fake_underflow; vt[8] = (uint64_t)(uintptr_t)fake_uflow;
    FakeBuf b = { vt, "", 0 };
    const uint64_t sb = (uint64_t)(uintptr_t)&b;
    uint32_t state = 0, v32 = 0;
    uint16_t v16 = 0;
    wd2_libc_data_set_guest_call2(fake_call2);
#define PUT(call, want) (b.at = 0, b.text[0] = 0, (call) == 0 && !strcmp(b.text, want) && g_ios[8] == 0)
#define GET(str, out) (strcpy(b.text, str), b.at = 0, state = 0, wd2_num_get_int(sb, g_ios, &state, &out, sizeof out))
    ios_set(0x10, 6, 6);
    CHECK(PUT(wd2_num_put_int(sb, g_ios, '.', (uint64_t)-42, true), "...-42"), "num_put pads on the left");
    ios_set(0x18, 6, 6);
    CHECK(PUT(wd2_num_put_int(sb, g_ios, '0', (uint64_t)-42, true), "-00042"), "num_put pads after the sign");
    ios_set(0x40 | 0x80 | 2, 6, 6);
    CHECK(PUT(wd2_num_put_int(sb, g_ios, ' ', 0xBEEF, false), "0xbeef"), "num_put hexadecimal with a base");
    ios_set(0x1000, 2, 0);
    CHECK(PUT(wd2_num_put_double(sb, g_ios, ' ', 3.14159), "3.14"), "num_put fixed precision");
    ios_set(0, 0, 0);
    CHECK(PUT(wd2_num_put_double(sb, g_ios, ' ', 0.5), "0.5"), "num_put default format");
    ios_set(0x10, 6, 0);
    GET("1234 x", v32);
    CHECK(v32 == 1234 && state == 0 && b.at == 4, "num_get stops after the number");
    GET("70000", v16);
    CHECK(v16 == 65535 && (state & 2), "num_get reports overflow");
    v32 = 7;
    GET("abc", v32);
    CHECK((state & 2) && v32 == 7, "num_get fails without digits");
    ios_set(0x40, 6, 0);
    GET("0xFF", v32);
    CHECK(v32 == 255 && state == 1, "num_get hexadecimal up to the end");
#undef PUT
#undef GET
    wd2_libc_data_set_guest_call2(NULL);
}

static void test_libc_objects(void) {
    uint64_t method[WD2_FACET_METHODS];
    for (int i = 0; i < WD2_FACET_METHODS; i++) method[i] = 0x1000 + 16 * (uint64_t)i;
    wd2_libc_data_init(method);
    const uint64_t* loc = (const uint64_t*)(uintptr_t)wd2_libc_data_address("Qoo175Ig+-k");
    const uint64_t* imp = (const uint64_t*)(uintptr_t)loc[0];
    CHECK(loc[0] == wd2_libc_global_locale() && ((const uint64_t*)(uintptr_t)imp[0])[2] == method[WD2_FACET_NOP] && imp[3] == 0, "the classic locale is a real object");
    CHECK(((const uint64_t*)(uintptr_t)wd2_libc_data_address("1kZFcktOm+s"))[2 + 9] == method[WD2_FACET_PUT_DOUBLE], "vtable of num_put");
    CHECK(wd2_libc_data_address("unknown data") == wd2_libc_data_address("unknown data") && *(uint64_t*)(uintptr_t)wd2_libc_data_address("unknown data") == 0, "unknown data symbols get zeroed memory");
    wd2_libc_syslock(); wd2_libc_syslock(); wd2_libc_sysunlock(); wd2_libc_sysunlock();
    int64_t t = 86400 + 3661;
    int tm[16] = { 0 };
    CHECK(wd2_libc_time_s(&t, tm, 0) == tm && tm[0] == 1 && tm[1] == 1 && tm[2] == 1 && tm[3] == 2 && tm[5] == 70, "gmtime_s fills the caller's structure");
}

static void test_save_data(void) {
    uint8_t in[32], out[32];
    uint64_t setup[8] = { 0, 4096 }, result[3];
    uint64_t piece[8] = { (uint64_t)(uintptr_t)in, sizeof in, 100 }, io[8] = { 0, (uint64_t)(uintptr_t)piece };
    for (int i = 0; i < 32; i++) in[i] = (uint8_t)(i * 7 + 1);
    CHECK(wd2_save_get(io) < 0, "save data needs a setup first");
    CHECK(wd2_save_setup(setup, result) == 0 && wd2_save_setup(setup, result) == 0 && result[0] == 4096, "save data setup");
    CHECK(wd2_save_set(io) == 0, "save data is stored");
    piece[0] = (uint64_t)(uintptr_t)out;
    CHECK(wd2_save_get(io) == 0 && !memcmp(in, out, sizeof in), "save data reads back");
    piece[2] = 4090;
    CHECK(wd2_save_get(io) < 0 && wd2_save_set(io) < 0, "save data outside the block is refused");
}

int main(void) {
    test_vmem();
    test_format();
    test_libc();
    test_files();
    test_wide();
    test_settings();
    test_fios_callback();
    test_gpu();
    test_tiling();
    test_shader();
    test_pad();
    test_pad_sticks();
    test_number_facets();
    test_libc_objects();
    test_save_data();
    printf("\n%s: %d checks, %d failed\n", g_failures ? "FAILED" : "PASSED", g_checks, g_failures);
    return g_failures != 0;
}
