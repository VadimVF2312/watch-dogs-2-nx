/*
 * Renderer test: draws a captured frame (wd2_gpu_capture) without the game.
 *
 *   sdmc:/switch/wd2/frame.cap   the capture
 *   sdmc:/switch/wd2/shaders/    compiled shaders, see tools/build_shaders.py
 *   sdmc:/switch/wd2/dump/       if this folder exists, target 0 of every draw goes there
 *
 * Writes replay.log and replay.raw (tools/raw_to_png.py). Plus closes it.
 */
#include "gpu_dk.h"

#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <sys/stat.h>
#include <unistd.h>

#define ROOT "sdmc:/switch/wd2/"
typedef struct Range { uint64_t address; uint32_t dwords, queue; } Range;
typedef struct Span { uint64_t start, end; uint8_t* host; } Span;
static Span g_spans[4096];
static uint32_t g_span_count;

static int next_area(uint64_t from, uint64_t* start, uint64_t* end) {
    for (uint32_t i = 0; i < g_span_count; i++)
        if (g_spans[i].end > from) {
            *start = g_spans[i].start > from ? g_spans[i].start : from;
            *end = g_spans[i].end;
            return 1;
        }
    return 0;
}
static void* host(uint64_t a) {
    for (uint32_t i = 0; i < g_span_count; i++) if (a >= g_spans[i].start && a < g_spans[i].end) return g_spans[i].host + (a - g_spans[i].start);
    return NULL;
}
static bool mapped(uint64_t a, uint64_t n) {
    uint64_t lo, hi;
    return next_area(a, &lo, &hi) && lo <= a && hi - a >= n;
}
static void walk(uint64_t base, uint32_t n, int queue, int depth) {
    if (!mapped(base, 4ull * n) || depth > 4) return;
    const uint32_t* d = host(base);
    for (uint32_t i = 0; i < n;) {
        uint32_t h = d[i], len = 2 + (h >> 16 & 0x3FFF), op = h >> 8 & 255;
        if (h >> 30 == 2) { i++; continue; }
        if (h >> 30 != 3 || i + len > n) return;
        if (op == 0x3F) walk(d[i + 1] | (uint64_t)(d[i + 2] & 0xFFFF) << 32, d[i + 3] & 0xFFFFF, queue, depth + 1);
        else wd2_dk_packet(queue, op, d + i + 1, len - 1);
        i += len;
    }
}

static bool load(const char* path, Range** ranges, uint32_t* count) {
    FILE* f = fopen(path, "rb");
    char magic[8];
    uint32_t buffer;
    if (!f || fread(magic, 1, 8, f) != 8 || memcmp(magic, "WD2CAP1", 8) || fread(count, 4, 1, f) != 1 || fread(&buffer, 4, 1, f) != 1 || *count > 4096) return false;
    Range* r = calloc(*count + 1, sizeof *r);
    if (!r || fread(r, sizeof *r, *count, f) != *count) return false;
    *ranges = r;
    long data = ftell(f);
    uint64_t b[2];
    while (fread(b, 8, 2, f) == 2 && b[1]) {
        uint64_t lo = b[0] & ~0xFFFFull, hi = (b[0] + b[1] + 0xFFFF) & ~0xFFFFull;
        if (g_span_count && lo <= g_spans[g_span_count - 1].end + (4u << 20)) g_spans[g_span_count - 1].end = hi;
        else if (g_span_count < 4096) g_spans[g_span_count++] = (Span){ lo, hi, NULL };
        fseek(f, (long)b[1], SEEK_CUR);
    }
    for (uint32_t i = 0; i < g_span_count; i++) {
        Span* s = &g_spans[i];
        s->host = memalign(0x10000, s->end - s->start);
        if (!s->host) { printf("no memory for %llu MB\n", (unsigned long long)((s->end - s->start) >> 20)); return false; }
        memset(s->host, 0, s->end - s->start);
    }
    fseek(f, data, SEEK_SET);
    while (fread(b, 8, 2, f) == 2 && b[1]) if (fread(host(b[0]), 1, b[1], f) != b[1]) return false;
    fclose(f);
    return true;
}

int main(void) {
    freopen(ROOT "replay.log", "w", stdout);
    setvbuf(stdout, NULL, _IOLBF, 4096);
    dup2(fileno(stdout), fileno(stderr));
    PadState pad;
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);
    Wd2DkConfig cfg = { .next_area = next_area, .host = host, .shader_dir = ROOT "shaders" };
    struct stat st;
    if (!stat(ROOT "dump", &st)) cfg.dump_dir = ROOT "dump";
    wd2_settings_defaults(&cfg.settings);
    wd2_settings_load(&cfg.settings, ROOT "settings.ini", stdout);
    Range* r = NULL;
    uint32_t count = 0;
    bool ok = load(ROOT "frame.cap", &r, &count);
    printf("capture %s: %u command ranges, %u areas\n", ok ? "loaded" : "NOT LOADED", count, g_span_count);
    ok = ok && wd2_dk_init(&cfg);
    if (ok) {
        const u64 t0 = armGetSystemTick();
        for (uint32_t i = 0; i < count; i++) { walk(r[i].address, r[i].dwords, (int)r[i].queue, 0); wd2_dk_sync(); }
        wd2_dk_flip(wd2_dk_last_target());
        printf("first frame: %llu ms\n", (unsigned long long)(armTicksToNs(armGetSystemTick() - t0) / 1000000));
        ok = wd2_dk_save(wd2_dk_last_target(), ROOT "replay.raw") && wd2_dk_save_screen(ROOT "screen.raw");
        const u64 t1 = armGetSystemTick();
        const int again = 20;
        for (int k = 0; k < again; k++) {
            for (uint32_t i = 0; i < count; i++) { walk(r[i].address, r[i].dwords, (int)r[i].queue, 0); wd2_dk_sync(); }
            wd2_dk_flip(wd2_dk_last_target());
        }
        printf("next frames: %.1f ms each\n", (double)armTicksToNs(armGetSystemTick() - t1) / 1e6 / again);
        wd2_dk_dump(stdout);
    }
    printf("REPLAY %s\n", ok ? "DONE" : "FAILED");
    fclose(stdout);
    fsdevCommitDevice("sdmc");
    while (stat(ROOT "auto", &st) && appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
        if (ok) wd2_dk_flip(wd2_dk_last_target());
        else svcSleepThread(16000000);
    }
    return 0;
}
