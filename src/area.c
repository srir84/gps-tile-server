/* area.c: box counts and box points, declared in area.h (DESIGN §5.6). */
#include "area.h"

#include <string.h>

#include "geo.h"
#include "gpt2.h"
#include "import.h"

#define SCAN_LIMIT 64 /* an edge square with at most this many points is checked point by point */

int area_parse_bbox(const char *text, struct area_box *box, const char **why)
{
    double v[4];
    const char *p = text;
    for (int k = 0; k < 4; k++) {
        size_t length = strcspn(p, ",");
        char number[64];
        if (length == 0 || length >= sizeof number || (k < 3) != (p[length] == ',')) {
            *why = "bbox must be four numbers: west,south,east,north";
            return -1;
        }
        memcpy(number, p, length);
        number[length] = '\0';
        if (import_parse_number(number, length, &v[k]) != 0) {
            *why = "bbox must be four plain decimal numbers: west,south,east,north";
            return -1;
        }
        p += length + 1;
    }
    double west = v[0], south = v[1], east = v[2], north = v[3];
    if (!geo_valid_lon(west) || !geo_valid_lon(east) || !geo_valid_lat(south) || !geo_valid_lat(north)) {
        *why = "bbox outside the map: longitude -180 to 180, latitude -85.05112877980659 to 85.05112877980659";
        return -1;
    }
    if (west > east || south > north) {
        *why = "bbox must have west <= east and south <= north (no boxes across the 180 line)";
        return -1;
    }
    /* Longitude 180 is stored as x = 0 (DESIGN §9.4), but as a box edge it means the world's east edge. */
    box->x0 = west == 180.0 ? UINT32_MAX : geo_world_x(west);
    box->x1 = east == 180.0 ? UINT32_MAX : geo_world_x(east);
    box->y0 = geo_world_y(north); /* y grows to the south */
    box->y1 = geo_world_y(south);
    box->west = west;
    box->south = south;
    box->east = east;
    box->north = north;
    return 0;
}

struct walk {
    const struct tilefile *tf;
    struct gpt2_cursor *cur; /* non-NULL for .gpt2: one heap cursor reused across the whole walk */
    const struct area_box *box;
    uint64_t found, limit;
    int (*emit)(uint32_t x, uint32_t y, void *context); /* NULL: only count */
    void *context;
    struct area_stats *stats;
    int stopped;
    int emit_stopped;
    int failed;
};

static uint64_t search_bound(struct walk *w, uint64_t lo, uint64_t hi, uint64_t value)
{
    uint64_t *probes = NULL;
    if (w->stats != NULL) {
        w->stats->searches++;
        probes = &w->stats->comparisons;
    }
    if (w->cur != NULL) {
        uint64_t idx = hi;
        if (gpt2_lower_bound(w->cur, lo, hi, value, &idx, probes) != 0) {
            w->failed = 1;
            w->stopped = 1;
            return hi;
        }
        return idx;
    }
    return tilefile_lower_bound_counted(w->tf, lo, hi, value, probes);
}

struct scan_ctx {
    struct walk *w;
    int inside;
};

static int scan_leaf_cb(const uint64_t *keys, size_t n, void *uctx)
{
    struct scan_ctx *sc = uctx;
    struct walk *w = sc->w;
    const struct area_box *b = w->box;
    for (size_t i = 0; i < n; i++) {
        uint32_t x = 0, y = 0;
        geo_split(keys[i], &x, &y);
        if (!sc->inside && (x < b->x0 || x > b->x1 || y < b->y0 || y > b->y1))
            continue;
        if (w->emit != NULL) {
            if (w->found == w->limit) {
                w->stopped = 1;
                return 1;
            }
            if (w->emit(x, y, w->context) != 0) {
                w->stopped = 1;
                w->emit_stopped = 1;
                return 1;
            }
        }
        w->found++;
        if (w->emit != NULL && w->found == w->limit) {
            w->stopped = 1;
            return 1; /* stop immediately before scanning any subsequent superblock */
        }
    }
    return 0;
}

/* Visits the square at `level` (0: the whole world, 32: one world unit) whose north-west corner is
 * (sx, sy), first code is `start`, and sorted slice is [first, end), in Z order, so points are found
 * in file order. */
