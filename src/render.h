/* render.h: draws one map tile (DESIGN §5.5): counts the points in each of its 256 × 256 pixels, colors
 * each count on a log scale fixed per zoom (the densest pixel in the header = the top color), and
 * encodes the picture as a PNG with zlib. An empty pixel is transparent. */
#ifndef RENDER_H
#define RENDER_H

#include <stddef.h>
#include <stdint.h>

#include "tilefile.h"

#define RENDER_SIDE 256
#define RENDER_PIXELS (RENDER_SIDE * RENDER_SIDE)

enum render_status {
    RENDER_OK = 0,
    RENDER_BAD_TILE = -1,   /* zoom > GEO_MAX_ZOOM or x, y >= 2^zoom */
    RENDER_NO_MEMORY = -2,  /* out of memory */
    RENDER_DATA_ERROR = -3, /* corrupt .gpt2 block/pyramid */
    RENDER_IO_ERROR = -4    /* pread I/O error */
};

/* Checked pixel count of tile zoom/x/y into counts[py * 256 + px] and total into *points_out.
 * Returns RENDER_OK, or a negative enum render_status on invalid tile, OOM, or corrupt/IO error. */
int render_count_checked(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y,
                         uint64_t counts[RENDER_PIXELS], uint64_t *points_out);

/* Unchecked v1-compatible wrapper returning the point count (0 on error). */
uint64_t render_count(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y, uint64_t counts[RENDER_PIXELS]);

/* The color of a pixel with `count` points when the densest pixel at its zoom has `max` points:
 * t = ln(count) / ln(max) (1 if max ≤ 1, at most 1), mapped from magenta (t = 0) to pale yellow
 * (t = 1) through 5 evenly spaced color stops, each channel rounded half up. Opaque; count 0 → fully
 * transparent. */
void render_color(uint64_t count, uint64_t max, unsigned char rgba[4]);

/* Colors `counts` with render_color and encodes them as an RGBA PNG. Returns 0 with *png (to free) and
 * *size, or -1 if out of memory. */
int render_png(const uint64_t counts[RENDER_PIXELS], uint64_t max, unsigned char **png, size_t *size);

/* render_count_checked then render_png with the header's densest pixel at `zoom`. *points = the
 * points in the tile. Returns RENDER_OK (0), or a negative enum render_status on bad tile, OOM,
 * or corrupt/I/O data error. */
int render_tile(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y, unsigned char **png, size_t *size,
                uint64_t *points);

#endif
