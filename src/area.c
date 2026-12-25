/* area.c: box counts and box points, declared in area.h (DESIGN §5.6). */
#include "area.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "geo.h"
#include "gpt2.h"
#include "import.h"
#include "remote.h"
#include "render.h"
#include "wm.h"
#include "sys.h"
#include "threadctx.h"

#define SCAN_LIMIT 64 /* an edge square with at most this many points is checked point by point */
#ifndef TIME_COUNT_INIT_CAP
#define TIME_COUNT_INIT_CAP 4096u
#endif
#ifndef TIME_COUNT_BATCH_CAP
#define TIME_COUNT_BATCH_CAP 16384u
#endif
_Static_assert(TIME_COUNT_INIT_CAP >= SCAN_LIMIT + 1u, "TIME_COUNT_INIT_CAP must hold SCAN_LIMIT + 1");
_Static_assert(TIME_COUNT_BATCH_CAP >= SCAN_LIMIT + 1u, "TIME_COUNT_BATCH_CAP must hold SCAN_LIMIT + 1");
#define TIME_EXPORT_PRUNE_MIN 4096u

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
    return area_make_bbox(v, box, why);
}

int area_make_bbox(const double v[4], struct area_box *box, const char **why)
{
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

/* The box's sides, their bits lying as in a code. */
static struct gpt2_box box_sides(const struct area_box *b)
{
    return (struct gpt2_box){geo_code(b->x0, 0u), geo_code(b->x1, 0u), geo_code(0u, b->y0), geo_code(0u, b->y1)};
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
            if (k % 2 == 0 && sx >= b->x0 && ex <= b->x1 && cy >= b->y0 && cey <= b->y1)
                k++; /* the next one, east of it, lies inside, too: both are taken as one, so nothing looks for the border */
            uint64_t c_end = k == 3 || c_first == end ? end : search_bound(w, c_first, end, start + (k + 1) * quarter);
            if (w->failed)
                return;
            lo = c_end;
            lo_k = k + 1;
            if (c_first < c_end)
                walk(w, level + 1, cx, cy, c_start, c_first, c_end);
        }
        return;
    }
    if (!inside)
        tilefile_explain_inc_edges(1u);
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
        cur = gpt2_cursor_acquire(tf->v2);
        if (cur == NULL) {
            tilefile_record_error("area", "out of memory allocating gpt2 cursor", 0, 0, ENOMEM);
            return AREA_NO_MEMORY;
        }
        const struct gpt2_box sides = box_sides(box);
        gpt2_expect_box(cur, &sides);
    }
    struct walk w = {tf, cur, box, 0, 0, NULL, NULL, stats, 0, 0, 0};
    walk(&w, 0, 0, 0, 0, 0, tf->header.count);
    enum gpt2_err_code err = cur != NULL ? gpt2_cursor_error(cur)->code : GPT2_OK;
    gpt2_cursor_release(cur);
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
        cur = gpt2_cursor_acquire(tf->v2);
        if (cur == NULL) {
            tilefile_record_error("area", "out of memory allocating gpt2 cursor", 0, 0, ENOMEM);
            return AREA_POINTS_NO_MEMORY;
        }
    }
    struct walk w = {tf, cur, box, 0, limit, emit, context, NULL, 0, 0, 0};
    walk(&w, 0, 0, 0, 0, 0, tf->header.count);
    enum gpt2_err_code err = cur != NULL ? gpt2_cursor_error(cur)->code : GPT2_OK;
    gpt2_cursor_release(cur);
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

/* ============================================================================
 * Step 21/26: Time-Filtered Box Count (Two-Phase Coalesced) & CSV Export
 * ============================================================================ */

static enum area_status area_err_from_gpt2(enum gpt2_err_code ec)
{
    return ec == GPT2_E_NOMEM ? AREA_NO_MEMORY
         : ec == GPT2_E_IO    ? AREA_IO_ERROR
         : ec == GPT2_E_LIMIT ? AREA_LIMIT
                              : AREA_DATA_ERROR;
}

static enum area_status area_err_from_wm(enum wm_err we)
{
    return we == WM_E_NOMEM ? AREA_NO_MEMORY
         : we == WM_E_IO    ? AREA_IO_ERROR
         : we == WM_E_LIMIT ? AREA_LIMIT
                            : AREA_DATA_ERROR;
}

/* Reusable per-thread interval buffer for two-phase coalesced timed /count (0 malloc/free on
 * steady-state HTTP requests; the thread's context frees it, threadctx.h). */
struct area_iv_pool {
    struct wm_interval *iv;
    size_t cap;
    int tls_pooled;
    int in_use;
};

static void area_iv_pool_free(struct area_iv_pool *p)
{
    if (p == NULL)
        return;
    free(p->iv);
    free(p);
}

static void area_iv_destroy(void *ptr)
{
    area_iv_pool_free((struct area_iv_pool *)ptr);
}

static struct area_iv_pool *area_iv_acquire(void)
{
    struct area_iv_pool *kept = threadctx_scratch(THREADCTX_INTERVALS);
    if (kept != NULL && !kept->in_use) {
        kept->in_use = 1;
        return kept;
    }
    struct area_iv_pool *p = sys_calloc(1, sizeof *p);
    if (p == NULL)
        return NULL;
    p->iv = sys_malloc(TIME_COUNT_INIT_CAP * sizeof *p->iv);
    if (p->iv == NULL) {
        free(p);
        return NULL;
    }
    p->cap = TIME_COUNT_INIT_CAP;
    if (kept == NULL && threadctx_keep(THREADCTX_INTERVALS, p, area_iv_destroy) == 0) {
        p->tls_pooled = 1;
        p->in_use = 1;
    }
    return p;
}

static void area_iv_release(struct area_iv_pool *p)
{
    if (p == NULL)
        return;
    if (p->tls_pooled) {
        p->in_use = 0;
        return;
    }
    area_iv_pool_free(p);
}

struct time_count_walk {
    struct gpt2_cursor *cur;
    struct wm_cursor *wcur;
    struct wm_time_filter flt;
    const struct area_box *box;
    struct gpt2_box sides; /* the box's, inclusive, for direct comparison with codes */
    struct area_stats *stats;
    struct area_iv_pool *pool;
    size_t len;
    int collect; /* keep all intervals, at most `keep`, instead of counting them a batch at a time */
    size_t keep;
    uint64_t found;
    uint64_t *hist_counts; /* non-NULL in histogram mode: hist->n counts */
    const struct area_hist_map *hist;
    int failed;
    enum area_status err_status;
};

static uint64_t count_search_bound(struct time_count_walk *w, uint64_t lo, uint64_t hi, uint64_t value)
{
    uint64_t *probes = NULL;
    if (w->stats != NULL) {
        w->stats->searches++;
        probes = &w->stats->comparisons;
    }
    uint64_t idx = hi;
    if (gpt2_lower_bound(w->cur, lo, hi, value, &idx, probes) != 0) {
        w->failed = 1;
        w->err_status = area_err_from_gpt2(gpt2_cursor_error(w->cur)->code);
        return hi;
    }
    return idx;
}

static void flush_count_intervals(struct time_count_walk *w)
{
    if (w->len == 0u || w->failed)
        return;
    if (w->hist_counts != NULL) {
        uint64_t batch[AREA_HIST_MAX_BINS];
        if (wm_histogram_window(w->wcur, w->pool->iv, w->len, w->hist->depth, w->hist->first, w->hist->n, batch) != 0) {
            w->failed = 1;
            w->err_status = area_err_from_wm(wm_cursor_error(w->wcur));
            w->len = 0u;
            return;
        }
        for (size_t j = 0u; j < w->hist->n; j++) {
            w->hist_counts[j] += batch[j];
            w->found += batch[j];
        }
        w->len = 0u;
        return;
    }
    uint64_t batch_total = 0u;
    if (wm_range_count_total(w->wcur, w->pool->iv, w->len, w->flt.lo, w->flt.hi, &batch_total) != 0) {
        w->failed = 1;
        w->err_status = area_err_from_wm(wm_cursor_error(w->wcur));
        w->len = 0u;
        return;
    }
    w->found += batch_total;
    w->len = 0u;
}

static int ensure_count_slack(struct time_count_walk *w, size_t slack)
{
    if (w->failed)
        return -1;
    if (w->len + slack <= w->pool->cap)
        return 0;
    const size_t most = w->collect ? w->keep + SCAN_LIMIT + 1u : TIME_COUNT_BATCH_CAP; /* no slack is larger */
    if (w->pool->cap < most) {
        size_t new_cap = w->pool->cap * 2u;
        if (new_cap < w->len + slack)
            new_cap = w->len + slack;
        if (new_cap > most)
            new_cap = most;
        if (new_cap >= w->len + slack) {
            struct wm_interval *ni = sys_realloc(w->pool->iv, new_cap * sizeof *ni);
            if (ni == NULL) {
                w->failed = 1;
                w->err_status = AREA_NO_MEMORY;
                tilefile_record_error("area", "out of memory growing interval buffer", 0, 0, ENOMEM);
                return -1;
            }
            w->pool->iv = ni;
            w->pool->cap = new_cap;
            return 0;
        }
    }
    flush_count_intervals(w);
    return w->failed ? -1 : 0;
}

static int append_count_interval(struct time_count_walk *w, uint64_t a, uint64_t b)
{
    if (w->failed || a == b)
        return w->failed ? -1 : 0;
    if (w->len > 0u) {
        if (a < w->pool->iv[w->len - 1u].b) {
            w->failed = 1;
            w->err_status = AREA_DATA_ERROR;
            tilefile_record_error("area", "non-monotonic interval during timed count", a, 1, 0);
            return -1;
        }
        if (w->pool->iv[w->len - 1u].b == a) {
            w->pool->iv[w->len - 1u].b = b;
            return 0;
        }
    }
    if (w->collect && w->len == w->keep) {
        w->failed = 1;
        w->err_status = AREA_LIMIT;
        return -1;
    }
    if (w->len >= w->pool->cap) {
        w->failed = 1;
        w->err_status = AREA_DATA_ERROR;
        tilefile_record_error("area", "interval buffer overflow during timed count", a, 1, 0);
        return -1;
    }
    w->pool->iv[w->len++] = (struct wm_interval){a, b};
    return 0;
}

struct edge_collect_ctx {
    struct time_count_walk *w;
    uint64_t cur_pos;
    uint64_t run_start;
    uint64_t run_end;
    int run_open;
};

static int collect_edge_cb(const uint64_t *keys, size_t n, void *uctx)
{
    struct edge_collect_ctx *ec = uctx;
    struct time_count_walk *w = ec->w;
    const struct gpt2_box s = w->sides;
    for (size_t i = 0u; i < n; i++) {
        uint64_t code = keys[i];
        uint64_t kx = code & UINT64_C(0x5555555555555555);
        uint64_t ky = code & UINT64_C(0xAAAAAAAAAAAAAAAA);
        int hit = kx >= s.x0 && kx <= s.x1 && ky >= s.y0 && ky <= s.y1;
        uint64_t pos = ec->cur_pos++;
        if (hit) {
            if (!ec->run_open) {
                ec->run_open = 1;
                ec->run_start = pos;
            }
            ec->run_end = pos + 1u;
        } else if (ec->run_open) {
            ec->run_open = 0;
            if (append_count_interval(w, ec->run_start, ec->run_end) != 0)
                return 1;
        }
    }
    return 0;
}

/* Phase-1 spatial quadtree walk for timed /count: zero WM calls during the walk, coalescing
 * interior cells and maximal matching edge-leaf runs into one sorted interval array for Phase 2. */
static void walk_timed_count(struct time_count_walk *w, unsigned level, uint32_t sx, uint32_t sy, uint64_t start,
                             uint64_t first, uint64_t end)
{
    if (w->failed || first == end)
        return;
    const struct area_box *b = w->box;
    uint32_t span = (uint32_t)((UINT64_C(1) << (32 - level)) - 1);
    uint32_t ex = sx + span, ey = sy + span;
    if (ex < b->x0 || sx > b->x1 || ey < b->y0 || sy > b->y1)
        return;
    int inside = sx >= b->x0 && ex <= b->x1 && sy >= b->y0 && ey <= b->y1;

    if (inside) {
        if (ensure_count_slack(w, 1u) != 0)
            return;
        (void)append_count_interval(w, first, end);
        return;
    }

    if (level < 32u && end - first > SCAN_LIMIT) {
        uint32_t half = UINT32_C(1) << (31 - level);
        uint64_t quarter = UINT64_C(1) << (2 * (31 - level));
        uint64_t lo = first;
        unsigned lo_k = 0;
        for (unsigned k = 0; k < 4 && !w->failed && lo < end; k++) {
            uint32_t cx = sx + (k & 1 ? half : 0);
            uint32_t cy = sy + (k & 2 ? half : 0);
            uint32_t cex = cx + (half - 1), cey = cy + (half - 1);
            if (cex < b->x0 || cx > b->x1 || cey < b->y0 || cy > b->y1)
                continue;
            uint64_t c_start = start + k * quarter;
            uint64_t c_first = lo_k == k ? lo : count_search_bound(w, lo, end, c_start);
            if (w->failed)
                return;
            if (k % 2 == 0 && sx >= b->x0 && ex <= b->x1 && cy >= b->y0 && cey <= b->y1)
                k++; /* as in walk() */
            uint64_t c_end = k == 3 || c_first == end ? end : count_search_bound(w, c_first, end, start + (k + 1) * quarter);
            if (w->failed)
                return;
            lo = c_end;
            lo_k = k + 1;
            if (c_first < c_end)
                walk_timed_count(w, level + 1, cx, cy, c_start, c_first, c_end);
        }
        return;
    }

    /* Edge leaf (<= SCAN_LIMIT points): scan keys and emit coalesced matching runs (0 wm_extracts).
     * At most ceil(SCAN_LIMIT / 2) = 32 disjoint runs can be emitted; reserve SCAN_LIMIT + 1 slack. */
    tilefile_explain_inc_edges(1u);
    if (ensure_count_slack(w, (size_t)SCAN_LIMIT + 1u) != 0)
        return;
    struct edge_collect_ctx ec = {.w = w, .cur_pos = first, .run_start = 0u, .run_end = 0u, .run_open = 0};
    int rc = gpt2_scan(w->cur, first, end, collect_edge_cb, &ec);
    if (rc < 0) {
        w->failed = 1;
        w->err_status = area_err_from_gpt2(gpt2_cursor_error(w->cur)->code);
        return;
    }
    if (w->failed)
        return;
    if (ec.cur_pos != end) {
        w->failed = 1;
        w->err_status = AREA_DATA_ERROR;
        tilefile_record_error("area", "short edge scan during timed count", first, 1, 0);
        return;
    }
    if (ec.run_open)
        (void)append_count_interval(w, ec.run_start, ec.run_end);
}

