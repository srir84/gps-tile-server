/* area.h: which points a box or a polygon holds, and what is counted from that: their number, histogram and densest places (DESIGN §5.6, §9.2 box rule). listing.h gives the points themselves.
 * The box is covered with Z-order squares: a square fully inside adds its slice length, a square on the
 * edge splits its parent slice into quarters that overlap the box (via bounded binary searches) until small,
 * then checks points one by one. */
#ifndef AREA_H
#define AREA_H

#include <stdint.h>

#include "gpt2.h"
#include "tilefile.h"

/* A box in world units, edges included: a point (x, y) is inside if x0 ≤ x ≤ x1 and y0 ≤ y ≤ y1. The
 * degrees it was given in (bbox), for an export to keep its rows inside them. */
struct area_box {
    uint32_t x0, y0, x1, y1;
    double west, south, east, north;
};

/* The box's sides, their bits lying as in a code. */
struct gpt2_box area_sides(const struct area_box *b);

/* Turns bbox=w,s,e,n text into a box (DESIGN §9.2): four plain decimal numbers, each in the valid input
 * range (§9.4), w ≤ e and s ≤ n. Returns 0, or -1 with *why saying what is wrong. */
int area_parse_bbox(const char *text, struct area_box *box, const char **why);
/* The same from numbers: west, south, east, north. */
int area_make_bbox(const double v[4], struct area_box *box, const char **why);

/* Work counters filled by area_count_stats / area_count_checked. */
struct area_stats {
    uint64_t searches;    /* calls to lower_bound */
    uint64_t comparisons; /* actual comparisons performed across those calls */
};

enum area_status {
    AREA_OK = 0,
    AREA_NO_MEMORY = -1,
    AREA_IO_ERROR = -2,
    AREA_DATA_ERROR = -3,
    AREA_LIMIT = -4,
    AREA_BAD_POLY = -5
};

/* What went wrong in one of these cursors. */
enum area_status area_gpt2_status(const struct gpt2_cursor *c);
enum area_status area_wm_status(const struct wm_cursor *c);

/* Checked box count: writes exact count to *count_out (and *stats if non-NULL). Returns AREA_OK (0),
 * or a negative enum area_status on OOM, I/O, or corrupt .gpt2 error. */
int area_count_checked(const struct tilefile *tf, const struct area_box *box, uint64_t *count_out,
                       struct area_stats *stats);

/* Of timed data: the points from t0 to t1, both included. A point's time is what the file knows of it: its second, or the start of its time step. */
int area_count_checked_time(const struct tilefile *tf, const struct area_box *box, int64_t t0, int64_t t1,
                            uint64_t *count_out, struct area_stats *stats);
/* Wavelet-Matrix time histogram for a spatial box (Step 28): req_bins must be 64, 128, or 256.
 * Always emits exact `bins == req_bins` entries, each `bin_buckets` (a power of two) time steps long. Bins begin at
 * multiples of their length on the file's time grid, so a file, its segments and their merge give the same bins. The
 * first one, at `t_epoch`, holds the first point; the `active_bins`-th holds the last, `max_bucket` steps after t_epoch.
 * Trailing counts[active_bins..bins) are 0, and sum(counts) == /count. */
#define AREA_HIST_MAX_BINS 256u
struct area_histogram {
    uint32_t requested_bins;
    uint32_t bins;
    uint32_t active_bins;
    int64_t t_epoch;
    uint32_t t_step;
    int64_t t_max;
    uint64_t max_bucket;
    uint64_t bin_buckets;
    uint64_t bin_seconds;
    uint64_t total;
    uint64_t counts[AREA_HIST_MAX_BINS];
};

/* The rows of a .gpt2 inside `box`, as sorted intervals: *iv_out (the caller frees it) and *n_out. AREA_LIMIT if there would
 * be more than `max` of them, 0 or more. (step 43) */
struct wm_interval;
int area_box_rows(const struct tilefile *tf, const struct area_box *box, size_t max, struct wm_interval **iv_out,
                  size_t *n_out);
int area_histogram_checked(const struct tilefile *tf, const struct area_box *box, uint32_t req_bins,
                           struct area_histogram *out, struct area_stats *stats);
#ifdef GPSTILES_WASM
int area_histogram_bins(const struct tilefile *tf, uint32_t req_bins, struct area_histogram *out); /* its bins without counts */
#endif

/* A timed file on its time grid: where the grid starts, and the grid buckets of the file's own bucket 0 (`base`), of its
 * first point (`lo`) and of its last (`hi`). A file without an epoch slot is its own grid: base = lo = 0. */
struct area_time_grid {
    int64_t epoch;
    uint64_t base, lo, hi;
};
int area_file_grid(const struct tilefile *tf, struct area_time_grid *out);

