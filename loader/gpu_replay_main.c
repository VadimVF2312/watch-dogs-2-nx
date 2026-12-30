/* Replays a frame written by `wd2_host_runner --capture` through the Vulkan
 * renderer and saves the displayed picture. */
#include "gpu_vk.h"

#include <stdlib.h>
#include <string.h>
#include <windows.h>

typedef struct Range { uint64_t address; uint32_t dwords, queue; } Range;
typedef struct Span { uint64_t start, end; } Span;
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
static int mapped(uint64_t a, uint64_t n) {
    uint64_t lo, hi;
    return next_area(a, &lo, &hi) && lo <= a && hi - a >= n;
}

static void walk(uint64_t base, uint32_t n, int queue, int depth) {
    if (!mapped(base, 4ull * n) || depth > 4) return;
    const uint32_t* d = (const uint32_t*)(uintptr_t)base;
    for (uint32_t i = 0; i < n;) {
        uint32_t h = d[i], len = 2 + (h >> 16 & 0x3FFF), op = h >> 8 & 255;
        if (h >> 30 == 2) { i++; continue; }
        if (h >> 30 != 3 || i + len > n) return;
        if (op == 0x3F) walk(d[i + 1] | (uint64_t)(d[i + 2] & 0xFFFF) << 32, d[i + 3] & 0xFFFFF, queue, depth + 1);
        else wd2_vk_packet(queue, op, d + i + 1, len - 1);
        i += len;
    }
}

int main(int argc, char** argv) {
    const char *in = NULL, *out = NULL;
    Wd2VkConfig cfg = { .next_area = next_area };
    int repeat = 1;
    uint64_t show = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--validate")) cfg.validate = true;
        else if (!strcmp(argv[i], "--dump") && i + 1 < argc) cfg.dump_dir = argv[++i];
        else if (!strcmp(argv[i], "--repeat") && i + 1 < argc) repeat = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--show") && i + 1 < argc) show = strtoull(argv[++i], NULL, 0);
        else if (!in) in = argv[i];
        else if (!out) out = argv[i];
    }
    if (!in || !out) {
        fprintf(stderr, "usage: %s CAPTURE OUT.png [--show ADDRESS] [--dump DIR] [--repeat N] [--validate]\n", argv[0]);
        return 2;
    }
    FILE* f = fopen(in, "rb");
    char magic[8];
    uint32_t count, buffer;
    if (!f || fread(magic, 1, 8, f) != 8 || memcmp(magic, "WD2CAP1", 8) || fread(&count, 4, 1, f) != 1 || fread(&buffer, 4, 1, f) != 1 || count > 4096) {
        fprintf(stderr, "%s: not a capture\n", in);
        return 1;
    }
    Range* r = calloc(count + 1, sizeof *r);
    if (!r || fread(r, sizeof *r, count, f) != count) return 1;

    /* Memory goes back to its guest address. Zero pages were not stored, so
     * nearby blocks share one allocation that covers the gaps. */
    long data = ftell(f);
    uint64_t b[2];
    const uint64_t gap = 16u << 20;
    while (fread(b, 8, 2, f) == 2 && b[1]) {
        uint64_t lo = b[0] & ~0xFFFFull, hi = (b[0] + b[1] + 0xFFFF) & ~0xFFFFull;
        if (g_span_count && lo <= g_spans[g_span_count - 1].end + gap) g_spans[g_span_count - 1].end = hi;
        else if (g_span_count < 4096) g_spans[g_span_count++] = (Span){ lo, hi };
        fseek(f, (long)b[1], SEEK_CUR);
    }
    for (uint32_t i = 0; i < g_span_count; i++) {
        Span* s = &g_spans[i];
        if (!VirtualAlloc((void*)(uintptr_t)s->start, s->end - s->start, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {
            fprintf(stderr, "[replay] %#llx+%#llx not available (%lu)\n", (unsigned long long)s->start, (unsigned long long)(s->end - s->start), (unsigned long)GetLastError());
            s->end = s->start;
        }
    }
    fseek(f, data, SEEK_SET);
    while (fread(b, 8, 2, f) == 2 && b[1]) {
        if (!mapped(b[0], b[1])) fseek(f, (long)b[1], SEEK_CUR);
        else if (fread((void*)(uintptr_t)b[0], 1, b[1], f) != b[1]) return 1;
    }
    fclose(f);
    if (!wd2_vk_init(&cfg)) return 1;
    for (int k = 0; k < repeat; k++) {
        for (uint32_t i = 0; i < count; i++) walk(r[i].address, r[i].dwords, (int)r[i].queue, 0);
        wd2_vk_next_frame();
    }
    wd2_vk_dump(stdout);
    uint64_t shown = buffer ? 0x1019800000ull : 0x1019000000ull;
    if (show) shown = show; /* captures of a lifted run have another layout */
    bool ok = wd2_vk_save(shown, out);
    printf("%s %s\n", ok ? "saved" : "NOT SAVED", out);
    return ok ? 0 : 1;
}