int area_count_checked_time(const struct tilefile *tf, const struct area_box *box, int64_t t0, int64_t t1,
                            uint64_t *count_out, struct area_stats *stats)
{
    if (stats != NULL)
        memset(stats, 0, sizeof *stats);
    if (count_out != NULL)
        *count_out = 0;
    if (tf == NULL || box == NULL || !tilefile_has_time(tf))
        return AREA_DATA_ERROR;
    const struct wm_index *wm = tilefile_wm(tf);
    struct wm_time_filter flt;
    if (wm_make_filter(wm_get_params(wm), t0, t1, &flt) != 0)
        return AREA_DATA_ERROR;
    if (tf->header.count == 0u || flt.empty)
        return AREA_OK;
    if (!flt.active)
        return area_count_checked(tf, box, count_out, stats);

    const struct gpt2_box sides = box_sides(box);
    if (gpt2_time_order_faster(tf->v2, flt.lo, flt.hi, &sides)) {
        struct gpt2_cursor *cur = gpt2_cursor_acquire(tf->v2);
        if (cur == NULL)
            return AREA_NO_MEMORY;
        uint64_t n = 0u;
        const int rc = gpt2_time_order_count(cur, flt.lo, flt.hi, &sides, &n);
        const enum area_status st = rc != 0 ? area_err_from_gpt2(gpt2_cursor_error(cur)->code) : AREA_OK;
        gpt2_cursor_release(cur);
        if (count_out != NULL)
            *count_out = n;
        return st;
    }

    struct time_count_walk w;
    memset(&w, 0, sizeof w);
    w.cur = gpt2_cursor_acquire(tf->v2);
    w.wcur = wm_cursor_acquire(wm);
    w.pool = area_iv_acquire();
    w.flt = flt;
    w.box = box;
    w.sides = sides;
    w.stats = stats;
    if (w.cur == NULL || w.wcur == NULL || w.pool == NULL) {
        area_iv_release(w.pool);
        wm_cursor_release(w.wcur);
        gpt2_cursor_release(w.cur);
        tilefile_record_error("area", "out of memory allocating timed count state", 0, 0, ENOMEM);
        return AREA_NO_MEMORY;
    }

    gpt2_expect_box(w.cur, &sides);
    walk_timed_count(&w, 0, 0, 0, 0, 0, tf->header.count);
    flush_count_intervals(&w);

    area_iv_release(w.pool);
    wm_cursor_release(w.wcur);
    gpt2_cursor_release(w.cur);
    if (w.failed)
        return w.err_status;
    if (count_out != NULL)
        *count_out = w.found;
    return AREA_OK;
}

int area_box_rows(const struct tilefile *tf, const struct area_box *box, size_t max, struct wm_interval **iv_out,
                  size_t *n_out)
{
    struct area_iv_pool pool = {.iv = NULL, .cap = 0u};
    struct time_count_walk w = {.cur = gpt2_cursor_acquire(tf->v2), .pool = &pool, .box = box, .sides = box_sides(box), .collect = 1, .keep = max};
    *iv_out = NULL;
    *n_out = 0u;
    if (w.cur == NULL)
        return AREA_NO_MEMORY;
    gpt2_expect_box(w.cur, &w.sides);
    walk_timed_count(&w, 0, 0, 0, 0, 0, tf->header.count);
    gpt2_cursor_release(w.cur);
    if (w.failed) {
        free(pool.iv);
        return w.err_status;
    }
    *iv_out = pool.iv;
    *n_out = w.len;
    return AREA_OK;
}

int area_hist_shape(uint64_t lo, uint64_t hi, uint32_t req_bins, int64_t grid_epoch, uint32_t step,
                    struct area_histogram *res, uint32_t *shift_out)
{
    if ((req_bins != 64u && req_bins != 128u && req_bins != 256u) || lo > hi || step == 0u)
        return AREA_DATA_ERROR;
    uint32_t shift = 0u;
    while ((hi >> shift) - (lo >> shift) >= req_bins)
        shift++;
    uint64_t start = (lo >> shift) << shift; /* the first bin's first bucket */
    if (hi > ((uint64_t)IMPORT_TIME_MAX - (uint64_t)grid_epoch) / step || (UINT64_C(1) << shift) > UINT64_MAX / step)
        return AREA_DATA_ERROR;
    memset(res, 0, sizeof *res);
    res->requested_bins = req_bins;
    res->bins = req_bins;
    res->active_bins = (uint32_t)((hi >> shift) - (lo >> shift)) + 1u;
    res->t_epoch = (int64_t)((uint64_t)grid_epoch + start * step);
    res->t_step = step;
    res->t_max = (int64_t)((uint64_t)grid_epoch + hi * step);
    res->max_bucket = hi - start;
    res->bin_buckets = UINT64_C(1) << shift;
    res->bin_seconds = res->bin_buckets * step;
    *shift_out = shift;
    return AREA_OK;
}

int area_file_grid(const struct tilefile *tf, struct area_time_grid *out)
{
    const struct wm_params *p = tf != NULL && tilefile_has_time(tf) ? wm_get_params(tilefile_wm(tf)) : NULL;
    if (p == NULL || p->wm_bits == 0u || p->wm_bits > WM_MAX_BITS || p->t_step == 0u)
        return AREA_DATA_ERROR;
    struct gpt2_epoch_slot es;
    *out = (struct area_time_grid){.epoch = p->t_epoch, .hi = p->max_bucket};
    if (tilefile_epoch_slot_info(tf, &es)) {
        out->epoch = es.t_epoch;
        out->base = ((uint64_t)p->t_epoch - (uint64_t)es.t_epoch) / p->t_step;
        out->lo = ((uint64_t)es.t_data_min_q - (uint64_t)es.t_epoch) / p->t_step;
        out->hi += out->base;
    }
    return out->base <= out->lo && out->lo <= out->hi ? AREA_OK : AREA_DATA_ERROR;
}

int area_hist_map(const struct tilefile *tf, const struct area_time_grid *f, uint32_t shift, uint64_t bin0,
                  uint32_t active_bins, struct area_hist_map *out)
{
    const uint32_t bits = wm_get_params(tilefile_wm(tf))->wm_bits;
    const uint64_t at = (f->lo >> shift) - bin0, last = (f->hi >> shift) - bin0;
    if (f->lo >> shift < bin0 || last >= active_bins)
        return AREA_DATA_ERROR;
    *out = (struct area_hist_map){.n = (uint32_t)(last - at) + 1u, .at = (uint32_t)at};
    /* Bins must begin where the index splits. They do: base is a multiple of 2^(bits - 1), or gpt2_open refuses the file
     * (gpt2_slot_wm_params). So bins no longer than that divide the file evenly, and of longer ones at most two touch it,
     * meeting in its middle. */
    if (shift < bits) {
        out->depth = bits - shift;
        out->first = (uint32_t)((f->lo - f->base) >> shift);
    } else if (out->n > 1u) {
        out->depth = 1u;
    }
    return AREA_OK;
}

int area_histogram_add(const struct tilefile *tf, const struct area_box *box, const struct area_hist_map *map,
                       struct area_histogram *res, struct area_stats *stats)
{
    if (stats != NULL)
        memset(stats, 0, sizeof *stats);
    if (map->depth == 0u) {
        uint64_t all = 0u;
        int rc = area_count_checked(tf, box, &all, stats);
        if (rc == AREA_OK) {
            res->counts[map->at] += all;
            res->total += all;
        }
        return rc;
    }
    uint64_t counts[AREA_HIST_MAX_BINS] = {0};
    struct time_count_walk w;
    memset(&w, 0, sizeof w);
    w.cur = gpt2_cursor_acquire(tf->v2);
    w.wcur = wm_cursor_acquire(tilefile_wm(tf));
    w.pool = area_iv_acquire();
    w.box = box;
    w.sides = box_sides(box);
    w.stats = stats;
    w.hist_counts = counts;
    w.hist = map;
    if (w.cur == NULL || w.wcur == NULL || w.pool == NULL) {
        tilefile_record_error("area", "out of memory allocating histogram state", 0, 0, ENOMEM);
        w.failed = 1;
        w.err_status = AREA_NO_MEMORY;
    } else {
        gpt2_expect_box(w.cur, &w.sides);
        walk_timed_count(&w, 0, 0, 0, 0, 0, tf->header.count);
        flush_count_intervals(&w);
    }
    area_iv_release(w.pool);
    wm_cursor_release(w.wcur);
    gpt2_cursor_release(w.cur);
    if (w.failed)
        return w.err_status;
    for (uint32_t i = 0u; i < map->n; i++)
        res->counts[map->at + i] += counts[i];
    res->total += w.found;
    return AREA_OK;
}

/* The shape of one file's own histogram, and where its points go in it. */
static int area_hist_prep(const struct tilefile *tf, uint32_t req_bins, struct area_histogram *res, struct area_hist_map *map)
{
    struct area_time_grid f;
    uint32_t shift = 0u;
    int rc = area_file_grid(tf, &f);
    if (rc == AREA_OK)
        rc = area_hist_shape(f.lo, f.hi, req_bins, f.epoch, wm_get_params(tilefile_wm(tf))->t_step, res, &shift);
    return rc == AREA_OK ? area_hist_map(tf, &f, shift, f.lo >> shift, res->active_bins, map) : rc;
}

#ifdef GPSTILES_WASM
int area_histogram_bins(const struct tilefile *tf, uint32_t req_bins, struct area_histogram *out)
{
    struct area_hist_map map;
    return area_hist_prep(tf, req_bins, out, &map);
}
#endif

int area_histogram_checked(const struct tilefile *tf, const struct area_box *box, uint32_t req_bins,
                           struct area_histogram *out, struct area_stats *stats)
{
    if (out != NULL)
        memset(out, 0, sizeof *out);
    if (tf == NULL || box == NULL || out == NULL)
        return AREA_DATA_ERROR;
    struct area_histogram res;
    struct area_hist_map map;
    int rc = area_hist_prep(tf, req_bins, &res, &map);
    if (rc == AREA_OK)
        rc = area_histogram_add(tf, box, &map, &res, stats);
    if (rc == AREA_OK)
        *out = res;
    return rc;
}

/* ---- Timed CSV Export (retains subtree time pruning for selective-window row emission) ---- */

struct time_walk {
    const struct tilefile *tf;
    struct gpt2_cursor *cur;
    struct wm_cursor *wcur;
    struct wm_time_filter flt;
    const struct area_box *box;
    uint64_t found, limit;
    uint64_t step; /* how many points to look at next: no more than rows are wanted, at first */
    int (*emit)(uint32_t x, uint32_t y, void *context);
    int (*emit_bkt)(uint32_t x, uint32_t y, uint16_t bkt, void *context);
    void *context;
    uint16_t *bkts;
    int stopped;
    int emit_stopped;
    int failed;
    enum area_status err_status;
};

static uint64_t time_search_bound(struct time_walk *w, uint64_t lo, uint64_t hi, uint64_t value)
{
    uint64_t idx = hi;
    if (gpt2_lower_bound(w->cur, lo, hi, value, &idx, NULL) != 0) {
        w->failed = 1;
        w->stopped = 1;
        w->err_status = area_err_from_gpt2(gpt2_cursor_error(w->cur)->code);
        return hi;
    }
    return idx;
}

struct time_scan_ctx {
    struct time_walk *w;
    int inside;
    uint64_t base_pos;
    uint64_t cur_pos;
};