/* The bins for data in grid buckets lo..hi: the shortest (2^shift buckets) that cover it with at most req_bins. */
int area_hist_shape(uint64_t lo, uint64_t hi, uint32_t req_bins, int64_t grid_epoch, uint32_t step,
                    struct area_histogram *res, uint32_t *shift_out);

/* Where one file's points go: the n prefixes from `first` on, `depth` levels down its time index, are bins at, at + 1, ...
 * With depth 0 all of them are in bin `at`. */
struct area_hist_map {
    uint32_t depth, first, n, at;
};
/* `f` is the file on the grid of the whole histogram, bin0 the grid's number (bucket >> shift) of the first bin. */
int area_hist_map(const struct tilefile *tf, const struct area_time_grid *f, uint32_t shift, uint64_t bin0,
                  uint32_t active_bins, struct area_hist_map *out);
/* Adds one timed file's counts inside `box` to res->counts and res->total. */
int area_histogram_add(const struct tilefile *tf, const struct area_box *box, const struct area_hist_map *map,
                       struct area_histogram *res, struct area_stats *stats);

/* Spatially separated top-K hotspots (normal mode) or biggest surges & drops (diff mode) inside `box`.
 * Evaluates at most 2x2=4 tiles at the tightest covering zoom (1..20) via checked count paths, with exact
 * boundary-cell clipping via area_count_checked so no out-of-box points are ever counted and every returned
 * cell bbox/center lies strictly within `box`. */
#define AREA_HOTSPOTS_MAX 8u

struct area_hotspot {
    double lon, lat;
    double west, south, east, north;
    unsigned zoom;         /* tile zoom used for evaluation (1..20) */
    unsigned zoom_suggest; /* suggested map zoom to frame this cluster */
    uint64_t count;        /* count in normal mode, or count_b in diff mode */
    uint64_t count_a;      /* diff mode Window A count (0 in normal mode) */
    uint64_t count_b;      /* diff mode Window B count (0 in normal mode) */
    int64_t delta;         /* diff mode signed (B - A), clamped to INT64_MIN..INT64_MAX */
    int kind;              /* 0 = hotspot, 1 = surge (B > A), -1 = drop (A > B) */
};

struct area_hotspots_result {
    unsigned eval_zoom;
    uint32_t count;       /* total items populated (surges first, then drops in diff mode) */
    uint32_t surge_count; /* diff mode surge count */
    uint32_t drop_count;  /* diff mode drop count */
    struct area_hotspot items[AREA_HOTSPOTS_MAX * 2u];
};

struct area_hotspot_ops {
    int (*tile_counts)(void *ctx, unsigned z, uint32_t tx, uint32_t ty, int has_time, int64_t t0, int64_t t1,
                       uint64_t counts[256 * 256]);
    int (*box_count)(void *ctx, const struct area_box *box, int has_time, int64_t t0, int64_t t1, uint64_t *count_out);
    void *ctx;
};

int area_hotspots_with_ops(uint64_t total_count, int has_time_index, const struct area_box *box, int has_time,
                           int64_t t0, int64_t t1, int has_diff, int64_t t0b, int64_t t1b, uint32_t max_k,
                           const struct area_hotspot_ops *ops, struct area_hotspots_result *out);
int area_hotspots_checked(const struct tilefile *tf, const struct area_box *box, int has_time, int64_t t0, int64_t t1,
                          int has_diff, int64_t t0b, int64_t t1b, uint32_t max_k, struct area_hotspots_result *out);

/* Exact diverging 8-bit indexed PNG encoder for Time Diff tiles (B - A on symmetric log scale):
 * transparent for A == B, blue/cyan for drops (B < A), crimson/orange/yellow for surges (B > A).
 * Lives in area.c so Step 13 cross-builds against Step 12's src/render.c remain untouched. */
int area_render_diff_png(const uint64_t counts_a[256 * 256], const uint64_t counts_b[256 * 256], uint64_t max_scale,
                         unsigned char **png_out, size_t *size_out);

/* Exact 256x256 row-major pixel counts for a v1 .gpt tile (z <= 24, tx,ty < 2^z). Sets *points_out
 * when non-NULL. Exposed so .counts tiles work uniformly for both v1 .gpt and v2 .gpt2 (step 33). */
void area_v1_tile_counts(const struct tilefile *tf, unsigned z, uint32_t tx, uint32_t ty,
                         uint64_t counts[256 * 256], uint64_t *points_out);

/* Exact single-polygon queries (step 37): 3..64 snapped world-unit vertices, <= 3199 decoded bytes,
 * exact C11 integer ST_Covers predicates (boundary-inclusive, zero float/int128), fixed interval
 * buffer, and hard per-request CPU/IO/export budgets returning AREA_LIMIT (HTTP 422). */
#define AREA_POLY_MIN_VERTS 3u
#define AREA_POLY_MAX_VERTS 64u
#define AREA_POLY_MAX_TEXT 3199u

