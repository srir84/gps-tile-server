/* pixels.c: see pixels.h. */
#include <stdlib.h>
#include <string.h>

#include "pixels.h"
#include "remote.h"

#define KEPT 96u        /* tiles, of 256 KB each: a window of 2560 x 1440 pixels has 77 at most */
#define MOST_TILES 200u /* for one box */

struct kept_tile {
    const void *owner;
    uint32_t *counts;
    uint64_t points, used;
    int64_t t0, t1;
    uint32_t x, y;
    unsigned z;
    int has_time;
};

static struct kept_tile kept[KEPT];
static uint64_t now;

static struct kept_tile *find(const void *owner, unsigned z, uint32_t x, uint32_t y, int has_time, int64_t t0, int64_t t1)
{
    for (size_t i = 0u; i < KEPT; i++) {
        struct kept_tile *k = &kept[i];
        if (k->owner == owner && k->z == z && k->x == x && k->y == y && k->has_time == has_time &&
            (!has_time || (k->t0 == t0 && k->t1 == t1))) {
            k->used = ++now;
            return k;
        }
    }
    return NULL;
}

static void keep(const void *owner, unsigned z, uint32_t x, uint32_t y, int has_time, int64_t t0, int64_t t1,
                 const uint64_t counts[RENDER_PIXELS], uint64_t points)
{
    if (remote_noted() != 0u || points > UINT32_MAX)
        return; /* something in it is made up, or a pixel may not fit */
    struct kept_tile *k = &kept[0];
    for (size_t i = 1u; i < KEPT; i++)
        if (kept[i].used < k->used)
            k = &kept[i];
    uint32_t *mem = k->counts != NULL ? k->counts : malloc(RENDER_PIXELS * sizeof *mem);
    if (mem == NULL)
        return;
    for (size_t i = 0u; i < RENDER_PIXELS; i++)
        mem[i] = (uint32_t)counts[i];
    *k = (struct kept_tile){.owner = owner, .counts = mem, .points = points, .used = ++now, .t0 = t0, .t1 = t1, .x = x, .y = y,
                            .z = z, .has_time = has_time};
}

void pixels_forget(const void *owner)
{
    for (size_t i = 0u; i < KEPT; i++) {
        if (kept[i].owner == owner) {
            kept[i].owner = NULL;
            kept[i].used = 0u;
        }
    }
}

int pixels_tile(const struct pixels_source *s, unsigned z, uint32_t x, uint32_t y, int has_time, int64_t t0, int64_t t1,
                uint64_t counts[RENDER_PIXELS], uint64_t *points)
{
    const struct kept_tile *k = find(s->owner, z, x, y, has_time, t0, t1);
    if (k != NULL) {
        for (size_t i = 0u; i < RENDER_PIXELS; i++)
            counts[i] = k->counts[i];
        *points = k->points;
        return 0;
    }
    const int rc = s->tile(s->owner, z, x, y, has_time, t0, t1, counts, points);
    if (rc == 0)
        keep(s->owner, z, x, y, has_time, t0, t1, counts, *points);
    return rc;
}

/* The tiles of zoom z that a box touches. */
struct cover {
    uint32_t x0, y0, x1, y1;
    uint64_t n;
};

static struct cover cover_of(const struct area_box *b, unsigned z)
{
    const unsigned shift = 32u - z;
    struct cover c = {0};
    if (z != 0u)
        c = (struct cover){.x0 = b->x0 >> shift, .y0 = b->y0 >> shift, .x1 = b->x1 >> shift, .y1 = b->y1 >> shift};
    c.n = ((uint64_t)(c.x1 - c.x0) + 1u) * ((uint64_t)(c.y1 - c.y0) + 1u);
    return c;
}

static int all_kept(const void *owner, const struct cover *c, unsigned z, int has_time, int64_t t0, int64_t t1)
{
    for (uint32_t y = c->y0; y <= c->y1; y++)
        for (uint32_t x = c->x0; x <= c->x1; x++)
            if (find(owner, z, x, y, has_time, t0, t1) == NULL)
                return 0;
    return 1;
}

int pixels_count(const struct pixels_source *s, const struct area_box *box, int has_time, int64_t t0, int64_t t1,
                 uint64_t *found, int *err)
{
    /* The largest pixels that the box consists of, 2^a units wide, are those of the tiles of zoom 24 - a. Any smaller ones will do
     * as well, so rather take tiles that are here. */
    const uint64_t edges = (uint64_t)box->x0 | box->y0 | ((uint64_t)box->x1 + 1u) | ((uint64_t)box->y1 + 1u);
    unsigned a = 0u;
    while (a < 24u && ((edges >> a) & 1u) == 0u)
        a++;
    unsigned z = 24u - a;
    struct cover c = cover_of(box, z);
    if (c.n > MOST_TILES)
        return 0;
    for (unsigned finer = z; finer <= 24u && finer <= z + 6u; finer++) {
        const struct cover f = cover_of(box, finer);
        if (f.n > MOST_TILES)
            break;
        if (all_kept(s->owner, &f, finer, has_time, t0, t1)) {
            z = finer;
            c = f;
            break;
        }
    }
    const unsigned pixel = 24u - z;
    uint64_t *counts = NULL, sum = 0u;
    *err = 0;
    for (uint32_t y = c.y0; y <= c.y1; y++) {
        for (uint32_t x = c.x0; x <= c.x1; x++) {
            uint64_t points = 0u;
            const struct kept_tile *k = find(s->owner, z, x, y, has_time, t0, t1);
            if (k == NULL) {
                if (counts == NULL && (counts = malloc(RENDER_PIXELS * sizeof *counts)) == NULL)
                    *err = -2;
                else
                    *err = pixels_tile(s, z, x, y, has_time, t0, t1, counts, &points);
                if (*err != 0) {
                    free(counts);
                    return -1;
                }
            }
            const uint64_t left = (uint64_t)x << (pixel + 8u), top = (uint64_t)y << (pixel + 8u), side = UINT64_C(256) << pixel;
            const uint64_t px0 = box->x0 > left ? (box->x0 - left) >> pixel : 0u, py0 = box->y0 > top ? (box->y0 - top) >> pixel : 0u;
            const uint64_t px1 = box->x1 < left + side ? (box->x1 - left) >> pixel : 255u;
            const uint64_t py1 = box->y1 < top + side ? (box->y1 - top) >> pixel : 255u;
            for (uint64_t py = py0; py <= py1; py++)
                for (uint64_t px = px0; px <= px1; px++)
                    sum += k != NULL ? k->counts[py << 8 | px] : counts[py << 8 | px];
        }
    }
    free(counts);
    *found = sum;
    return 1;
}