static int scan_leaf_timed_cb(const uint64_t *keys, size_t n, void *uctx)
{
    struct time_scan_ctx *sc = uctx;
    struct time_walk *w = sc->w;
    const struct area_box *b = w->box;
    for (size_t i = 0; i < n; i++) {
        uint16_t bkt = w->bkts[sc->cur_pos - sc->base_pos];
        sc->cur_pos++;
        if (w->flt.active && (bkt < w->flt.lo || bkt > w->flt.hi))
            continue;
        uint32_t x = 0, y = 0;
        geo_split(keys[i], &x, &y);
        if (!sc->inside && (x < b->x0 || x > b->x1 || y < b->y0 || y > b->y1))
            continue;
        if (w->found == w->limit) {
            w->stopped = 1;
            return 1;
        }
        int cb_rc = w->emit_bkt != NULL ? w->emit_bkt(x, y, bkt, w->context) : w->emit(x, y, w->context);
        if (cb_rc != 0) {
            w->stopped = 1;
            w->emit_stopped = 1;
            return 1;
        }
        w->found++;
        if (w->found == w->limit) {
            w->stopped = 1;
            return 1; /* stop immediately before scanning any subsequent superblock */
        }
    }
    return 0;
}

static void scan_timed_slice(struct time_walk *w, int inside, uint64_t first, uint64_t end)
{
    uint64_t pos = first;
    while (pos < end && !w->stopped && !w->failed) {
        uint64_t rem = end - pos;
        uint64_t chunk = rem > w->step ? w->step : rem;
        w->step = w->step > WM_EXTRACT_MAX / 2u ? WM_EXTRACT_MAX : w->step * 2u;
        if (w->flt.active && chunk > 256u) {
            uint64_t sub = 0;
            if (wm_range_count(w->wcur, pos, pos + chunk, w->flt.lo, w->flt.hi, &sub) != 0) {
                w->failed = 1;
                w->stopped = 1;
                w->err_status = area_err_from_wm(wm_cursor_error(w->wcur));
                return;
            }
            if (sub == 0u) {
                pos += chunk;
                continue;
            }
        }
        const struct wm_interval iv = {pos, pos + chunk};
        if (wm_extract_many(w->wcur, &iv, 1u, w->flt.lo, w->flt.hi, w->emit_bkt != NULL, w->bkts) != 0) {
            w->failed = 1;
            w->stopped = 1;
            w->err_status = area_err_from_wm(wm_cursor_error(w->wcur));
            return;
        }
        struct time_scan_ctx sc = {.w = w, .inside = inside, .base_pos = pos, .cur_pos = pos};
        int rc = gpt2_scan(w->cur, pos, pos + chunk, scan_leaf_timed_cb, &sc);
        if (rc < 0) {
            w->failed = 1;
            w->stopped = 1;
            w->err_status = area_err_from_gpt2(gpt2_cursor_error(w->cur)->code);
            return;
        }
        if (rc == 0 && !w->stopped && sc.cur_pos != pos + chunk) {
            w->failed = 1;
            w->stopped = 1;
            w->err_status = AREA_DATA_ERROR;
            return;
        }
        pos += chunk;
    }
}

static void walk_timed_export(struct time_walk *w, unsigned level, uint32_t sx, uint32_t sy, uint64_t start,
                              uint64_t first, uint64_t end)
{
    if (w->stopped || w->failed || first == end)
        return;
    const struct area_box *b = w->box;
    uint32_t span = (uint32_t)((UINT64_C(1) << (32 - level)) - 1);
    uint32_t ex = sx + span, ey = sy + span;
    if (ex < b->x0 || sx > b->x1 || ey < b->y0 || sy > b->y1)
        return;
    int inside = sx >= b->x0 && ex <= b->x1 && sy >= b->y0 && ey <= b->y1;

    uint64_t n = end - first;
    int should_split = (!inside && level < 32 && n > SCAN_LIMIT) ||
                       (inside && level < 32 && n > WM_EXTRACT_MAX);
    if (should_split) {
        if (w->flt.active && n >= TIME_EXPORT_PRUNE_MIN) {
            uint64_t sub = 0;
            if (wm_range_count(w->wcur, first, end, w->flt.lo, w->flt.hi, &sub) != 0) {
                w->failed = 1;
                w->stopped = 1;
                w->err_status = area_err_from_wm(wm_cursor_error(w->wcur));
                return;
            }
            if (sub == 0u)
                return; /* entire spatial subtree has zero points in [t0, t1] */
        }
        uint32_t half = UINT32_C(1) << (31 - level);
        uint64_t quarter = UINT64_C(1) << (2 * (31 - level));
        uint64_t lo = first;
        unsigned lo_k = 0;
        for (unsigned k = 0; k < 4 && !w->stopped && !w->failed && lo < end; k++) {
            uint32_t cx = sx + (k & 1 ? half : 0);
            uint32_t cy = sy + (k & 2 ? half : 0);
            uint32_t cex = cx + (half - 1), cey = cy + (half - 1);
            if (cex < b->x0 || cx > b->x1 || cey < b->y0 || cy > b->y1)
                continue;
            uint64_t c_start = start + k * quarter;
            uint64_t c_first = lo_k == k ? lo : time_search_bound(w, lo, end, c_start);
            if (w->failed)
                return;
            uint64_t c_end = k == 3 || c_first == end ? end : time_search_bound(w, c_first, end, c_start + quarter);
            if (w->failed)
                return;
            lo = c_end;
            lo_k = k + 1;
            if (c_first < c_end)
                walk_timed_export(w, level + 1, cx, cy, c_start, c_first, c_end);
        }
        return;
    }

    if (!inside)
        tilefile_explain_inc_edges(1u);
    scan_timed_slice(w, inside, first, end);
}

enum area_points_status area_points_checked_time(const struct tilefile *tf, const struct area_box *box,
                                                 int64_t t0, int64_t t1, uint64_t limit,
                                                 int (*emit)(uint32_t x, uint32_t y, void *context), void *context,
                                                 uint64_t *emitted_out)
{
    if (emitted_out != NULL)
        *emitted_out = 0;
    if (tf == NULL || box == NULL || !tilefile_has_time(tf))
        return AREA_POINTS_DATA_ERROR;
    const struct wm_index *wm = tilefile_wm(tf);
    struct wm_time_filter flt;
    if (wm_make_filter(wm_get_params(wm), t0, t1, &flt) != 0)
        return AREA_POINTS_DATA_ERROR;
    if (tf->header.count == 0u || flt.empty || (emit != NULL && limit == 0u))
        return AREA_POINTS_OK;
    if (emit == NULL) {
        uint64_t cnt = 0;
        int arc = area_count_checked_time(tf, box, t0, t1, &cnt, NULL);
        if (arc != AREA_OK)
            return arc == AREA_NO_MEMORY ? AREA_POINTS_NO_MEMORY
                   : arc == AREA_IO_ERROR ? AREA_POINTS_IO_ERROR
                                          : AREA_POINTS_DATA_ERROR;
        if (emitted_out != NULL)
            *emitted_out = cnt;
        return AREA_POINTS_OK;
    }
    if (!flt.active)
        return area_points_checked(tf, box, limit, emit, context, emitted_out);

    struct time_walk w;
    memset(&w, 0, sizeof w);
    w.tf = tf;
    w.cur = gpt2_cursor_acquire(tf->v2);
    w.wcur = wm_cursor_acquire(wm);
    w.flt = flt;
    w.box = box;
    w.limit = limit;
    w.step = limit < WM_EXTRACT_MAX ? limit : WM_EXTRACT_MAX;
    w.emit = emit;
    w.context = context;
    w.bkts = sys_malloc(WM_EXTRACT_MAX * sizeof *w.bkts);
    if (w.cur == NULL || w.wcur == NULL || w.bkts == NULL) {
        free(w.bkts);
        wm_cursor_release(w.wcur);
        gpt2_cursor_release(w.cur);
        tilefile_record_error("area", "out of memory allocating timed export state", 0, 0, ENOMEM);
        return AREA_POINTS_NO_MEMORY;
    }

    walk_timed_export(&w, 0, 0, 0, 0, 0, tf->header.count);

    free(w.bkts);
    wm_cursor_release(w.wcur);
    gpt2_cursor_release(w.cur);
    if (emitted_out != NULL)
        *emitted_out = w.found;
    if (w.failed)
        return w.err_status == AREA_NO_MEMORY ? AREA_POINTS_NO_MEMORY
               : w.err_status == AREA_IO_ERROR ? AREA_POINTS_IO_ERROR
                                               : AREA_POINTS_DATA_ERROR;
    return w.emit_stopped ? AREA_POINTS_STOPPED : AREA_POINTS_OK;
}

enum area_points_status area_points_checked_time_bkt(const struct tilefile *tf, const struct area_box *box,
                                                     int has_time, int64_t t0, int64_t t1, uint64_t limit,
                                                     int (*emit)(uint32_t x, uint32_t y, uint16_t bkt, void *context),
                                                     void *context, uint64_t *emitted_out)
{
    if (emitted_out != NULL)
        *emitted_out = 0;
    if (tf == NULL || box == NULL || !tilefile_has_time(tf) || emit == NULL)
        return AREA_POINTS_DATA_ERROR;
    const struct wm_index *wm = tilefile_wm(tf);
    struct wm_time_filter flt;
    memset(&flt, 0, sizeof flt);
    if (has_time) {
        if (wm_make_filter(wm_get_params(wm), t0, t1, &flt) != 0)
            return AREA_POINTS_DATA_ERROR;
        if (flt.empty)
            return AREA_POINTS_OK;
    } else {
        flt.active = 0;
        flt.empty = 0;
        flt.lo = 0u;
        flt.hi = UINT16_MAX;
    }
    if (tf->header.count == 0u || limit == 0u)
        return AREA_POINTS_OK;

    struct time_walk w;
    memset(&w, 0, sizeof w);
    w.tf = tf;
    w.cur = gpt2_cursor_acquire(tf->v2);
    w.wcur = wm_cursor_acquire(wm);
    w.flt = flt;
    w.box = box;
    w.limit = limit;
    w.step = limit < WM_EXTRACT_MAX ? limit : WM_EXTRACT_MAX;
    w.emit_bkt = emit;
    w.context = context;
    w.bkts = sys_malloc(WM_EXTRACT_MAX * sizeof *w.bkts);
    if (w.cur == NULL || w.wcur == NULL || w.bkts == NULL) {
        free(w.bkts);
        wm_cursor_release(w.wcur);
        gpt2_cursor_release(w.cur);
        tilefile_record_error("area", "out of memory allocating timed export state", 0, 0, ENOMEM);
        return AREA_POINTS_NO_MEMORY;
    }

    walk_timed_export(&w, 0, 0, 0, 0, 0, tf->header.count);

    free(w.bkts);
    wm_cursor_release(w.wcur);
    gpt2_cursor_release(w.cur);
    if (emitted_out != NULL)
        *emitted_out = w.found;
    if (w.failed)
        return w.err_status == AREA_NO_MEMORY ? AREA_POINTS_NO_MEMORY
               : w.err_status == AREA_IO_ERROR ? AREA_POINTS_IO_ERROR
                                               : AREA_POINTS_DATA_ERROR;
    return w.emit_stopped ? AREA_POINTS_STOPPED : AREA_POINTS_OK;
}

/* ---- Spatially separated Top-K Hotspots & Exact Diverging Time-Diff PNG Renderer (v2.3) ---- */

/* Self-contained v1 tile pixel counter so area.c never depends on linking render.o (preserves step-19 standalone builds). */
static void hotspot_v1_count_cell(const struct tilefile *tf, unsigned zoom, uint64_t first, uint64_t end,
                                  unsigned depth, unsigned px, unsigned py, uint64_t start,
                                  uint64_t counts[RENDER_PIXELS])
{
    uint64_t n = end - first;
    unsigned side = (unsigned)RENDER_SIDE >> depth;
    if (n == 0u)
        return;
    if (side == 1u) {
        counts[(py << 8) | px] += n;
        return;
    }
    if (n <= (uint64_t)side * (uint64_t)side * 4u) {
        unsigned shift = 24u - zoom;
        for (uint64_t i = first; i < end; i++) {
            uint32_t wx = 0u, wy = 0u;
            geo_split(tilefile_code(tf, i), &wx, &wy);
            counts[(((wy >> shift) & 0xFFu) << 8) | ((wx >> shift) & 0xFFu)]++;
        }
        return;
    }
    uint64_t quarter = UINT64_C(1) << (2u * (31u - zoom - depth));
    uint64_t cut[5] = {first, 0u, 0u, 0u, end};
    for (unsigned k = 1u; k < 4u; k++)
        cut[k] = tilefile_lower_bound(tf, cut[k - 1u], end, start + (uint64_t)k * quarter);
    unsigned half = side / 2u;
    for (unsigned k = 0u; k < 4u; k++)
        hotspot_v1_count_cell(tf, zoom, cut[k], cut[k + 1u], depth + 1u, px + (k & 1u) * half, py + (k >> 1) * half,
                              start + (uint64_t)k * quarter, counts);
}