struct area_xy {
    uint32_t x, y;
};
/* On which side of the line from a to b is p? The exact sign of (b.x - a.x)*(p.y - a.y) - (b.y - a.y)*(p.x - a.x). */
int area_orient(struct area_xy a, struct area_xy b, struct area_xy p);

struct area_polygon {
    struct area_box bounds;
    struct area_xy v[AREA_POLY_MAX_VERTS];
    uint32_t n;
};

/* For struct gpt2_where: a polygon in the box `bounds`. ctx is a struct area_shape. */
struct area_shape {
    const struct area_polygon *poly;
    uint64_t geom_left; /* so many looks at a side are left. If they aren't enough, */
    int too_much;       /* this is set, and nothing more lies in the polygon */
};
enum gpt2_square area_shape_square(void *ctx, uint64_t low, uint64_t high);
int area_shape_has(struct area_shape *s, uint32_t x, uint32_t y); /* 1: this place lies in it */

struct area_row {
    uint32_t x, y;
    int64_t time;    /* if asked for, */
    uint64_t values; /* and all columns' numbers in one, as in struct column */
};

struct area_poly_request {
    int has_time, export_rows, include_time;
    int64_t t0, t1;
    uint32_t bins;  /* zero except histogram (64, 128, or 256) */
    uint32_t limit; /* zero except export */
    uint32_t effort; /* for area_poly_grow_limits, if no other limits are given; 0 is 1 */
};

struct area_poly_result {
    uint64_t total;
    struct area_histogram hist;
    struct area_row *rows;
    uint32_t nrows;
};

struct area_poly_limits {
    uint64_t max_cells;
    uint64_t max_lower_bounds;
    uint64_t max_geom_ops;
    uint64_t max_partial_pts;
    uint32_t max_intervals;
    uint64_t max_wm_positions;
    uint64_t max_payload_bytes;
    uint64_t max_export_considered;
    uint32_t max_export_rows;
};

void area_poly_default_limits(struct area_poly_limits *out);
#define AREA_POLY_ROWS_WHY "polygon export exceeded budget; pass a smaller limit"
/* The limits for a polygon asked of `files` files together, `effort` times as high as usual. A walk stops at squares of a few
 * points. K files of N/K points stop earlier than one file of N points, and need about sqrt(K) times its work in all: with
 * limits that grow like this, they answer the same polygons. The limit on exported rows stays. */
void area_poly_grow_limits(struct area_poly_limits *l, uint32_t files, uint32_t effort);
/* Takes the look at every pair of sides off a question's geometry operations, once the limits have grown. Returns -1 if there
 * are fewer. */
int area_poly_charge_shape(const struct area_polygon *poly, uint64_t *geom_ops);
enum area_status area_parse_poly(const char *s, struct area_polygon *out);
enum area_status area_parse_poly_msg(const char *s, struct area_polygon *out, const char **why_out);
/* The same from numbers: n pairs of longitude and latitude. */
enum area_status area_make_poly(const double *lonlat, uint32_t n, struct area_polygon *out, const char **why_out);
enum area_status area_poly_query(const struct tilefile *tf, const struct area_polygon *poly,
                                 const struct area_poly_request *req, struct area_poly_result *out);
enum area_status area_poly_query_limits(const struct tilefile *tf, const struct area_polygon *poly,
                                        const struct area_poly_request *req,
                                        const struct area_poly_limits *limits,
                                        struct area_poly_result *out, const char **why_out);
/* 0: no dataset can answer this, whatever its points are. */
int area_poly_request_ok(const struct area_polygon *poly, const struct area_poly_request *req);
/* The same for n files (1 to AREA_FILES_MOST) whose points belong together, in the order of their times, which don't overlap. A file without times counts whole. `limits` is for all of
 * them together. For a histogram out->hist has its shape already, and map[i] says where file i's points go in it. */
#define AREA_FILES_MOST 65u
enum area_status area_poly_query_files(const struct tilefile *const *tf, const struct area_hist_map *map, uint32_t n, const struct area_polygon *poly,
                                       const struct area_poly_request *req, const struct area_poly_limits *limits, struct area_poly_result *out, const char **why_out);
/* Runs Phase 1 polygon spatial walk on one tilefile against an in-out request-wide budget (shared across
 * manifest segments in step 38). On AREA_OK, caller frees *iv_out. Validation pairs are NOT debited here. */
enum area_status area_poly_walk_budget(const struct tilefile *tf, const struct area_polygon *poly,
                                       struct area_poly_limits *budget_io, struct wm_interval **iv_out,
                                       uint32_t *iv_len_out, const char **why_out);

/* Unchecked v1-compatible wrappers. */
uint64_t area_count(const struct tilefile *tf, const struct area_box *box);
uint64_t area_count_stats(const struct tilefile *tf, const struct area_box *box, struct area_stats *stats);

#endif
