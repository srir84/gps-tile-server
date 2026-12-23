/* render.h: draws one map tile (DESIGN §5.5): counts the points in each of its 256 × 256 pixels, colors
 * each count on a log scale fixed per zoom (the densest pixel in the header = the top color), and
 * encodes the picture as an 8-bit indexed PNG (PLTE+tRNS, RGBA fallback above 255 colors). Empty pixels are transparent. */
#ifndef RENDER_H
#define RENDER_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include "tilefile.h"

#define RENDER_SIDE 256
#define RENDER_PIXELS (RENDER_SIDE * RENDER_SIDE)
#define RENDER_ABI_TAG "gpstiles-png-v2:idx=rle1-w15-m8,rgba=def1-w15-m8,plte=raster"

/* Stable header-only ABI tag describing PNG encoding strategy/parameters (Step 27).
 * Defined inline here so Step 13's cross-build against Step 12's src/render.c keeps linking cleanly. */
static inline const char *render_abi(void)
{
    return RENDER_ABI_TAG;
}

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

/* Added before a color is rounded: what lies exactly between two goes up, whatever the last bit of a logarithm is on this computer.
 * The map page (www/app.js) paints with the same rule. */
#define RENDER_HALF_UP 1e-9

/* The color of a pixel with `count` points when the densest pixel at its zoom has `max` points:
 * t = ln(count) / ln(max) (1 if max ≤ 1, at most 1), mapped from magenta (t = 0) to pale yellow
 * (t = 1) through 5 evenly spaced color stops, each channel rounded half up. Opaque; count 0 → fully
 * transparent. */
void render_color(uint64_t count, uint64_t max, unsigned char rgba[4]);

/* Colors `counts` with render_color and encodes them as an 8-bit indexed PNG (PLTE + tRNS, automatic
 * 32-bit RGBA fallback above 255 distinct non-empty colors). Returns 0 with *png (to free) and *size,
 * or -1 if out of memory. */
int render_png(const uint64_t counts[RENDER_PIXELS], uint64_t max, unsigned char **png, size_t *size);

/* render_count_checked then render_png with the header's densest pixel at `zoom`. *points = the
 * points in the tile. Returns RENDER_OK (0), or a negative enum render_status on bad tile, OOM,
 * or corrupt/I/O data error. */
int render_tile(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y, unsigned char **png, size_t *size,
                uint64_t *points);

/* Time-filtered variants (Step 21): inclusive closed interval [t0, t1] over quantized timestamps.
 * Colors always use the dataset's unfiltered max_pixel_count[zoom] so density stays comparable
 * across time windows. Defined inline here over tilefile_tile_counts_time + render_png so step 13's
 * cross-build against step 12's src/render.c keeps linking cleanly. */
static inline int render_count_checked_time(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y,
                                            int64_t t0, int64_t t1, uint64_t counts[RENDER_PIXELS],
                                            uint64_t *points_out)
{
    return tilefile_tile_counts_time(tf, zoom, x, y, t0, t1, counts, points_out);
}

static inline int render_tile_time_max(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y,
                                       int64_t t0, int64_t t1, uint64_t max_override, unsigned char **png, size_t *size,
                                       uint64_t *points)
{
    if (tf == NULL || png == NULL || size == NULL || points == NULL || zoom > GEO_MAX_ZOOM ||
        ((uint64_t)x >> zoom) != 0u || ((uint64_t)y >> zoom) != 0u || !tilefile_has_time(tf))
        return RENDER_BAD_TILE;
    int owned = 0;
    uint64_t *counts = tilefile_counts_acquire(&owned);
    if (counts == NULL)
        return RENDER_NO_MEMORY;
    int status = render_count_checked_time(tf, zoom, x, y, t0, t1, counts, points);
    uint64_t scale = max_override > 0u ? max_override : tf->header.max_pixel_count[zoom];
    if (status == RENDER_OK && render_png(counts, scale, png, size) != 0)
        status = RENDER_NO_MEMORY;
    tilefile_counts_release(counts, owned);
    return status;
}

static inline int render_tile_time(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y,
                                   int64_t t0, int64_t t1, unsigned char **png, size_t *size, uint64_t *points)
{
    return render_tile_time_max(tf, zoom, x, y, t0, t1, 0u, png, size, points);
}

/* Explicit-max unfiltered tile render (Step 28, opt-in ?max=N). Uses tilefile_tile_counts_v2 on .gpt2
 * and Step 4/12's render_count + render_png on v1 .gpt so Step 13's cross-build against Step 12's
 * src/render.c (which lacks render_count_checked) keeps linking cleanly. */
static inline int render_tile_max(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y,
                                  uint64_t max_override, unsigned char **png, size_t *size, uint64_t *points)
{
    if (tf == NULL || png == NULL || size == NULL || points == NULL || zoom > GEO_MAX_ZOOM ||
        ((uint64_t)x >> zoom) != 0u || ((uint64_t)y >> zoom) != 0u)
        return RENDER_BAD_TILE;
    if (max_override == 0u)
        return render_tile(tf, zoom, x, y, png, size, points);
    int owned = 0;
    uint64_t *counts = tilefile_counts_acquire(&owned);
    if (counts == NULL)
        return RENDER_NO_MEMORY;
    int status = RENDER_OK;
    if (tf->format == TILEFILE_FORMAT_V2) {
        status = tilefile_tile_counts_v2(tf, zoom, x, y, counts, points);
    } else {
        *points = render_count(tf, zoom, x, y, counts);
    }
    if (status == RENDER_OK && render_png(counts, max_override, png, size) != 0)
        status = RENDER_NO_MEMORY;
    tilefile_counts_release(counts, owned);
    return status;
}

#endif