void area_v1_tile_counts(const struct tilefile *tf, unsigned z, uint32_t tx, uint32_t ty,
                         uint64_t counts[RENDER_PIXELS], uint64_t *points_out)
{
    memset(counts, 0, RENDER_PIXELS * sizeof *counts);
    if (points_out != NULL)
        *points_out = 0u;
    if (tf == NULL || tf->header.count == 0u || z > GEO_MAX_ZOOM || (tx >> z) != 0u || (ty >> z) != 0u)
        return;
    uint64_t start = z == 0u ? 0u : geo_code(tx << (32u - z), ty << (32u - z));
    uint64_t first = z == 0u ? 0u : tilefile_lower_bound(tf, 0u, tf->header.count, start);
    uint64_t end = tf->header.count;
    if (z > 0u) {
        uint64_t span = UINT64_C(1) << (2u * (32u - z));
        if (start <= UINT64_MAX - span)
            end = tilefile_lower_bound(tf, first, tf->header.count, start + span);
    }
    hotspot_v1_count_cell(tf, z, first, end, 0u, 0u, 0u, start, counts);
    if (points_out != NULL)
        *points_out = end - first;
}

static int hotspot_tile_counts(const struct tilefile *tf, unsigned z, uint32_t tx, uint32_t ty, int has_time,
                               int64_t t0, int64_t t1, uint64_t counts[RENDER_PIXELS])
{
    uint64_t pts = 0u;
    int rc = 0;
    if (has_time) {
        rc = tilefile_tile_counts_time(tf, z, tx, ty, t0, t1, counts, &pts);
    } else if (tf->format == TILEFILE_FORMAT_V2) {
        rc = tilefile_tile_counts_v2(tf, z, tx, ty, counts, &pts);
    } else {
        area_v1_tile_counts(tf, z, tx, ty, counts, NULL);
        return AREA_OK;
    }
    if (rc == 0)
        return AREA_OK;
    return rc == -2 ? AREA_NO_MEMORY : rc == -4 ? AREA_IO_ERROR : AREA_DATA_ERROR;
}

static int64_t diff_u64_clamped(uint64_t b, uint64_t a)
{
    if (b >= a) {
        uint64_t d = b - a;
        return d > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)d;
    }
    uint64_t d = a - b;
    return d > (uint64_t)INT64_MAX ? INT64_MIN : -(int64_t)d;
}

static void pick_top_cells(const struct area_box *box, const uint64_t *cell_a, const uint64_t *cell_b,
                           const uint8_t *peak_sub, uint32_t gw, uint32_t gh, uint32_t tx0, uint32_t ty0, unsigned z,
                           uint32_t sup_r, uint32_t max_k, int kind, uint8_t *used, struct area_hotspots_result *out)
{
    uint32_t gcells = gw * gh;
    memset(used, 0, gcells);
    uint64_t pix_w = UINT64_C(1) << (24u - z);
    uint64_t cspan = UINT64_C(4) * pix_w;
    unsigned z_sug = z <= 2u ? (z + 6u) : z <= 8u ? (z + 4u) : z <= 14u ? (z + 3u) : 18u;
    if (z_sug > 18u)
        z_sug = 18u;

    for (uint32_t pick = 0u; pick < max_k; pick++) {
        uint64_t best = 0u;
        uint32_t best_i = 0u;
        for (uint32_t i = 0u; i < gcells; i++) {
            if (used[i])
                continue;
            uint64_t score = 0u;
            if (kind == 0) {
                score = cell_a[i];
            } else if (kind > 0) {
                score = cell_b[i] > cell_a[i] ? (cell_b[i] - cell_a[i]) : 0u;
            } else {
                score = cell_a[i] > cell_b[i] ? (cell_a[i] - cell_b[i]) : 0u;
            }
            if (score > best) {
                best = score;
                best_i = i;
            }
        }
        if (best == 0u)
            break;

        uint32_t gx = best_i % gw;
        uint32_t gy = best_i / gw;
        uint32_t x_lo = gx > sup_r ? gx - sup_r : 0u;
        uint32_t x_hi = gx + sup_r < gw ? gx + sup_r : gw - 1u;
        uint32_t y_lo = gy > sup_r ? gy - sup_r : 0u;
        uint32_t y_hi = gy + sup_r < gh ? gy + sup_r : gh - 1u;
        for (uint32_t yy = y_lo; yy <= y_hi; yy++) {
            for (uint32_t xx = x_lo; xx <= x_hi; xx++)
                used[yy * gw + xx] = 1u;
        }

        uint32_t p_tx = tx0 + (gx / 64u);
        uint32_t p_ty = ty0 + (gy / 64u);
        uint8_t sub = peak_sub[best_i];
        uint32_t sub_x = (uint32_t)(sub & 3u);
        uint32_t sub_y = (uint32_t)((sub >> 2) & 3u);
        uint32_t cell_px = (gx % 64u) * 4u;
        uint32_t cell_py = (gy % 64u) * 4u;
        uint64_t tile_x0 = (uint64_t)p_tx << (32u - z);
        uint64_t tile_y0 = (uint64_t)p_ty << (32u - z);
        uint64_t cx0 = tile_x0 + (uint64_t)cell_px * pix_w;
        uint64_t cy0 = tile_y0 + (uint64_t)cell_py * pix_w;
        uint64_t cx1_inc = cx0 + cspan - 1u;
        uint64_t cy1_inc = cy0 + cspan - 1u;

        /* Clip cell geometry to exact requested bbox so returned bbox & center never escape `box`,
         * and midpoint-encoded interior edges round-trip identically through area_parse_bbox(). */
        uint64_t ix0 = cx0 > (uint64_t)box->x0 ? cx0 : (uint64_t)box->x0;
        uint64_t ix1 = cx1_inc < (uint64_t)box->x1 ? cx1_inc : (uint64_t)box->x1;
        uint64_t iy0 = cy0 > (uint64_t)box->y0 ? cy0 : (uint64_t)box->y0;
        uint64_t iy1 = cy1_inc < (uint64_t)box->y1 ? cy1_inc : (uint64_t)box->y1;
        if (ix0 > ix1)
            ix0 = ix1;
        if (iy0 > iy1)
            iy0 = iy1;

        double wx = (double)(cx0 + (uint64_t)sub_x * pix_w) + 0.5 * (double)pix_w;
        double wy = (double)(cy0 + (uint64_t)sub_y * pix_w) + 0.5 * (double)pix_w;
        double min_wx = (double)ix0 + 0.5, max_wx = (double)ix1 + 0.5;
        double min_wy = (double)iy0 + 0.5, max_wy = (double)iy1 + 0.5;
        if (wx < min_wx)
            wx = min_wx;
        else if (wx > max_wx)
            wx = max_wx;
        if (wy < min_wy)
            wy = min_wy;
        else if (wy > max_wy)
            wy = max_wy;

        struct area_hotspot *h = &out->items[out->count++];
        h->west = ix0 == (uint64_t)box->x0 ? box->west : geo_lon(min_wx);
        h->east = ix1 == (uint64_t)box->x1 ? box->east : geo_lon(max_wx);
        h->north = iy0 == (uint64_t)box->y0 ? box->north : geo_lat(min_wy);
        h->south = iy1 == (uint64_t)box->y1 ? box->south : geo_lat(max_wy);
        h->lon = geo_lon(wx);
        h->lat = geo_lat(wy);
        if (h->lon < h->west)
            h->lon = h->west;
        else if (h->lon > h->east)
            h->lon = h->east;
        if (h->lat < h->south)
            h->lat = h->south;
        else if (h->lat > h->north)
            h->lat = h->north;
        h->zoom = z;
        h->zoom_suggest = z_sug;
        h->kind = kind;
        if (kind == 0) {
            h->count = cell_a[best_i];
            h->count_a = 0u;
            h->count_b = 0u;
            h->delta = 0;
        } else {
            h->count = cell_b[best_i];
            h->count_a = cell_a[best_i];
            h->count_b = cell_b[best_i];
            h->delta = diff_u64_clamped(cell_b[best_i], cell_a[best_i]);
            if (kind > 0)
                out->surge_count++;
            else
                out->drop_count++;
        }
    }
}

static int hotspot_tf_tile_cb(void *ctx, unsigned z, uint32_t tx, uint32_t ty, int has_time, int64_t t0, int64_t t1,
                              uint64_t counts[RENDER_PIXELS])
{
    return hotspot_tile_counts((const struct tilefile *)ctx, z, tx, ty, has_time, t0, t1, counts);
}

static int hotspot_tf_box_cb(void *ctx, const struct area_box *box, int has_time, int64_t t0, int64_t t1,
                             uint64_t *count_out)
{
    const struct tilefile *tf = (const struct tilefile *)ctx;
    return has_time ? area_count_checked_time(tf, box, t0, t1, count_out, NULL)
                    : area_count_checked(tf, box, count_out, NULL);
}

