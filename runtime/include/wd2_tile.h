#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Tiled surface layout of the GCN2 GPU (8 pipes, 16 banks). An element is a
 * pixel, or a 4x4 block for block-compressed formats. */
#ifdef __cplusplus
extern "C" {
#endif

typedef enum Wd2Tile { WD2_TILE_LINEAR, WD2_TILE_1D, WD2_TILE_2D } Wd2Tile;
typedef struct Wd2TileLevel {
    uint64_t offset;            /* from the surface base, first layer */
    uint64_t layer_bytes;       /* distance between layers */
    uint32_t w, h;              /* elements in use */
    uint32_t pitch, rows;       /* padded elements */
    Wd2Tile tile;
} Wd2TileLevel;

/* Tile mode index of an image descriptor -> layout; `display` selects the
 * scan-out element order. */
Wd2Tile wd2_tile_mode(uint32_t index, bool* display);

/* Fills one entry per level. `pitch` is the pitch of level 0 in elements (0 = unknown). */
void wd2_tile_levels(uint32_t w, uint32_t h, uint32_t pitch, uint32_t layers, uint32_t levels, uint32_t bytes,
                     Wd2Tile tile, Wd2TileLevel* out);

/* Byte offset of element (x, y) in a layer. */
uint64_t wd2_tile_offset(const Wd2TileLevel* level, uint32_t bytes, bool display, uint32_t layer, uint32_t x, uint32_t y);

/* Copies one layer to tightly packed rows. */
void wd2_tile_read(const Wd2TileLevel* level, uint32_t bytes, bool display, uint32_t layer, const void* src, void* dst);

#ifdef __cplusplus
}
#endif
