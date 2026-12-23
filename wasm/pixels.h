/* pixels.h: how many points are in each pixel of the tiles that were asked for last, of datasets on a server (step 45). The page's
 * view, and a pixel under the mouse, are boxes of whole pixels: their points can be counted in tiles that are here already. The
 * edges of a box among the points themselves would have to be fetched first, megabytes for a view of a big dataset. */
#ifndef PIXELS_H
#define PIXELS_H

#include <stdint.h>

#include "area.h"
#include "render.h"

struct pixels_source {
    void *owner;
    /* Counts a tile's points as tilefile_tile_counts_v2() does; a filter for time if has_time. Not 0: an error of its own. */
    int (*tile)(void *owner, unsigned z, uint32_t x, uint32_t y, int has_time, int64_t t0, int64_t t1,
                uint64_t counts[RENDER_PIXELS], uint64_t *points);
};

/* The same as s->tile(), but remembers the last tiles of all owners. */
int pixels_tile(const struct pixels_source *s, unsigned z, uint32_t x, uint32_t y, int has_time, int64_t t0, int64_t t1,
                uint64_t counts[RENDER_PIXELS], uint64_t *points);
/* Counts the points in a box: 1. 0 if it doesn't consist of whole pixels of a few tiles, or an error of s->tile() in *err: -1. */
int pixels_count(const struct pixels_source *s, const struct area_box *box, int has_time, int64_t t0, int64_t t1,
                 uint64_t *found, int *err);
void pixels_forget(const void *owner);

#endif