int area_hotspots_with_ops(uint64_t total_count, int has_time_index, const struct area_box *box, int has_time,
                           int64_t t0, int64_t t1, int has_diff, int64_t t0b, int64_t t1b, uint32_t max_k,
                           const struct area_hotspot_ops *ops, struct area_hotspots_result *out)
{
    if (out != NULL)
        memset(out, 0, sizeof *out);
    if (ops == NULL || ops->tile_counts == NULL || ops->box_count == NULL || box == NULL || out == NULL)
        return AREA_DATA_ERROR;
    if (box->x0 > box->x1 || box->y0 > box->y1)
        return AREA_DATA_ERROR;
    if (has_diff && !has_time)
        return AREA_DATA_ERROR;
    if (has_time && !has_time_index)
        return AREA_DATA_ERROR;
    if (has_time && t0 > t1)
        return AREA_DATA_ERROR;
    if (has_diff && t0b > t1b)
        return AREA_DATA_ERROR;
    if (max_k == 0u)
        max_k = 5u;
    if (max_k > AREA_HOTSPOTS_MAX)
        max_k = AREA_HOTSPOTS_MAX;

    /* Pick tightest tile zoom (1..20) covering `box` in at most 2x2=4 tiles (z=1 always fits in 2x2). */
    unsigned z = 1u;
    for (unsigned try_z = 20u; try_z > 1u; try_z--) {
        unsigned sh_try = 32u - try_z;
        uint32_t tx_a = box->x0 >> sh_try, tx_b = box->x1 >> sh_try;
        uint32_t ty_a = box->y0 >> sh_try, ty_b = box->y1 >> sh_try;
        if (tx_b - tx_a <= 1u && ty_b - ty_a <= 1u) {
            z = try_z;
            break;
        }
    }
    out->eval_zoom = z;
    if (total_count == 0u)
        return AREA_OK;

    unsigned sh = 32u - z;
    uint32_t tx0 = box->x0 >> sh, tx1 = box->x1 >> sh;
    uint32_t ty0 = box->y0 >> sh, ty1 = box->y1 >> sh;
    uint32_t nx = tx1 - tx0 + 1u, ny = ty1 - ty0 + 1u;
    uint32_t gw = nx * 64u, gh = ny * 64u;
    uint32_t gcells = gw * gh;

    int owned_a = 0;
    uint64_t *counts_a = tilefile_counts_acquire(&owned_a);
    uint64_t *counts_b = has_diff ? sys_malloc(RENDER_PIXELS * sizeof *counts_b) : NULL;
    uint64_t *cell_a = sys_calloc(gcells, sizeof *cell_a);
    uint64_t *cell_b = has_diff ? sys_calloc(gcells, sizeof *cell_b) : NULL;
    uint64_t *peak_a = sys_calloc(gcells, sizeof *peak_a);
    uint64_t *peak_b = has_diff ? sys_calloc(gcells, sizeof *peak_b) : NULL;
    uint8_t *sub_a = sys_calloc(gcells, sizeof *sub_a);
    uint8_t *sub_b = has_diff ? sys_calloc(gcells, sizeof *sub_b) : NULL;
    uint8_t *used = sys_calloc(gcells, sizeof *used);

    int rc = AREA_OK;
    if (counts_a == NULL || cell_a == NULL || peak_a == NULL || sub_a == NULL || used == NULL ||
        (has_diff && (counts_b == NULL || cell_b == NULL || peak_b == NULL || sub_b == NULL))) {
        rc = AREA_NO_MEMORY;
        goto cleanup;
    }

    uint64_t tile_span = UINT64_C(1) << sh;
    unsigned pix_sh = 24u - z;
    uint64_t pix_w = UINT64_C(1) << pix_sh;
    uint64_t cspan = UINT64_C(4) * pix_w;

    for (uint32_t ty = ty0; ty <= ty1; ty++) {
        uint64_t tile_y0 = (uint64_t)ty << sh;
        uint64_t tile_y1 = tile_y0 + tile_span - 1u;
        if ((uint64_t)box->y0 > tile_y1 || (uint64_t)box->y1 < tile_y0)
            continue;
        uint32_t py_lo = (uint64_t)box->y0 > tile_y0 ? (uint32_t)(((uint64_t)box->y0 - tile_y0) >> pix_sh) : 0u;
        uint32_t py_hi = (uint64_t)box->y1 < tile_y1 ? (uint32_t)(((uint64_t)box->y1 - tile_y0) >> pix_sh) : 255u;
        if (py_hi > 255u)
            py_hi = 255u;

        for (uint32_t tx = tx0; tx <= tx1; tx++) {
            uint64_t tile_x0 = (uint64_t)tx << sh;
            uint64_t tile_x1 = tile_x0 + tile_span - 1u;
            if ((uint64_t)box->x0 > tile_x1 || (uint64_t)box->x1 < tile_x0)
                continue;
            uint32_t px_lo = (uint64_t)box->x0 > tile_x0 ? (uint32_t)(((uint64_t)box->x0 - tile_x0) >> pix_sh) : 0u;
            uint32_t px_hi = (uint64_t)box->x1 < tile_x1 ? (uint32_t)(((uint64_t)box->x1 - tile_x0) >> pix_sh) : 255u;
            if (px_hi > 255u)
                px_hi = 255u;

            rc = ops->tile_counts(ops->ctx, z, tx, ty, has_time, t0, t1, counts_a);
            if (rc != AREA_OK)
                goto cleanup;
            if (has_diff) {
                rc = ops->tile_counts(ops->ctx, z, tx, ty, 1, t0b, t1b, counts_b);
                if (rc != AREA_OK)
                    goto cleanup;
            }

            uint32_t ox = (tx - tx0) * 64u;
            uint32_t oy = (ty - ty0) * 64u;
            for (uint32_t py = py_lo; py <= py_hi; py++) {
                uint32_t gy = oy + (py >> 2);
                uint32_t row_off = py << 8;
                uint32_t cell_row = gy * gw;
                uint8_t sy_bits = (uint8_t)((py & 3u) << 2);
                for (uint32_t px = px_lo; px <= px_hi; px++) {
                    uint64_t va = counts_a[row_off | px];
                    uint64_t vb = has_diff ? counts_b[row_off | px] : 0u;
                    if (va == 0u && vb == 0u)
                        continue;
                    uint32_t gx = ox + (px >> 2);
                    uint32_t ci = cell_row + gx;
                    uint8_t sub = (uint8_t)(sy_bits | (px & 3u));
                    cell_a[ci] += va;
                    if (!has_diff) {
                        if (va > peak_a[ci]) {
                            peak_a[ci] = va;
                            sub_a[ci] = sub;
                        }
                    } else {
                        cell_b[ci] += vb;
                        if (vb > va && (vb - va) > peak_a[ci]) {
                            peak_a[ci] = vb - va;
                            sub_a[ci] = sub;
                        }
                        if (va > vb && (va - vb) > peak_b[ci]) {
                            peak_b[ci] = va - vb;
                            sub_b[ci] = sub;
                        }
                    }
                }
            }
        }
    }

    if (remote_missing != 0u)
        goto cleanup; /* which cells are empty isn't known yet, and counting in all of them would ask for too much */

    /* Exact boundary-cell clipping: interior cells already equal exact /count; only non-empty cells that
     * straddle box->x0/x1/y0/y1 are recounted against their exact world-unit intersection with `box`. */
    uint32_t min_gx = gw, max_gx = 0u, min_gy = gh, max_gy = 0u;
    int any_pix = 0;
    for (uint32_t gy = 0u; gy < gh; gy++) {
        uint32_t p_ty = ty0 + (gy / 64u);
        uint64_t cy0 = ((uint64_t)p_ty << sh) + (uint64_t)((gy % 64u) * 4u) * pix_w;
        uint64_t cy1_inc = cy0 + cspan - 1u;
        int y_straddle = cy0 < (uint64_t)box->y0 || cy1_inc > (uint64_t)box->y1;
        uint32_t cell_row = gy * gw;
        for (uint32_t gx = 0u; gx < gw; gx++) {
            uint32_t ci = cell_row + gx;
            if (cell_a[ci] == 0u && (!has_diff || cell_b[ci] == 0u))
                continue;
            uint32_t p_tx = tx0 + (gx / 64u);
            uint64_t cx0 = ((uint64_t)p_tx << sh) + (uint64_t)((gx % 64u) * 4u) * pix_w;
            uint64_t cx1_inc = cx0 + cspan - 1u;
            int straddle = y_straddle || cx0 < (uint64_t)box->x0 || cx1_inc > (uint64_t)box->x1;
            if (straddle) {
                uint64_t ix0 = cx0 > (uint64_t)box->x0 ? cx0 : (uint64_t)box->x0;
                uint64_t ix1 = cx1_inc < (uint64_t)box->x1 ? cx1_inc : (uint64_t)box->x1;
                uint64_t iy0 = cy0 > (uint64_t)box->y0 ? cy0 : (uint64_t)box->y0;
                uint64_t iy1 = cy1_inc < (uint64_t)box->y1 ? cy1_inc : (uint64_t)box->y1;
                if (ix0 > ix1 || iy0 > iy1) {
                    cell_a[ci] = 0u;
                    if (has_diff)
                        cell_b[ci] = 0u;
                } else {
                    struct area_box cbox = {
                        .x0 = (uint32_t)ix0,
                        .y0 = (uint32_t)iy0,
                        .x1 = (uint32_t)ix1,
                        .y1 = (uint32_t)iy1,
                        .west = 0.0,
                        .south = 0.0,
                        .east = 0.0,
                        .north = 0.0,
                    };
                    uint64_t exact_a = 0u;
                    rc = ops->box_count(ops->ctx, &cbox, has_time, t0, t1, &exact_a);
                    if (rc != AREA_OK)
                        goto cleanup;
                    cell_a[ci] = exact_a;
                    if (has_diff) {
                        uint64_t exact_b = 0u;
                        rc = ops->box_count(ops->ctx, &cbox, 1, t0b, t1b, &exact_b);
                        if (rc != AREA_OK)
                            goto cleanup;
                        cell_b[ci] = exact_b;
                    }
                }
            }
            if (cell_a[ci] == 0u && (!has_diff || cell_b[ci] == 0u))
                continue;
            if (!any_pix) {
                min_gx = max_gx = gx;
                min_gy = max_gy = gy;
                any_pix = 1;
            } else {
                if (gx < min_gx)
                    min_gx = gx;
                if (gx > max_gx)
                    max_gx = gx;
                if (gy < min_gy)
                    min_gy = gy;
                if (gy > max_gy)
                    max_gy = gy;
            }
        }
    }

    if (any_pix) {
        uint32_t span_x = max_gx - min_gx + 1u;
        uint32_t span_y = max_gy - min_gy + 1u;
        uint32_t span_m = span_x > span_y ? span_x : span_y;
        uint32_t sup_r = span_m / 12u;
        if (sup_r < 2u)
            sup_r = 2u;
        if (sup_r > 4u)
            sup_r = 4u;

        if (!has_diff) {
            pick_top_cells(box, cell_a, NULL, sub_a, gw, gh, tx0, ty0, z, sup_r, max_k, 0, used, out);
        } else {
            pick_top_cells(box, cell_a, cell_b, sub_a, gw, gh, tx0, ty0, z, sup_r, max_k, 1, used, out);
            pick_top_cells(box, cell_a, cell_b, sub_b, gw, gh, tx0, ty0, z, sup_r, max_k, -1, used, out);
        }
    }

cleanup:
    free(used);
    free(sub_b);
    free(sub_a);
    free(peak_b);
    free(peak_a);
    free(cell_b);
    free(cell_a);
    free(counts_b);
    tilefile_counts_release(counts_a, owned_a);
    return rc;
}

int area_hotspots_checked(const struct tilefile *tf, const struct area_box *box, int has_time, int64_t t0, int64_t t1,
                          int has_diff, int64_t t0b, int64_t t1b, uint32_t max_k, struct area_hotspots_result *out)
{
    if (tf == NULL) {
        if (out != NULL)
            memset(out, 0, sizeof *out);
        return AREA_DATA_ERROR;
    }
    struct area_hotspot_ops ops = {
        .tile_counts = hotspot_tf_tile_cb,
        .box_count = hotspot_tf_box_cb,
        .ctx = (void *)(uintptr_t)tf,
    };
    return area_hotspots_with_ops(tf->header.count, tilefile_has_time(tf), box, has_time, t0, t1, has_diff, t0b, t1b,
                                  max_k, &ops, out);
}

static void diff_store_be32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

static size_t diff_put_chunk(unsigned char *p, const char *type, const unsigned char *data, uint32_t len)
{
    diff_store_be32(p, len);
    memcpy(p + 4, type, 4);
    if (len > 0u)
        memcpy(p + 8, data, len);
    diff_store_be32(p + 8 + len, (uint32_t)crc32(0u, p + 4, len + 4u));
    return 12u + (size_t)len;
}

static void diff_interp_stop(const unsigned char stops[3][3], double t, unsigned char out[3])
{
    double pos = t * 2.0;
    int s = pos >= 2.0 ? 1 : (int)pos;
    double f = pos - (double)s;
    for (int k = 0; k < 3; k++)
        out[k] = (unsigned char)lround((double)stops[s][k] + ((double)stops[s + 1][k] - (double)stops[s][k]) * f);
}

int area_render_diff_png(const uint64_t counts_a[RENDER_PIXELS], const uint64_t counts_b[RENDER_PIXELS],
                         uint64_t max_scale, unsigned char **png_out, size_t *size_out)
{
    if (counts_a == NULL || counts_b == NULL || png_out == NULL || size_out == NULL)
        return -1;
    *png_out = NULL;
    *size_out = 0u;

    /* 65-color indexed diverging palette: 0 = transparent (B == A),
     * 1..32 = Royal Blue -> Sky Cyan -> Ice Cyan (drops, B < A),
     * 33..64 = Crimson Red -> Vivid Orange -> Hot Yellow (surges, B > A). */
    static const unsigned char DROP_STOPS[3][3] = {{0x1d, 0x4e, 0xd8}, {0x38, 0xbd, 0xf8}, {0xe0, 0xf2, 0xfe}};
    static const unsigned char SURGE_STOPS[3][3] = {{0xb9, 0x1c, 0x1c}, {0xf9, 0x73, 0x16}, {0xfe, 0xf0, 0x8a}};
    unsigned char plte[65 * 3];
    plte[0] = plte[1] = plte[2] = 0u;
    for (unsigned i = 0u; i < 32u; i++) {
        double t = (double)i / 31.0;
        diff_interp_stop(DROP_STOPS, t, &plte[(1u + i) * 3u]);
        diff_interp_stop(SURGE_STOPS, t, &plte[(33u + i) * 3u]);
    }

    const size_t raw_size = (size_t)RENDER_SIDE * (1u + (size_t)RENDER_SIDE);
    unsigned char *raw = sys_malloc(raw_size);
    if (raw == NULL)
        return -1;

    double inv_log_max = max_scale <= 1u ? 0.0 : 1.0 / log((double)max_scale);
    for (size_t y = 0u; y < (size_t)RENDER_SIDE; y++) {
        unsigned char *row = raw + y * (1u + (size_t)RENDER_SIDE);
        row[0] = 0u;
        const size_t off = y * (size_t)RENDER_SIDE;
        for (size_t x = 0u; x < (size_t)RENDER_SIDE; x++) {
            uint64_t a = counts_a[off + x];
            uint64_t b = counts_b[off + x];
            if (a == b) {
                row[1u + x] = 0u;
            } else {
                int surge = b > a;
                uint64_t mag = surge ? (b - a) : (a - b);
                double t = max_scale <= 1u ? 1.0 : log((double)mag) * inv_log_max;
                if (t < 0.0)
                    t = 0.0;
                else if (t > 1.0)
                    t = 1.0;
                unsigned lvl = (unsigned)lround(t * 31.0 + RENDER_HALF_UP);
                if (lvl > 31u)
                    lvl = 31u;
                row[1u + x] = (unsigned char)((surge ? 33u : 1u) + lvl);
            }
        }
    }

    z_stream zs;
    memset(&zs, 0, sizeof zs);
    if (deflateInit2(&zs, 1, Z_DEFLATED, 15, 8, Z_RLE) != Z_OK) {
        free(raw);
        return -1;
    }
    uLong zcap = deflateBound(&zs, (uLong)raw_size);
    unsigned char *zbuf = sys_malloc((size_t)zcap);
    if (zbuf == NULL) {
        deflateEnd(&zs);
        free(raw);
        return -1;
    }
    zs.next_in = raw;
    zs.avail_in = (uInt)raw_size;
    zs.next_out = zbuf;
    zs.avail_out = (uInt)zcap;
    int zrc = deflate(&zs, Z_FINISH);
    size_t zlen = (size_t)zs.total_out;
    deflateEnd(&zs);
    free(raw);
    if (zrc != Z_STREAM_END) {
        free(zbuf);
        return -1;
    }

    static const unsigned char SIG[8] = {0x89u, 'P', 'N', 'G', 0x0du, 0x0au, 0x1au, 0x0au};
    static const unsigned char IHDR[13] = {0, 0, 1, 0, 0, 0, 1, 0, 8, 3, 0, 0, 0};
    static const unsigned char TRNS[1] = {0u};
    size_t total = sizeof SIG + (12u + sizeof IHDR) + (12u + sizeof plte) + (12u + sizeof TRNS) + (12u + zlen) + 12u;
    unsigned char *out = sys_malloc(total);
    if (out == NULL) {
        free(zbuf);
        return -1;
    }
    unsigned char *p = out;
    memcpy(p, SIG, sizeof SIG);
    p += sizeof SIG;
    p += diff_put_chunk(p, "IHDR", IHDR, (uint32_t)sizeof IHDR);
    p += diff_put_chunk(p, "PLTE", plte, (uint32_t)sizeof plte);
    p += diff_put_chunk(p, "tRNS", TRNS, (uint32_t)sizeof TRNS);
    p += diff_put_chunk(p, "IDAT", zbuf, (uint32_t)zlen);
    p += diff_put_chunk(p, "IEND", NULL, 0u);
    free(zbuf);

    tilefile_inc_png_encodes(1u);
    *png_out = out;
    *size_out = (size_t)(p - out);
    return 0;
}

