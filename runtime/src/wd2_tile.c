#include "wd2_tile.h"

#include <string.h>

/* Bank shape for 8, 16, 32, 64 and 128 bits per element. */
static const struct { uint8_t bank_w, bank_h, aspect; } kMacro[5] = {
    { 1, 4, 4 }, { 1, 2, 2 }, { 1, 1, 2 }, { 1, 1, 2 }, { 1, 1, 2 },
};
enum { PIPES = 8, BANKS = 16, INTERLEAVE = 256 };

static uint32_t ilog2(uint32_t v) { return 31u - (uint32_t)__builtin_clz(v); }
static uint32_t pow2up(uint32_t v) { return v <= 1 ? 1 : 1u << (32 - __builtin_clz(v - 1)); }
static uint32_t align(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }

Wd2Tile wd2_tile_mode(uint32_t index, bool* display) {
    *display = index == 9 || index == 10 || index == 11 || index == 12;
    switch (index) {
    case 8: case 31: return WD2_TILE_LINEAR;
    case 5: case 6: case 7: case 9: case 13: case 19: return WD2_TILE_1D;
    default: return WD2_TILE_2D;
    }
}

static void macro_size(uint32_t bytes, uint32_t* w, uint32_t* h) {
    uint32_t k = ilog2(bytes);
    *w = 8u * kMacro[k].bank_w * PIPES * kMacro[k].aspect;
    *h = 8u * kMacro[k].bank_h * BANKS / kMacro[k].aspect;
}

void wd2_tile_levels(uint32_t w, uint32_t h, uint32_t pitch, uint32_t layers, uint32_t levels, uint32_t bytes,
                     Wd2Tile tile, Wd2TileLevel* out) {
    uint32_t mw, mh;
    uint64_t at = 0;
    macro_size(bytes, &mw, &mh);
    for (uint32_t l = 0; l < levels; l++) {
        Wd2TileLevel* o = &out[l];
        o->w = w >> l ? w >> l : 1;
        o->h = h >> l ? h >> l : 1;
        uint32_t p = o->w, r = o->h;
        if (levels > 1) { p = pow2up(w) >> l; r = pow2up(h) >> l; p = p ? p : 1; r = r ? r : 1; }
        if (!l && pitch >= o->w) p = pitch;
        o->tile = tile;
        if (tile == WD2_TILE_2D && (p < mw || r < mh) && l) o->tile = WD2_TILE_1D;
        if (o->tile == WD2_TILE_2D) { p = align(p, mw); r = align(r, mh); }
        else if (o->tile == WD2_TILE_1D) { p = align(p, 8); r = align(r, 8); }
        else if (l || pitch < o->w) p = align(p, 64 > INTERLEAVE / bytes ? 64 : INTERLEAVE / bytes);
        /* else: the GPU takes an explicit linear pitch as it is */
        o->pitch = p;
        o->rows = r;
        o->layer_bytes = ((uint64_t)p * r * bytes + INTERLEAVE - 1) / INTERLEAVE * INTERLEAVE;
        o->offset = at;
        at += o->layer_bytes * layers;
    }
}

/* Position of an element inside its 8x8 tile. */
static uint32_t micro_index(uint32_t x, uint32_t y, uint32_t bytes, bool display) {
    uint32_t x0 = x & 1, x1 = x >> 1 & 1, x2 = x >> 2 & 1, y0 = y & 1, y1 = y >> 1 & 1, y2 = y >> 2 & 1;
    if (display) switch (bytes) {
    case 1: return x0 | x1 << 1 | x2 << 2 | y1 << 3 | y0 << 4 | y2 << 5;
    case 2: return x0 | x1 << 1 | x2 << 2 | y0 << 3 | y1 << 4 | y2 << 5;
    case 4: return x0 | x1 << 1 | y0 << 2 | x2 << 3 | y1 << 4 | y2 << 5;
    case 8: return x0 | y0 << 1 | x1 << 2 | x2 << 3 | y1 << 4 | y2 << 5;
    }
    return x0 | y0 << 1 | x1 << 2 | y1 << 3 | x2 << 4 | y2 << 5;
}

uint64_t wd2_tile_offset(const Wd2TileLevel* l, uint32_t bytes, bool display, uint32_t layer, uint32_t x, uint32_t y) {
    if (l->tile == WD2_TILE_LINEAR) return ((uint64_t)y * l->pitch + x) * bytes;
    uint32_t in_tile = micro_index(x, y, bytes, display) * bytes, tile_bytes = 64 * bytes;
    uint32_t tx = x / 8, ty = y / 8;
    if (l->tile == WD2_TILE_1D) return ((uint64_t)ty * (l->pitch / 8) + tx) * tile_bytes + in_tile;

    uint32_t mw, mh, k = ilog2(bytes);
    macro_size(bytes, &mw, &mh);
#define B(v, n) ((v) >> (n) & 1)
    uint32_t pipe = (B(x, 3) ^ B(y, 3) ^ B(x, 4)) | (B(x, 4) ^ B(y, 4)) << 1 | (B(x, 5) ^ B(y, 5)) << 2;
    uint32_t bx = tx / (kMacro[k].bank_w * PIPES), by = ty / kMacro[k].bank_h;
    uint32_t bank = (B(bx, 0) ^ B(by, 3)) | (B(bx, 1) ^ B(by, 2) ^ B(by, 3)) << 1 |
                    (B(bx, 2) ^ B(by, 1)) << 2 | (B(bx, 3) ^ B(by, 0)) << 3;
#undef B
    bank ^= (BANKS / 2 - 1) * layer & (BANKS - 1);
    uint64_t macro_bytes = (uint64_t)mw * mh * bytes / (PIPES * BANKS); /* per pipe and bank */
    uint64_t macro = (uint64_t)(y / mh) * (l->pitch / mw) + x / mw;
    uint32_t tile_in_bank = (ty % kMacro[k].bank_h) * kMacro[k].bank_w + tx / PIPES % kMacro[k].bank_w;
    uint64_t off = macro * macro_bytes + (uint64_t)tile_in_bank * tile_bytes + in_tile;
    return (off / INTERLEAVE * BANKS + bank) * PIPES * INTERLEAVE + pipe * INTERLEAVE + off % INTERLEAVE;
}

void wd2_tile_read(const Wd2TileLevel* l, uint32_t bytes, bool display, uint32_t layer, const void* src, void* dst) {
    const uint8_t* s = (const uint8_t*)src;
    uint8_t* d = (uint8_t*)dst;
    for (uint32_t y = 0; y < l->h; y++) {
        if (l->tile == WD2_TILE_LINEAR) {
            memcpy(d, s + (uint64_t)y * l->pitch * bytes, (size_t)l->w * bytes);
            d += (size_t)l->w * bytes;
            continue;
        }
        for (uint32_t x = 0; x < l->w; x += 8) {
            /* A row of an 8x8 tile stays inside one tile. */
            uint64_t base = wd2_tile_offset(l, bytes, display, layer, x, y & ~7u);
            uint32_t n = l->w - x < 8 ? l->w - x : 8;
            for (uint32_t c = 0; c < n; c++, d += bytes) {
                uint64_t in_tile = (uint64_t)micro_index(c, y, bytes, display) * bytes;
                /* Tiles above 256 bytes continue in the next interleave of the same pipe and bank. */
                uint64_t o = l->tile == WD2_TILE_1D ? base + in_tile
                           : base + in_tile / INTERLEAVE * INTERLEAVE * PIPES * BANKS + in_tile % INTERLEAVE;
                memcpy(d, s + o, bytes);
            }
        }
    }
}
