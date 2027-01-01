/* pixels.c: see pixels.h. */
#include "pixels.h"

#include <stdlib.h>

#include "remote.h"
#include "render.h"

#define KEPT 96u        /* tiles, of 256 KB each: a window of 2560 x 1440 pixels has 77 at most */
#define MOST_TILES 200u /* for one box */

struct kept_tile {
    const struct source *src;
    struct measure ask;
    uint32_t *counts;
    uint64_t points, used;
};

static struct kept_tile kept[KEPT];
static uint64_t now;

static struct kept_tile *find(const struct source *src, const struct measure *ask)
{
    for (size_t i = 0u; i < KEPT; i++) {
        struct kept_tile *const k = &kept[i];
        if (k->src == src && k->ask.zoom == ask->zoom && k->ask.x == ask->x && k->ask.y == ask->y && k->ask.has_time == ask->has_time &&
            (!ask->has_time || (k->ask.t0 == ask->t0 && k->ask.t1 == ask->t1))) {
            k->used = ++now;
            return k;
        }
    }
    return NULL;
}

static void keep(const struct source *src, const struct measure *ask, const uint64_t counts[RENDER_PIXELS], uint64_t points)
{
    if (remote_noted() != 0u || points > UINT32_MAX)
        return; /* something in it is made up, or a pixel may not fit */
    struct kept_tile *k = &kept[0];
    for (size_t i = 1u; i < KEPT; i++)
        if (kept[i].used < k->used)
            k = &kept[i];
    uint32_t *const mem = k->counts != NULL ? k->counts : malloc(RENDER_PIXELS * sizeof *mem);
    if (mem == NULL)
        return;
    for (size_t i = 0u; i < RENDER_PIXELS; i++)
        mem[i] = (uint32_t)counts[i];
    *k = (struct kept_tile){.src = src, .ask = *ask, .counts = mem, .points = points, .used = ++now};
}

void pixels_forget(const struct source *src)
{
    for (size_t i = 0u; i < KEPT; i++) {
        if (kept[i].src == src) {
            kept[i].src = NULL;
            kept[i].used = 0u;
        }
    }
}

int remote_tile(const struct source *src, const struct measure *ask, uint64_t *counts, uint64_t *points)
{
    const struct kept_tile *const k = find(src, ask);
    if (k != NULL) {
        for (size_t i = 0u; i < RENDER_PIXELS; i++)
            counts[i] = k->counts[i];
        *points = k->points;
        return AREA_OK;
    }
    struct measured unused = {0};
    char why[ANSWER_WHY];
    const int rc = measure_tile(src->file, src->man, ask, counts, points, &unused, why, sizeof why);
    measured_free(&unused);
    if (rc == AREA_OK)
        keep(src, ask, counts, *points);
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

static int all_kept(const struct source *src, const struct cover *c, struct measure tile)
{
    for (tile.y = c->y0; tile.y <= c->y1; tile.y++)
        for (tile.x = c->x0; tile.x <= c->x1; tile.x++)
            if (find(src, &tile) == NULL)
                return 0;
    return 1;
}

/* How many of the points in a tile are in the box, whose edges lie between pixels of it. */
static uint64_t inside(const struct area_box *box, const struct measure *tile, const struct kept_tile *k, const uint64_t *counts)
{
    const unsigned pixel = 24u - tile->zoom;
    const uint64_t left = (uint64_t)tile->x << (pixel + 8u), top = (uint64_t)tile->y << (pixel + 8u), side = UINT64_C(256) << pixel;
    const uint64_t px0 = box->x0 > left ? (box->x0 - left) >> pixel : 0u, py0 = box->y0 > top ? (box->y0 - top) >> pixel : 0u;
    const uint64_t px1 = box->x1 < left + side ? (box->x1 - left) >> pixel : 255u, py1 = box->y1 < top + side ? (box->y1 - top) >> pixel : 255u;
    uint64_t sum = 0u;
    for (uint64_t py = py0; py <= py1; py++)
        for (uint64_t px = px0; px <= px1; px++)
            sum += k != NULL ? k->counts[py << 8 | px] : counts[py << 8 | px];
    return sum;
}

int remote_count(const struct source *src, const struct measure *ask, uint64_t *points)
{
    const struct area_box *const box = ask->box;
    if (box == NULL || ask->where != NULL)
        return REMOTE_ASK;
    /* The largest pixels that the box consists of, 2^a units wide, are those of the tiles of zoom 24 - a. Any smaller ones will do
     * as well, so rather take tiles that are here. */
    const uint64_t edges = (uint64_t)box->x0 | box->y0 | ((uint64_t)box->x1 + 1u) | ((uint64_t)box->y1 + 1u);
    unsigned a = 0u;
    while (a < 24u && ((edges >> a) & 1u) == 0u)
        a++;
    struct measure tile = {.zoom = 24u - a, .has_time = ask->has_time, .t0 = ask->t0, .t1 = ask->t1};
    struct cover c = cover_of(box, tile.zoom);
    if (c.n > MOST_TILES)
        return REMOTE_ASK;
    for (unsigned z = 24u - a; z <= 24u && z <= 30u - a; z++) {
        const struct cover finer = cover_of(box, z);
        if (finer.n > MOST_TILES)
            break;
        struct measure there = tile;
        there.zoom = z;
        if (all_kept(src, &finer, there)) {
            tile.zoom = z;
            c = finer;
            break;
        }
    }
    uint64_t *counts = NULL, sum = 0u;
    int rc = AREA_OK;
    for (tile.y = c.y0; tile.y <= c.y1 && rc == AREA_OK; tile.y++) {
        for (tile.x = c.x0; tile.x <= c.x1 && rc == AREA_OK; tile.x++) {
            uint64_t unused = 0u;
            const struct kept_tile *const k = find(src, &tile);
            if (k == NULL && counts == NULL && (counts = malloc(RENDER_PIXELS * sizeof *counts)) == NULL)
                rc = AREA_NO_MEMORY;
            else if (k == NULL)
                rc = remote_tile(src, &tile, counts, &unused);
            if (rc == AREA_OK)
                sum += inside(box, &tile, k, counts);
        }
    }
    free(counts);
    *points = sum;
    return rc;
}