/* ============================================================================
 * Step 37 (v3.0.0): Exact Single-Polygon Counts, Histograms & Staged Exports
 * ============================================================================ */

void area_poly_default_limits(struct area_poly_limits *out)
{
    if (out == NULL)
        return;
    *out = (struct area_poly_limits){
        .max_cells = 131072u,
        .max_lower_bounds = 131072u,
        .max_geom_ops = 8388608u,
        .max_partial_pts = 524288u,
        .max_intervals = 16384u,
        .max_wm_positions = 4194304u,
        .max_payload_bytes = 134217728u,
        .max_export_considered = 262144u,
        .max_export_rows = 65536u,
    };
#ifdef GPSTILES_WASM
    out->max_payload_bytes = UINT64_MAX >> 16; /* the browser reader has no cache: this would count the same bytes again and again */
#endif
}

void area_poly_grow_limits(struct area_poly_limits *l, uint32_t files, uint32_t effort)
{
    uint32_t f = 1u;
    while (f * f < files)
        f++;
    f *= effort > 1u ? effort : 1u;
    l->max_cells *= f;
    l->max_lower_bounds *= f;
    l->max_geom_ops *= f;
    l->max_partial_pts *= f;
    l->max_intervals *= f;
    l->max_wm_positions *= f;
    l->max_payload_bytes *= f;
}

int area_poly_charge_shape(const struct area_polygon *poly, uint64_t *geom_ops)
{
    const uint64_t pairs = (uint64_t)poly->n * (poly->n - 3u) / 2u;
    if (pairs > *geom_ops)
        return -1;
    *geom_ops -= pairs;
    return 0;
}

static uint64_t poly_mag(int64_t d)
{
    return (uint64_t)(d < 0 ? -d : d); /* only differences of uint32_t: |d| <= 2^32 - 1 */
}

/* Exact sign of (b.x - a.x)*(p.y - a.y) - (b.y - a.y)*(p.x - a.x) in C11 without float or __int128. */
static NOINLINE int poly_orient(struct area_xy a, struct area_xy b, struct area_xy p)
{
    int64_t dx = (int64_t)b.x - (int64_t)a.x;
    int64_t dy = (int64_t)b.y - (int64_t)a.y;
    int64_t px = (int64_t)p.x - (int64_t)a.x;
    int64_t py = (int64_t)p.y - (int64_t)a.y;
    uint64_t l = poly_mag(dx) * poly_mag(py);
    uint64_t r = poly_mag(dy) * poly_mag(px);
    int ln = l != 0u && ((dx < 0) != (py < 0));
    int rn = r != 0u && ((dy < 0) != (px < 0));
    if (ln != rn)
        return ln ? -1 : 1;
    int cmp = (l > r) - (l < r);
    return ln ? -cmp : cmp;
}

static int poly_in_range(uint32_t v, uint32_t a, uint32_t b)
{
    uint32_t lo = a < b ? a : b;
    uint32_t hi = a < b ? b : a;
    return v >= lo && v <= hi;
}

static int poly_on_seg_box(struct area_xy a, struct area_xy b, struct area_xy p)
{
    return poly_in_range(p.x, a.x, b.x) && poly_in_range(p.y, a.y, b.y);
}

/* Closed segment intersection [a, b] n [c, d] != empty. */
static int poly_segs_intersect(struct area_xy a, struct area_xy b, struct area_xy c, struct area_xy d)
{
    uint32_t ab_x0 = a.x < b.x ? a.x : b.x, ab_x1 = a.x < b.x ? b.x : a.x;
    uint32_t cd_x0 = c.x < d.x ? c.x : d.x, cd_x1 = c.x < d.x ? d.x : c.x;
    if (ab_x1 < cd_x0 || cd_x1 < ab_x0)
        return 0;
    uint32_t ab_y0 = a.y < b.y ? a.y : b.y, ab_y1 = a.y < b.y ? b.y : a.y;
    uint32_t cd_y0 = c.y < d.y ? c.y : d.y, cd_y1 = c.y < d.y ? d.y : c.y;
    if (ab_y1 < cd_y0 || cd_y1 < ab_y0)
        return 0;
    int o1 = poly_orient(a, b, c);
    int o2 = poly_orient(a, b, d);
    int o3 = poly_orient(c, d, a);
    int o4 = poly_orient(c, d, b);
    if (o1 == 0 && poly_on_seg_box(a, b, c))
        return 1;
    if (o2 == 0 && poly_on_seg_box(a, b, d))
        return 1;
    if (o3 == 0 && poly_on_seg_box(c, d, a))
        return 1;
    if (o4 == 0 && poly_on_seg_box(c, d, b))
        return 1;
    return (o1 * o2 < 0) && (o3 * o4 < 0);
}

static int poly_valid_coord_token(const char *p, size_t len)
{
    if (len == 0u || len > 24u)
        return 0;
    size_t i = 0u;
    if (p[i] == '-')
        i++;
    if (i >= len || p[i] < '0' || p[i] > '9')
        return 0;
    while (i < len && p[i] >= '0' && p[i] <= '9')
        i++;
    if (i == len)
        return 1;
    if (p[i] != '.')
        return 0;
    i++;
    if (i >= len || p[i] < '0' || p[i] > '9')
        return 0;
    while (i < len && p[i] >= '0' && p[i] <= '9')
        i++;
    return i == len;
}

static enum area_status bad_poly(const char **why_out, const char *why)
{
    if (why_out != NULL)
        *why_out = why;
    return AREA_BAD_POLY;
}

enum area_status area_parse_poly_msg(const char *s, struct area_polygon *out, const char **why_out)
{
    if (out != NULL)
        memset(out, 0, sizeof *out);
    if (why_out != NULL)
        *why_out = "invalid polygon";
    if (s == NULL)
        return AREA_BAD_POLY;

    size_t slen = 0u;
    while (slen <= AREA_POLY_MAX_TEXT && s[slen] != '\0')
        slen++;
    if (slen > AREA_POLY_MAX_TEXT) {
        if (why_out != NULL)
            *why_out = "poly exceeds 3199 decoded bytes";
        return AREA_LIMIT;
    }
    if (slen == 0u)
        return bad_poly(why_out, "poly must list 3 to 64 lon,lat vertices");

    double v[2u * AREA_POLY_MAX_VERTS];
    const char *p = s;
    const char *end = s + slen;
    uint32_t n = 0u; /* numbers */

    for (;;) {
        const char *comma = memchr(p, ',', (size_t)(end - p));
        const char *tok_end = comma != NULL ? comma : end;
        size_t tlen = (size_t)(tok_end - p);
        if (!poly_valid_coord_token(p, tlen))
            return AREA_BAD_POLY;
        char num[25];
        memcpy(num, p, tlen);
        num[tlen] = '\0';
        double val = 0.0;
        if (import_parse_number(num, tlen, &val) != 0)
            return AREA_BAD_POLY;
        if (!((n & 1u) != 0u ? geo_valid_lat(val) : geo_valid_lon(val)))
            return bad_poly(why_out, "a corner of the polygon is outside the map");
        if (n < 2u * AREA_POLY_MAX_VERTS)
            v[n] = val;
        n++;
        if (comma == NULL)
            break;
        p = comma + 1;
    }
    return (n & 1u) != 0u ? AREA_BAD_POLY : area_make_poly(v, n / 2u, out, why_out);
}

enum area_status area_make_poly(const double *lonlat, uint32_t n, struct area_polygon *out, const char **why_out)
{
    if (out != NULL)
        memset(out, 0, sizeof *out);
    if (n > AREA_POLY_MAX_VERTS) {
        (void)bad_poly(why_out, "polygon exceeds 64 vertices");
        return AREA_LIMIT;
    }
    struct area_polygon poly;
    memset(&poly, 0, sizeof poly);
    struct area_box *b = &poly.bounds;
    *b = (struct area_box){.x0 = UINT32_MAX, .y0 = UINT32_MAX, .west = 180.0, .south = 90.0, .east = -180.0, .north = -90.0};
    for (uint32_t i = 0u; i < n; i++) {
        const double lon = lonlat[2u * i], lat = lonlat[2u * i + 1u];
        if (!geo_valid_lon(lon) || !geo_valid_lat(lat))
            return bad_poly(why_out, "a corner of the polygon is outside the map");
        const uint32_t x = lon == 180.0 ? UINT32_MAX : geo_world_x(lon), y = geo_world_y(lat);
        poly.v[i] = (struct area_xy){x, y};
        b->x0 = x < b->x0 ? x : b->x0;
        b->x1 = x > b->x1 ? x : b->x1;
        b->y0 = y < b->y0 ? y : b->y0;
        b->y1 = y > b->y1 ? y : b->y1;
        b->west = lon < b->west ? lon : b->west;
        b->east = lon > b->east ? lon : b->east;
        b->south = lat < b->south ? lat : b->south;
        b->north = lat > b->north ? lat : b->north;
    }
    if (n < AREA_POLY_MIN_VERTS)
        return bad_poly(why_out, "a polygon has 3 to 64 corners");
    if (poly.bounds.x1 - poly.bounds.x0 > (UINT32_C(1) << 31))
        return bad_poly(why_out, "the polygon is wider than 180 degrees");

    for (uint32_t i = 0u; i < n; i++) {
        for (uint32_t j = i + 1u; j < n; j++) {
            if (poly.v[i].x == poly.v[j].x && poly.v[i].y == poly.v[j].y)
                return bad_poly(why_out, "two corners of the polygon are at one place");
        }
    }
    for (uint32_t i = 0u; i < n; i++) {
        struct area_xy prev = poly.v[i == 0u ? n - 1u : i - 1u];
        struct area_xy curr = poly.v[i];
        struct area_xy next = poly.v[i + 1u == n ? 0u : i + 1u];
        if (poly_orient(prev, curr, next) == 0)
            return bad_poly(why_out, "three corners in a row are on one line");
    }
    for (uint32_t i = 0u; i < n; i++) {
        uint32_t in = i + 1u == n ? 0u : i + 1u;
        for (uint32_t j = i + 2u; j < n; j++) {
            if (i == 0u && j + 1u == n)
                continue; /* skip cyclic neighbor sharing v[0] */
            uint32_t jn = j + 1u == n ? 0u : j + 1u;
            if (poly_segs_intersect(poly.v[i], poly.v[in], poly.v[j], poly.v[jn]))
                return bad_poly(why_out, "two sides of the polygon cross or touch");
        }
    }

    poly.n = n;
    if (out != NULL)
        *out = poly;
    if (why_out != NULL)
        *why_out = NULL;
    return AREA_OK;
}

enum area_status area_parse_poly(const char *s, struct area_polygon *out)
{
    return area_parse_poly_msg(s, out, NULL);
}

/* Exact boundary-inclusive ST_Covers point-in-polygon. Returns 1 (covered), 0 (outside), or -1 (budget). */
static NOINLINE int poly_covers_budget(const struct area_polygon *poly, struct area_xy p, uint64_t *geom_left)
{
    if (p.x < poly->bounds.x0 || p.x > poly->bounds.x1 || p.y < poly->bounds.y0 || p.y > poly->bounds.y1)
        return 0;
    int inside = 0;
    uint32_t n = poly->n;
    for (uint32_t i = 0u; i < n; i++) {
        if (*geom_left == 0u)
            return -1;
        (*geom_left)--;
        struct area_xy a = poly->v[i];
        struct area_xy b = poly->v[i + 1u == n ? 0u : i + 1u];
        uint32_t ey0 = a.y < b.y ? a.y : b.y;
        uint32_t ey1 = a.y < b.y ? b.y : a.y;
        if (p.y < ey0 || p.y > ey1)
            continue;
        uint32_t ex0 = a.x < b.x ? a.x : b.x;
        uint32_t ex1 = a.x < b.x ? b.x : a.x;
        if (p.x > ex1)
            continue;
        if (a.y == b.y) {
            if (p.x >= ex0)
                return 1;
            continue;
        }
        int o = poly_orient(a, b, p);
        if (o == 0) {
            if (p.x >= ex0)
                return 1;
        } else if ((a.y > p.y) != (b.y > p.y) && ((o > 0) == (b.y > a.y))) {
            inside ^= 1;
        }
    }
    return inside;
}

enum { POLY_CELL_OUTSIDE = 0, POLY_CELL_INSIDE = 1, POLY_CELL_PARTIAL = 2 };