static void walk(struct walk *w, unsigned level, uint32_t sx, uint32_t sy, uint64_t start, uint64_t first,
                 uint64_t end)
{
    if (w->stopped || w->failed || first == end)
        return;
    const struct area_box *b = w->box;
    uint32_t span = (uint32_t)((UINT64_C(1) << (32 - level)) - 1); /* the square's last unit, from its corner */
    uint32_t ex = sx + span, ey = sy + span;
    if (ex < b->x0 || sx > b->x1 || ey < b->y0 || sy > b->y1)
        return; /* no overlap */
    int inside = sx >= b->x0 && ex <= b->x1 && sy >= b->y0 && ey <= b->y1;
    if (inside && w->emit == NULL) {
        w->found += end - first;
        return;
    }
    if (!inside && level < 32 && end - first > SCAN_LIMIT) {
        uint32_t half = UINT32_C(1) << (31 - level);
        uint64_t quarter = UINT64_C(1) << (2 * (31 - level));
        uint64_t lo = first;
        unsigned lo_k = 0; /* invariant: lo is the exact lower bound of child lo_k inside [first, end) */
        for (unsigned k = 0; k < 4 && !w->stopped && !w->failed && lo < end; k++) {
            uint32_t cx = sx + (k & 1 ? half : 0); /* children in code order: x is the low bit of each pair */
            uint32_t cy = sy + (k & 2 ? half : 0);
            uint32_t cex = cx + (half - 1), cey = cy + (half - 1);
            if (cex < b->x0 || cx > b->x1 || cey < b->y0 || cy > b->y1)
                continue;
            uint64_t c_start = start + k * quarter;
            uint64_t c_first = lo_k == k ? lo : search_bound(w, lo, end, c_start);
            if (w->failed)
                return;
            uint64_t c_end = k == 3 || c_first == end ? end : search_bound(w, c_first, end, c_start + quarter);
            if (w->failed)
                return;
            lo = c_end;
            lo_k = k + 1;
            if (c_first < c_end)
                walk(w, level + 1, cx, cy, c_start, c_first, c_end);
        }
        return;
    }
    if (w->cur != NULL) {
        struct scan_ctx sc = {w, inside};
        if (gpt2_scan(w->cur, first, end, scan_leaf_cb, &sc) < 0) {
            w->failed = 1;
            w->stopped = 1;
        }
        return;
    }
    for (uint64_t i = first; i < end; i++) {
        uint32_t x, y;
        geo_split(tilefile_code(w->tf, i), &x, &y);
        if (!inside && (x < b->x0 || x > b->x1 || y < b->y0 || y > b->y1))
            continue;
        if (w->emit != NULL) {
            if (w->found == w->limit) {
                w->stopped = 1;
                return;
            }
            if (w->emit(x, y, w->context) != 0) {
                w->stopped = 1;
                w->emit_stopped = 1;
                return;
            }
        }
        w->found++;
        if (w->emit != NULL && w->found == w->limit) {
            w->stopped = 1;
            return;
        }
    }
}

int area_count_checked(const struct tilefile *tf, const struct area_box *box, uint64_t *count_out,
                       struct area_stats *stats)
{
    if (stats != NULL)
        memset(stats, 0, sizeof *stats);
    if (count_out != NULL)
        *count_out = 0;
    if (tf == NULL || box == NULL)
        return AREA_DATA_ERROR;
    if (tf->header.count == 0)
        return AREA_OK;

    struct gpt2_cursor *cur = NULL;
    if (tf->format == TILEFILE_FORMAT_V2) {
        cur = gpt2_cursor_new(tf->v2);
        if (cur == NULL)
            return AREA_NO_MEMORY;
    }
    struct walk w = {tf, cur, box, 0, 0, NULL, NULL, stats, 0, 0, 0};
    walk(&w, 0, 0, 0, 0, 0, tf->header.count);
    enum gpt2_err_code err = cur != NULL ? gpt2_cursor_error(cur)->code : GPT2_OK;
    gpt2_cursor_free(cur);
    if (w.failed)
        return err == GPT2_E_NOMEM ? AREA_NO_MEMORY : err == GPT2_E_IO ? AREA_IO_ERROR : AREA_DATA_ERROR;
    if (count_out != NULL)
        *count_out = w.found;
    return AREA_OK;
}

enum area_points_status area_points_checked(const struct tilefile *tf, const struct area_box *box, uint64_t limit,
                                            int (*emit)(uint32_t x, uint32_t y, void *context), void *context,
                                            uint64_t *emitted_out)
{
    if (emitted_out != NULL)
        *emitted_out = 0;
    if (tf == NULL || box == NULL)
        return AREA_POINTS_DATA_ERROR;
    if (tf->header.count == 0 || (emit != NULL && limit == 0))
        return AREA_POINTS_OK;

    struct gpt2_cursor *cur = NULL;
    if (tf->format == TILEFILE_FORMAT_V2) {
        cur = gpt2_cursor_new(tf->v2);
        if (cur == NULL)
            return AREA_POINTS_NO_MEMORY;
    }
    struct walk w = {tf, cur, box, 0, limit, emit, context, NULL, 0, 0, 0};
    walk(&w, 0, 0, 0, 0, 0, tf->header.count);
    enum gpt2_err_code err = cur != NULL ? gpt2_cursor_error(cur)->code : GPT2_OK;
    gpt2_cursor_free(cur);
    if (emitted_out != NULL)
        *emitted_out = w.found;
    if (w.failed)
        return err == GPT2_E_NOMEM ? AREA_POINTS_NO_MEMORY
               : err == GPT2_E_IO  ? AREA_POINTS_IO_ERROR
                                   : AREA_POINTS_DATA_ERROR;
    return w.emit_stopped ? AREA_POINTS_STOPPED : AREA_POINTS_OK;
}

uint64_t area_count_stats(const struct tilefile *tf, const struct area_box *box, struct area_stats *stats)
{
    uint64_t count = 0;
    return area_count_checked(tf, box, &count, stats) == 0 ? count : 0;
}

uint64_t area_count(const struct tilefile *tf, const struct area_box *box)
{
    return area_count_stats(tf, box, NULL);
}

uint64_t area_points(const struct tilefile *tf, const struct area_box *box, uint64_t limit,
                     int (*emit)(uint32_t x, uint32_t y, void *context), void *context)
{
    uint64_t emitted = 0;
    (void)area_points_checked(tf, box, limit, emit, context, &emitted);
    return emitted;
}