/* Sound 3-state classifier for closed cell [sx, ex] x [sy, ey]. Returns POLY_CELL_* or -1 on budget. */
static NOINLINE int poly_classify_cell(const struct area_polygon *poly, uint32_t sx, uint32_t sy, uint32_t ex,
                                            uint32_t ey, uint64_t *geom_left)
{
    uint32_t n = poly->n;
    const struct area_xy cs[4] = {{sx, sy}, {ex, sy}, {sx, ey}, {ex, ey}};
    for (uint32_t i = 0u; i < n; i++) {
        if (*geom_left == 0u)
            return -1;
        (*geom_left)--;
        struct area_xy a = poly->v[i];
        struct area_xy b = poly->v[i + 1u == n ? 0u : i + 1u];
        uint32_t ex0 = a.x < b.x ? a.x : b.x, ex1 = a.x < b.x ? b.x : a.x;
        if (ex1 < sx || ex0 > ex)
            continue;
        uint32_t ey0 = a.y < b.y ? a.y : b.y, ey1 = a.y < b.y ? b.y : a.y;
        if (ey1 < sy || ey0 > ey)
            continue;
        int mn = 1, mx = -1;
        for (unsigned k = 0u; k < 4u; k++) {
            int s = poly_orient(a, b, cs[k]);
            if (s < mn)
                mn = s;
            if (s > mx)
                mx = s;
        }
        if (mn <= 0 && mx >= 0)
            return POLY_CELL_PARTIAL;
    }
    int cov = poly_covers_budget(poly, cs[0], geom_left);
    if (cov < 0)
        return -1;
    return cov ? POLY_CELL_INSIDE : POLY_CELL_OUTSIDE;
}

struct poly_walk {
    const struct tilefile *tf;
    struct gpt2_cursor *cur;
    const struct area_polygon *poly;
    struct wm_interval *iv;
    uint32_t iv_len;
    uint32_t iv_cap;
    uint32_t iv_max;
    uint64_t cells_left;
    uint64_t lb_left;
    uint64_t geom_left;
    uint64_t partial_pts_left;
    int failed;
    enum area_status err_status;
    const char *why;
};

static const char POLY_LIMIT_WORK[] = "polygon query exceeded work budget";
static const char POLY_LIMIT_EXPORT[] = "polygon export exceeded budget; pass a smaller limit";

static void poly_set_limit(struct poly_walk *w, const char *why)
{
    if (!w->failed) {
        w->failed = 1;
        w->err_status = AREA_LIMIT;
        w->why = why;
    }
}

static uint64_t poly_search_bound(struct poly_walk *w, uint64_t lo, uint64_t hi, uint64_t value)
{
    if (w->failed)
        return hi;
    if (w->lb_left == 0u) {
        poly_set_limit(w, POLY_LIMIT_WORK);
        return hi;
    }
    w->lb_left--;
    if (w->cur != NULL) {
        uint64_t idx = hi;
        if (gpt2_lower_bound(w->cur, lo, hi, value, &idx, NULL) != 0) {
            w->failed = 1;
            w->err_status = area_err_from_gpt2(gpt2_cursor_error(w->cur)->code);
            if (w->err_status == AREA_LIMIT)
                w->why = POLY_LIMIT_WORK;
            return hi;
        }
        return idx;
    }
    return tilefile_lower_bound_counted(w->tf, lo, hi, value, NULL);
}

static int poly_append_interval(struct poly_walk *w, uint64_t a, uint64_t b)
{
    if (w->failed || a == b)
        return w->failed ? -1 : 0;
    if (w->iv_len > 0u) {
        uint64_t prev_b = w->iv[w->iv_len - 1u].b;
        if (a < prev_b) {
            w->failed = 1;
            w->err_status = AREA_DATA_ERROR;
            tilefile_record_error("area", "overlapping interval during polygon walk", a, 1, 0);
            return -1;
        }
        if (a == prev_b) {
            w->iv[w->iv_len - 1u].b = b;
            return 0;
        }
    }
    if (w->iv_len >= w->iv_max) {
        poly_set_limit(w, "polygon exceeded merged spatial interval limit");
        return -1;
    }
    if (w->iv_len >= w->iv_cap) {
        uint32_t ncap = w->iv_cap == 0u ? 64u : (w->iv_cap <= w->iv_max / 2u ? w->iv_cap * 2u : w->iv_max);
        if (ncap > w->iv_max)
            ncap = w->iv_max;
        size_t ncap_sz = ncap;
        if (ncap_sz > SIZE_MAX / sizeof *w->iv) {
            w->failed = 1;
            w->err_status = AREA_NO_MEMORY;
            tilefile_record_error("area", "out of memory", 0, 0, ENOMEM);
            return -1;
        }
        struct wm_interval *next = sys_realloc(w->iv, (size_t)ncap * sizeof *w->iv);
        if (next == NULL) {
            w->failed = 1;
            w->err_status = AREA_NO_MEMORY;
            tilefile_record_error("area", "out of memory", 0, 0, ENOMEM);
            return -1;
        }
        w->iv = next;
        w->iv_cap = ncap;
    }
    w->iv[w->iv_len++] = (struct wm_interval){a, b};
    return 0;
}

struct poly_leaf_ctx {
    struct poly_walk *w;
    uint64_t cur_pos;
    uint64_t run_start;
    uint64_t run_end;
    int run_open;
    int cb_stopped;
};

static int poly_leaf_cb(const uint64_t *keys, size_t n, void *uctx)
{
    struct poly_leaf_ctx *lc = uctx;
    struct poly_walk *w = lc->w;
    for (size_t i = 0u; i < n; i++) {
        uint32_t x = 0u, y = 0u;
        geo_split(keys[i], &x, &y);
        int cov = poly_covers_budget(w->poly, (struct area_xy){x, y}, &w->geom_left);
        if (cov < 0) {
            poly_set_limit(w, POLY_LIMIT_WORK);
            lc->cb_stopped = 1;
            return 1;
        }
        uint64_t pos = lc->cur_pos++;
        if (cov) {
            if (!lc->run_open) {
                lc->run_open = 1;
                lc->run_start = pos;
            }
            lc->run_end = pos + 1u;
        } else if (lc->run_open) {
            lc->run_open = 0;
            if (poly_append_interval(w, lc->run_start, lc->run_end) != 0) {
                lc->cb_stopped = 1;
                return 1;
            }
        }
    }
    return 0;
}

static void poly_walk_node(struct poly_walk *w, unsigned level, uint32_t sx, uint32_t sy, uint64_t start,
                           uint64_t first, uint64_t end)
{
    if (w->failed || first == end)
        return;
    if (w->cells_left == 0u) {
        poly_set_limit(w, POLY_LIMIT_WORK);
        return;
    }
    w->cells_left--;

    uint32_t span = (uint32_t)((UINT64_C(1) << (32u - level)) - 1u);
    uint32_t ex = sx + span;
    uint32_t ey = sy + span;
    const struct area_box *b = &w->poly->bounds;
    if (ex < b->x0 || sx > b->x1 || ey < b->y0 || sy > b->y1)
        return;

    int cls;
    if (level == 32u) {
        int cov = poly_covers_budget(w->poly, (struct area_xy){sx, sy}, &w->geom_left);
        if (cov < 0) {
            poly_set_limit(w, POLY_LIMIT_WORK);
            return;
        }
        cls = cov ? POLY_CELL_INSIDE : POLY_CELL_OUTSIDE;
    } else {
        cls = poly_classify_cell(w->poly, sx, sy, ex, ey, &w->geom_left);
        if (cls < 0) {
            poly_set_limit(w, POLY_LIMIT_WORK);
            return;
        }
    }
    if (cls == POLY_CELL_OUTSIDE)
        return;
    if (cls == POLY_CELL_INSIDE) {
        (void)poly_append_interval(w, first, end);
        return;
    }

    if (level < 32u && end - first > SCAN_LIMIT) {
        uint32_t half = UINT32_C(1) << (31u - level);
        uint64_t quarter = UINT64_C(1) << (2u * (31u - level));
        uint64_t lo = first;
        unsigned lo_k = 0u;
        for (unsigned k = 0u; k < 4u && !w->failed && lo < end; k++) {
            uint32_t cx = sx + ((k & 1u) ? half : 0u);
            uint32_t cy = sy + ((k & 2u) ? half : 0u);
            uint32_t cex = cx + (half - 1u);
            uint32_t cey = cy + (half - 1u);
            if (cex < b->x0 || cx > b->x1 || cey < b->y0 || cy > b->y1)
                continue;
            uint64_t c_start = start + (uint64_t)k * quarter;
            uint64_t c_first = (lo_k == k) ? lo : poly_search_bound(w, lo, end, c_start);
            if (w->failed)
                return;
            uint64_t c_end = (k == 3u || c_first == end) ? end : poly_search_bound(w, c_first, end, c_start + quarter);
            if (w->failed)
                return;
            lo = c_end;
            lo_k = k + 1u;
            if (c_first < c_end)
                poly_walk_node(w, level + 1u, cx, cy, c_start, c_first, c_end);
        }
        return;
    }

    uint64_t n = end - first;
    if (n > w->partial_pts_left) {
        poly_set_limit(w, POLY_LIMIT_WORK);
        return;
    }
    w->partial_pts_left -= n;
    tilefile_explain_inc_edges(1u);

    struct poly_leaf_ctx lc = {.w = w, .cur_pos = first, .run_start = 0u, .run_end = 0u, .run_open = 0, .cb_stopped = 0};
    if (w->cur != NULL) {
        int rc = gpt2_scan(w->cur, first, end, poly_leaf_cb, &lc);
        if (rc < 0) {
            w->failed = 1;
            w->err_status = area_err_from_gpt2(gpt2_cursor_error(w->cur)->code);
            if (w->err_status == AREA_LIMIT && w->why == NULL)
                w->why = POLY_LIMIT_WORK;
            return;
        }
    } else {
        for (uint64_t pos = first; pos < end; pos++) {
            uint64_t code = tilefile_code(w->tf, pos);
            if (poly_leaf_cb(&code, 1u, &lc) != 0)
                break;
        }
    }
    if (lc.cb_stopped || w->failed)
        return;
    if (lc.cur_pos != end) {
        w->failed = 1;
        w->err_status = AREA_DATA_ERROR;
        tilefile_record_error("area", "polygon scan error", first, 1, 0);
        return;
    }
    if (lc.run_open)
        (void)poly_append_interval(w, lc.run_start, lc.run_end);
}

struct poly_stage_ctx {
    struct area_poly_row *rows;
    uint32_t staged;
    uint32_t want;
    const uint16_t *bkts;
    uint64_t base_pos;
    uint64_t cur_pos;
    int flt_active;
    uint32_t lo;
    uint32_t hi;
    int done;
};

static int poly_stage_cb(const uint64_t *keys, size_t n, void *uctx)
{
    struct poly_stage_ctx *sc = uctx;
    for (size_t i = 0u; i < n; i++) {
        uint16_t bkt = sc->bkts != NULL ? sc->bkts[sc->cur_pos - sc->base_pos] : 0u;
        sc->cur_pos++;
        if (sc->flt_active && (bkt < sc->lo || bkt > sc->hi))
            continue;
        uint32_t x = 0u, y = 0u;
        geo_split(keys[i], &x, &y);
        sc->rows[sc->staged++] = (struct area_poly_row){x, y, bkt};
        if (sc->staged == sc->want) {
            sc->done = 1;
            return 1;
        }
    }
    return 0;
}

static void *poly_alloc_array(size_t n, size_t elem_size)
{
    if (elem_size == 0u || n > SIZE_MAX / elem_size)
        return NULL;
    return sys_malloc(n * elem_size);
}

enum area_status area_poly_query_limits(const struct tilefile *tf, const struct area_polygon *poly,
                                        const struct area_poly_request *req,
                                        const struct area_poly_limits *limits,
                                        struct area_poly_result *out, const char **why_out)
{
    if (out != NULL)
        memset(out, 0, sizeof *out);
    if (why_out != NULL)
        *why_out = NULL;
    if (tf == NULL || poly == NULL || req == NULL || out == NULL ||
        poly->n < AREA_POLY_MIN_VERTS || poly->n > AREA_POLY_MAX_VERTS)
        return AREA_BAD_POLY;
    if (req->bins != 0u && (req->has_time || req->export_rows || req->include_time))
        return AREA_BAD_POLY;
    if (req->bins != 0u && req->bins != 64u && req->bins != 128u && req->bins != 256u)
        return AREA_BAD_POLY;
    if ((req->has_time || req->include_time || req->bins != 0u) && !tilefile_has_time(tf))
        return AREA_BAD_POLY;

    struct area_poly_limits lim;
    if (limits != NULL) {
        lim = *limits;
    } else {
        area_poly_default_limits(&lim);
        area_poly_grow_limits(&lim, 1u, req->effort);
    }

    struct area_poly_result local;
    memset(&local, 0, sizeof local);
    struct area_hist_map map = {0};
    if (req->bins != 0u) {
        int hrc = area_hist_prep(tf, req->bins, &local.hist, &map); /* one file: always at least one level */
        if (hrc != AREA_OK)
            return (enum area_status)hrc;
    }

    struct wm_time_filter flt = {0};
    const struct wm_index *wm = tilefile_has_time(tf) ? tilefile_wm(tf) : NULL;
    if (req->has_time) {
        if (wm_make_filter(wm_get_params(wm), req->t0, req->t1, &flt) != 0)
            return AREA_BAD_POLY;
    }

    uint64_t geom_left = lim.max_geom_ops;
    if (area_poly_charge_shape(poly, &geom_left) != 0) {
        if (why_out != NULL)
            *why_out = POLY_LIMIT_WORK;
        return AREA_LIMIT;
    }

    if (tf->header.count == 0u || (req->has_time && flt.empty)) {
        *out = local;
        return AREA_OK;
    }

    enum area_status st = AREA_OK;
    struct gpt2_cursor *cur = NULL;
    struct wm_cursor *wcur = NULL;
    struct wm_interval *iv = NULL;
    uint64_t *iv_counts = NULL;
    uint16_t *bkts = NULL;
    struct area_poly_row *rows = NULL;
    struct wm_work_budget io_budget = {
        .wm_positions_left = lim.max_wm_positions,
        .payload_bytes_left = lim.max_payload_bytes,
    };

    if (tf->format == TILEFILE_FORMAT_V2) {
        cur = gpt2_cursor_acquire(tf->v2);
        if (cur == NULL)
            goto oom;
        gpt2_cursor_set_budget(cur, &io_budget);
    }
    int need_wm = (req->bins != 0u) || (req->has_time && flt.active) || (req->export_rows && req->include_time);
    if (need_wm) {
        wcur = wm_cursor_acquire(wm);
        if (wcur == NULL)
            goto oom;
        wm_cursor_set_budget(wcur, &io_budget);
    }

    /* Phase 1: single quadtree spatial walk -> ordered, merged spatial intervals iv[0..iv_len).
     * Grow pw.iv dynamically from 64 up to lim.max_intervals to avoid multi-MiB upfront reservations. */
    struct poly_walk pw;
    memset(&pw, 0, sizeof pw);
    pw.tf = tf;
    pw.cur = cur;
    pw.poly = poly;
    pw.iv = NULL;
    pw.iv_cap = 0u;
    pw.iv_max = lim.max_intervals;
    pw.cells_left = lim.max_cells;
    pw.lb_left = lim.max_lower_bounds;
    pw.geom_left = geom_left;
    pw.partial_pts_left = lim.max_partial_pts;
    poly_walk_node(&pw, 0u, 0u, 0u, 0u, 0u, tf->header.count);
    iv = pw.iv;
    if (pw.failed) {
        st = pw.err_status;
        if (why_out != NULL && pw.why != NULL)
            *why_out = pw.why;
        goto cleanup;
    }

    if (pw.iv_len == 0u) {
        *out = local;
        goto cleanup;
    }

    /* Phase 2a: Histogram */
    if (req->bins != 0u) {
        uint64_t batch[AREA_HIST_MAX_BINS];
        if (wm_histogram_window(wcur, iv, pw.iv_len, map.depth, map.first, map.n, batch) != 0) {
            st = area_err_from_wm(wm_cursor_error(wcur));
            if (st == AREA_LIMIT && why_out != NULL)
                *why_out = POLY_LIMIT_WORK;
            goto cleanup;
        }
        uint64_t sum = 0u;
        for (size_t j = 0u; j < map.n; j++) {
            local.hist.counts[map.at + j] = batch[j];
            sum += batch[j];
        }
        local.hist.total = sum;
        local.total = sum;
        *out = local;
        goto cleanup;
    }

    /* Phase 2b: Count only */
    if (!req->export_rows) {
        uint64_t total = 0u;
        if (req->has_time && flt.active) {
            if (wm_range_count_total(wcur, iv, pw.iv_len, flt.lo, flt.hi, &total) != 0) {
                st = area_err_from_wm(wm_cursor_error(wcur));
                if (st == AREA_LIMIT && why_out != NULL)
                    *why_out = POLY_LIMIT_WORK;
                goto cleanup;
            }
        } else {
            for (uint32_t i = 0u; i < pw.iv_len; i++)
                total += iv[i].b - iv[i].a;
        }
        local.total = total;
        *out = local;
        goto cleanup;
    }

    /* Phase 2c: Pre-header staged polygon CSV export */
    uint64_t total = 0u;
    if (req->has_time && flt.active) {
        iv_counts = poly_alloc_array((size_t)pw.iv_len, sizeof *iv_counts);
        if (iv_counts == NULL)
            goto oom;
        if (wm_range_count_many(wcur, iv, pw.iv_len, flt.lo, flt.hi, iv_counts) != 0) {
            st = area_err_from_wm(wm_cursor_error(wcur));
            if (st == AREA_LIMIT && why_out != NULL)
                *why_out = POLY_LIMIT_EXPORT;
            goto cleanup;
        }
        for (uint32_t i = 0u; i < pw.iv_len; i++)
            total += iv_counts[i];
    } else {
        for (uint32_t i = 0u; i < pw.iv_len; i++)
            total += iv[i].b - iv[i].a;
    }

    uint64_t want64 = total < (uint64_t)req->limit ? total : (uint64_t)req->limit;
    if (want64 > (uint64_t)lim.max_export_rows) {
        st = AREA_LIMIT;
        if (why_out != NULL)
            *why_out = POLY_LIMIT_EXPORT;
        goto cleanup;
    }
    local.total = total;
    if (want64 == 0u) {
        *out = local;
        goto cleanup;
    }

    uint32_t want = (uint32_t)want64;
    rows = poly_alloc_array((size_t)want, sizeof *rows);
    if (rows == NULL)
        goto oom;

    uint64_t considered_left = lim.max_export_considered;
    uint32_t staged = 0u;
    int active_flt = req->has_time && flt.active;
    if (!active_flt && !req->include_time) {
        for (uint32_t i = 0u; i < pw.iv_len && staged < want; i++) {
            uint64_t len = iv[i].b - iv[i].a;
            uint64_t take = len < (uint64_t)(want - staged) ? len : (uint64_t)(want - staged);
            if (take > considered_left) {
                st = AREA_LIMIT;
                if (why_out != NULL)
                    *why_out = POLY_LIMIT_EXPORT;
                goto cleanup;
            }
            considered_left -= take;
            if (cur != NULL) {
                struct poly_stage_ctx sc = {
                    .rows = rows, .staged = staged, .want = want, .bkts = NULL,
                    .base_pos = iv[i].a, .cur_pos = iv[i].a, .flt_active = 0, .lo = 0u, .hi = 0u, .done = 0,
                };
                int rc = gpt2_scan(cur, iv[i].a, iv[i].a + take, poly_stage_cb, &sc);
                if (rc < 0) {
                    st = area_err_from_gpt2(gpt2_cursor_error(cur)->code);
                    if (st == AREA_LIMIT && why_out != NULL)
                        *why_out = POLY_LIMIT_EXPORT;
                    goto cleanup;
                }
                if (!sc.done && sc.cur_pos != iv[i].a + take) {
                    tilefile_record_error("area", "polygon scan error", iv[i].a, 1, 0);
                    st = AREA_DATA_ERROR;
                    goto cleanup;
                }
                staged = sc.staged;
            } else {
                for (uint64_t p = iv[i].a; p < iv[i].a + take; p++) {
                    uint32_t x = 0u, y = 0u;
                    geo_split(tilefile_code(tf, p), &x, &y);
                    rows[staged++] = (struct area_poly_row){x, y, 0u};
                }
            }
        }
    } else {
        bkts = sys_malloc(WM_EXTRACT_MAX * sizeof *bkts);
        if (bkts == NULL)
            goto oom;
        for (uint32_t i = 0u; i < pw.iv_len && staged < want; i++) {
            if (active_flt && iv_counts[i] == 0u)
                continue;
            uint64_t pos = iv[i].a;
            uint64_t end = iv[i].b;
            if (!active_flt && end - pos > (uint64_t)(want - staged))
                end = pos + (uint64_t)(want - staged);
            while (pos < end && staged < want) {
                uint64_t rem = end - pos;
                uint64_t chunk = rem > WM_EXTRACT_MAX ? WM_EXTRACT_MAX : rem;
                if (active_flt && chunk > 256u && (pos > iv[i].a || pos + chunk < iv[i].b)) {
                    uint64_t sub = 0u;
                    if (wm_range_count(wcur, pos, pos + chunk, flt.lo, flt.hi, &sub) != 0) {
                        st = area_err_from_wm(wm_cursor_error(wcur));
                        if (st == AREA_LIMIT && why_out != NULL)
                            *why_out = POLY_LIMIT_EXPORT;
                        goto cleanup;
                    }
                    if (sub == 0u) {
                        pos += chunk;
                        continue;
                    }
                }
                if (considered_left == 0u) {
                    st = AREA_LIMIT;
                    if (why_out != NULL)
                        *why_out = POLY_LIMIT_EXPORT;
                    goto cleanup;
                }
                if (chunk > considered_left)
                    chunk = considered_left;
                considered_left -= chunk;
                const struct wm_interval part = {pos, pos + chunk};
                const uint32_t lo = active_flt ? flt.lo : 0u, hi = active_flt ? flt.hi : UINT16_MAX;
                if (wm_extract_many(wcur, &part, 1u, lo, hi, req->include_time, bkts) != 0) {
                    st = area_err_from_wm(wm_cursor_error(wcur));
                    if (st == AREA_LIMIT && why_out != NULL)
                        *why_out = POLY_LIMIT_EXPORT;
                    goto cleanup;
                }
                struct poly_stage_ctx sc = {
                    .rows = rows, .staged = staged, .want = want, .bkts = bkts,
                    .base_pos = pos, .cur_pos = pos, .flt_active = active_flt, .lo = flt.lo, .hi = flt.hi, .done = 0,
                };
                int rc = gpt2_scan(cur, pos, pos + chunk, poly_stage_cb, &sc);
                if (rc < 0) {
                    st = area_err_from_gpt2(gpt2_cursor_error(cur)->code);
                    if (st == AREA_LIMIT && why_out != NULL)
                        *why_out = POLY_LIMIT_EXPORT;
                    goto cleanup;
                }
                if (!sc.done && sc.cur_pos != pos + chunk) {
                    tilefile_record_error("area", "polygon scan error", pos, 1, 0);
                    st = AREA_DATA_ERROR;
                    goto cleanup;
                }
                staged = sc.staged;
                pos += chunk;
            }
        }
    }

    if (staged != want) {
        tilefile_record_error("area", "polygon scan error", staged, 1, 0);
        st = AREA_DATA_ERROR;
        goto cleanup;
    }
    local.rows = rows;
    local.nrows = staged;
    rows = NULL; /* ownership transferred to out */
    *out = local;
    goto cleanup;

oom:
    tilefile_record_error("area", "out of memory", 0, 0, ENOMEM);
    st = AREA_NO_MEMORY;

cleanup:
    free(rows);
    free(bkts);
    free(iv_counts);
    free(iv);
    wm_cursor_release(wcur);
    gpt2_cursor_release(cur);
    return st;
}

enum area_status area_poly_walk_budget(const struct tilefile *tf, const struct area_polygon *poly,
                                       struct area_poly_limits *budget_io, struct wm_interval **iv_out,
                                       uint32_t *iv_len_out, const char **why_out)
{
    if (iv_out != NULL)
        *iv_out = NULL;
    if (iv_len_out != NULL)
        *iv_len_out = 0u;
    if (why_out != NULL)
        *why_out = NULL;
    if (tf == NULL || poly == NULL || budget_io == NULL || iv_out == NULL || iv_len_out == NULL ||
        poly->n < AREA_POLY_MIN_VERTS || poly->n > AREA_POLY_MAX_VERTS)
        return AREA_BAD_POLY;
    if (tf->header.count == 0u)
        return AREA_OK;

    struct wm_work_budget io_budget = {
        .wm_positions_left = budget_io->max_wm_positions,
        .payload_bytes_left = budget_io->max_payload_bytes,
    };
    struct gpt2_cursor *cur = NULL;
    if (tf->format == TILEFILE_FORMAT_V2) {
        cur = gpt2_cursor_acquire(tf->v2);
        if (cur == NULL) {
            tilefile_record_error("area", "out of memory", 0, 0, ENOMEM);
            return AREA_NO_MEMORY;
        }
        gpt2_cursor_set_budget(cur, &io_budget);
    }

    struct poly_walk pw;
    memset(&pw, 0, sizeof pw);
    pw.tf = tf;
    pw.cur = cur;
    pw.poly = poly;
    pw.iv = NULL;
    pw.iv_cap = 0u;
    pw.iv_max = budget_io->max_intervals;
    pw.cells_left = budget_io->max_cells;
    pw.lb_left = budget_io->max_lower_bounds;
    pw.geom_left = budget_io->max_geom_ops;
    pw.partial_pts_left = budget_io->max_partial_pts;
    poly_walk_node(&pw, 0u, 0u, 0u, 0u, 0u, tf->header.count);
    gpt2_cursor_release(cur);
    struct wm_interval *iv = pw.iv;

    budget_io->max_cells = pw.cells_left;
    budget_io->max_lower_bounds = pw.lb_left;
    budget_io->max_geom_ops = pw.geom_left;
    budget_io->max_partial_pts = pw.partial_pts_left;
    budget_io->max_wm_positions = io_budget.wm_positions_left;
    budget_io->max_payload_bytes = io_budget.payload_bytes_left;
    if (pw.failed) {
        free(iv);
        if (why_out != NULL && pw.why != NULL)
            *why_out = pw.why;
        return pw.err_status;
    }
    budget_io->max_intervals -= pw.iv_len;
    if (pw.iv_len == 0u) {
        free(iv);
        iv = NULL;
    }
    *iv_out = iv;
    *iv_len_out = pw.iv_len;
    return AREA_OK;
}

enum area_status area_poly_query(const struct tilefile *tf, const struct area_polygon *poly,
                                 const struct area_poly_request *req, struct area_poly_result *out)
{
    return area_poly_query_limits(tf, poly, req, NULL, out, NULL);
}
