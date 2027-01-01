/* Unit and random tests for src/area.c (TESTING.md §9, steps 7 & 37): box counts and box points against a slow
 * check of every point, for random boxes, boxes on square edges and pixel-sized boxes, bbox parsing, and
 * exact integer single-polygon parsing, 10,000-case differential coverage/histogram/export, and hard limits. */
#define _POSIX_C_SOURCE 200809L
#include "suites.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "area.h"
#include "build.h"
#include "cache.h"
#include "geo.h"
#include "gpt2.h"
#include "import.h"
#include "rows_in_box.h"
#include "wm.h"

#define POINTS 4000

static uint64_t codes[POINTS];
static unsigned char file[BUILD_HEADER_SIZE + 8 * POINTS];

static int compare_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* Clustered random points (with repeats and both world corners), sorted into a .gpt in `file`. */
static void make_points(struct tilefile *tf)
{
    uint32_t cx = (uint32_t)check_rand(), cy = (uint32_t)check_rand();
    for (size_t i = 0; i < POINTS; i++) {
        unsigned spread = (unsigned)(check_rand() % 33);
        uint64_t r = check_rand();
        uint32_t mask = spread == 32 ? UINT32_MAX : (uint32_t)((1ull << spread) - 1);
        codes[i] = i % 6 == 0 && i > 0 ? codes[i - 1] : geo_code(cx ^ ((uint32_t)r & mask), cy ^ ((uint32_t)(r >> 32) & mask));
    }
    codes[0] = 0;
    codes[1] = UINT64_MAX;
    qsort(codes, POINTS, sizeof codes[0], compare_u64);
    struct build_header h; /* stats a build could write: the whole world, at most 1 point per pixel */
    memset(&h, 0, sizeof h);
    h.count = POINTS;
    h.max_x = h.max_y = h.view_max_x = h.view_max_y = UINT32_MAX;
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++)
        h.max_pixel_count[z] = 1;
    build_encode_header(&h, file);
    for (size_t i = 0; i < POINTS; i++) {
        for (int k = 0; k < 8; k++)
            file[BUILD_HEADER_SIZE + 8 * i + (size_t)k] = (unsigned char)(codes[i] >> (8 * k));
    }
    tilefile_check(file, sizeof file, tf);
}

static int inside(uint64_t code, const struct area_box *b)
{
    uint32_t x, y;
    geo_split(code, &x, &y);
    return x >= b->x0 && x <= b->x1 && y >= b->y0 && y <= b->y1;
}

struct collected {
    uint64_t codes[POINTS];
    size_t n;
    size_t stop_after; /* emit returns 1 after this many */
};

/* Keeps an emitted point. More points than exist (a broken walk) stop the walk, for the counts to show it. */
static int collect(const struct area_row *row, void *context)
{
    struct collected *c = context;
    if (c->n == POINTS)
        return 1;
    c->codes[c->n++] = geo_code(row->x, row->y);
    return c->n == c->stop_after;
}

static uint64_t area_points(const struct tilefile *tf, const struct area_box *box, uint64_t limit, int (*row)(const struct area_row *row, void *ctx), void *ctx)
{
    uint64_t n = 0u;
    return rows_in_box(tf, NULL, box, 0, 0, 0, 0, limit, row, ctx, &n) == AREA_OK ? n : UINT64_MAX;
}

static uint32_t add_clamped(uint32_t a, uint32_t b)
{
    return b > UINT32_MAX - a ? UINT32_MAX : a + b;
}

/* A box: random, exactly one Z-order square, a square shifted by one unit, or one pixel. */
static struct area_box random_box(int kind)
{
    uint32_t x, y;
    geo_split(codes[check_rand() % POINTS], &x, &y);
    unsigned level = (unsigned)(check_rand() % 33);
    uint32_t span = (uint32_t)((UINT64_C(1) << (32 - level)) - 1); /* a square's last unit, from its corner */
    struct area_box b;
    if (kind == 0) { /* random size, near a point */
        b.x0 = x - (x < span / 2 ? x : span / 2);
        b.y0 = y - (y < span / 3 ? y : span / 3);
        b.x1 = add_clamped(b.x0, span);
        b.y1 = add_clamped(b.y0, span / 2);
    } else if (kind == 1) { /* exactly one square: its edges are where slices split */
        b.x0 = x & ~span;
        b.y0 = y & ~span;
        b.x1 = b.x0 + span;
        b.y1 = b.y0 + span;
    } else if (kind == 2) { /* a square moved one unit east and south: edge squares on every side */
        b.x0 = add_clamped(x & ~span, 1);
        b.y0 = add_clamped(y & ~span, 1);
        b.x1 = add_clamped(b.x0, span);
        b.y1 = add_clamped(b.y0, span);
    } else { /* a pixel at a random zoom, its own units from first to last: what hovering asks for */
        unsigned shift = 24 - (unsigned)(check_rand() % (GEO_MAX_ZOOM + 1));
        b.x0 = x >> shift << shift;
        b.y0 = y >> shift << shift;
        b.x1 = b.x0 + (((uint32_t)1 << shift) - 1);
        b.y1 = b.y0 + (((uint32_t)1 << shift) - 1);
    }
    return b;
}

static void box_count_and_points_equal_a_slow_check_of_every_point(void)
{
    struct tilefile tf;
    make_points(&tf);
    static struct collected got;
    for (int round = 0; round < 600; round++) {
        struct area_box b = random_box(round % 4);
        uint64_t slow = 0;
        for (size_t i = 0; i < POINTS; i++)
            slow += (uint64_t)inside(codes[i], &b);
        CHECK_EQ_U64(slow, area_count(&tf, &b));
        got.n = 0;
        got.stop_after = 0;
        CHECK_EQ_U64(slow, area_points(&tf, &b, UINT64_MAX, collect, &got));
        CHECK_EQ_U64(slow, got.n);
        size_t k = 0;
        for (size_t i = 0; i < POINTS; i++) { /* the same points, in file order */
            if (inside(codes[i], &b))
                CHECK_EQ_U64(codes[i], got.codes[k++]);
        }
        if (slow > 2) { /* a limit, and a receiver that stops early */
            got.n = 0;
            CHECK_EQ_U64(slow / 2, area_points(&tf, &b, slow / 2, collect, &got));
            CHECK_EQ_U64(slow / 2, got.n);
            got.n = 0;
            got.stop_after = 2;
            CHECK_EQ_U64(1, area_points(&tf, &b, UINT64_MAX, collect, &got));
            CHECK_EQ_U64(2, got.n);
        }
    }
    struct area_box world = {.x0 = 0, .y0 = 0, .x1 = UINT32_MAX, .y1 = UINT32_MAX};
    CHECK_EQ_U64(POINTS, area_count(&tf, &world));
}

static void bbox_text_is_checked_and_turned_into_world_units(void)
{
    struct area_box b;
    const char *why;
    CHECK(area_parse_bbox("-180,-85.05112877980659,180,85.05112877980659", &b, &why) == 0);
    CHECK(b.x0 == 0 && b.y0 == 0 && b.x1 == UINT32_MAX && b.y1 == UINT32_MAX); /* east edge 180 = the last unit */
    CHECK(area_parse_bbox("116.3,39.9,116.4,40", &b, &why) == 0);
    CHECK(b.x0 == geo_world_x(116.3) && b.x1 == geo_world_x(116.4));
    CHECK(b.y0 == geo_world_y(40) && b.y1 == geo_world_y(39.9)); /* north is the smaller y */
    CHECK(area_parse_bbox("1,2,1,2", &b, &why) == 0);           /* a single point is a box */
    const char *bad[] = {"",           "1,2,3",         "1,2,3,4,5",      "1,2,3,",      ",1,2,3",
                         "1,,2,3",     "a,2,3,4",       "nan,2,3,4",      "1,2,inf,4",   "1e999,2,3,4",
                         " 1,2,3,4",   "1,2,3,4 ",      "0x1,2,3,4",      "-181,0,0,1",  "0,-86,1,0",
                         "0,0,180.1,1", "0,0,1,85.06",  "2,0,1,1",        "0,2,1,1",     "1;2;3;4"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(area_parse_bbox(bad[i], &b, &why) != 0 && why != NULL);
}

static void make_gpt_buf(const uint64_t *pts, size_t n, unsigned char *buf, struct tilefile *tf)
{
    struct build_header h;
    memset(&h, 0, sizeof h);
    h.count = n;
    if (n > 0) {
        h.max_x = h.max_y = h.view_max_x = h.view_max_y = UINT32_MAX;
        for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++)
            h.max_pixel_count[z] = 1;
    }
    build_encode_header(&h, buf);
    for (size_t i = 0; i < n; i++) {
        for (int k = 0; k < 8; k++)
            buf[BUILD_HEADER_SIZE + 8 * i + (size_t)k] = (unsigned char)(pts[i] >> (8 * k));
    }
    CHECK(tilefile_check(buf, BUILD_HEADER_SIZE + 8 * n, tf) == TILEFILE_OK);
}

static void parent_narrowing_edge_cases_and_unsorted_safety(void)
{
    /* 1) West-half skip: 65 duplicates at the NW corner of each of the 4 world quadrants (260 points).
     * Querying the west half visits children 0 and 2, skipping child 1 (forces subdivision past SCAN_LIMIT). */
    uint64_t quad[260];
    uint32_t half = UINT32_C(1) << 31;
    uint64_t corners[4] = {geo_code(0, 0), geo_code(half, 0), geo_code(0, half), geo_code(half, half)};
    for (size_t k = 0; k < 4; k++) {
        for (size_t i = 0; i < 65; i++)
            quad[k * 65 + i] = corners[k];
    }
    qsort(quad, 260, sizeof quad[0], compare_u64);
    struct tilefile tf;
    make_gpt_buf(quad, 260, file, &tf);
    struct area_box west = {.x0 = 0, .y0 = 0, .x1 = half - 1, .y1 = UINT32_MAX};
    CHECK_EQ_U64(130, area_count(&tf, &west));
    static struct collected got;
    got.n = 0;
    got.stop_after = 0;
    CHECK_EQ_U64(130, area_points(&tf, &west, UINT64_MAX, collect, &got));
    CHECK_EQ_U64(130, got.n);
    for (size_t i = 0; i < got.n; i++) {
        uint32_t x, y;
        geo_split(got.codes[i], &x, &y);
        CHECK(x < half);
    }
    /* limit == 0 emits zero points and never invokes the callback. */
    got.n = 0;
    got.stop_after = 1;
    CHECK_EQ_U64(0, area_points(&tf, &west, 0, collect, &got));
    CHECK_EQ_U64(0, got.n);

    /* 2) Level-32 boundary: 65 copies of 0 and 65 copies of UINT64_MAX (forces subdivision all the way to level 32). */
    uint64_t extremes[130];
    for (size_t i = 0; i < 65; i++) {
        extremes[i] = 0;
        extremes[65 + i] = UINT64_MAX;
    }
    make_gpt_buf(extremes, 130, file, &tf);
    struct area_box se_unit = {.x0 = UINT32_MAX, .y0 = UINT32_MAX, .x1 = UINT32_MAX, .y1 = UINT32_MAX};
    struct area_box nw_unit = {.x0 = 0, .y0 = 0, .x1 = 0, .y1 = 0};
    CHECK_EQ_U64(65, area_count(&tf, &se_unit));
    CHECK_EQ_U64(65, area_count(&tf, &nw_unit));
    got.n = 0;
    got.stop_after = 0;
    CHECK_EQ_U64(65, area_points(&tf, &se_unit, UINT64_MAX, collect, &got));
    CHECK_EQ_U64(65, got.n);
    CHECK_EQ_U64(UINT64_MAX, got.codes[64]);

    /* 3) Unsorted corrupt .gpt in an exact-sized heap allocation: ASan catches any read past points[499],
     * and nested disjoint slices guarantee count <= header.count. */
    uint64_t shuffled[500];
    for (size_t i = 0; i < 500; i++)
        shuffled[i] = check_rand();
    unsigned char *unsorted_buf = malloc(BUILD_HEADER_SIZE + 8 * 500);
    CHECK(unsorted_buf != NULL);
    if (unsorted_buf != NULL) {
        make_gpt_buf(shuffled, 500, unsorted_buf, &tf);
        for (int round = 0; round < 50; round++) {
            uint32_t ax = (uint32_t)check_rand(), bx = (uint32_t)check_rand();
            uint32_t ay = (uint32_t)check_rand(), by = (uint32_t)check_rand();
            struct area_box b = {.x0 = ax < bx ? ax : bx, .y0 = ay < by ? ay : by, .x1 = ax < bx ? bx : ax, .y1 = ay < by ? by : ay};
            CHECK(area_count(&tf, &b) <= 500);
            got.n = 0;
            got.stop_after = 0;
            CHECK(area_points(&tf, &b, UINT64_MAX, collect, &got) <= 500);
            CHECK(got.n <= 500);
        }
        free(unsorted_buf);
    }
}

static void parent_narrowing_reduces_binary_search_comparisons(void)
{
    /* 65,536 points: 32,640 in NW quadrant (codes < 2^62), 256 tightly clustered across an edge in NE
     * quadrant (codes in [2^62, 2*2^62): 128 inside the box, 128 just west of it so end - first == 256
     * down 11 levels), and 32,640 in SE quadrant (codes >= 3*2^62). Placing the cluster between points
     * before and after it ensures BOTH lo > 0 AND end < count are narrowed on every level. */
    const size_t n = 65536;
    uint64_t *pts = malloc(n * sizeof *pts);
    unsigned char *buf = malloc(BUILD_HEADER_SIZE + 8 * n);
    CHECK(pts != NULL && buf != NULL);
    if (pts == NULL || buf == NULL) {
        free(buf);
        free(pts);
        return;
    }

    uint32_t half = UINT32_C(1) << 31;
    for (size_t i = 0; i < 32640; i++) {
        uint32_t x = (uint32_t)(check_rand() & (half - 1));
        uint32_t y = (uint32_t)(check_rand() & (half - 1));
        pts[i] = geo_code(x, y);                     /* NW: before NE in Morton order */
        pts[32640 + 256 + i] = geo_code(half + x, half + y); /* SE: after NE in Morton order */
    }
    /* Anchor inside NE quadrant (x >= half, y < half). */
    uint32_t bx = half + (UINT32_C(1) << 20);
    uint32_t by = UINT32_C(1) << 20;
    for (size_t i = 0; i < 128; i++) {
        pts[32640 + i] = geo_code(bx + (uint32_t)i, by + (uint32_t)i);           /* inside box */
        pts[32640 + 128 + i] = geo_code(bx - 1 - (uint32_t)i, by + (uint32_t)i); /* just west of box */
    }
    qsort(pts, n, sizeof pts[0], compare_u64);
    struct tilefile tf;
    make_gpt_buf(pts, n, buf, &tf);

    struct area_box box = {.x0 = bx, .y0 = by, .x1 = bx + 200, .y1 = by + 200};
    struct area_stats st;
    uint64_t got = area_count_stats(&tf, &box, &st);
    CHECK_EQ_U64(128, got);
    /* Level 1 narrows to [32640, 32896) in 2 searches (~32 probes total), then every deeper search has
     * width <= 256 (<= 9 probes); failing to narrow either lo or hi jumps probes past 15 * st.searches. */
    CHECK(st.searches > 0 && st.comparisons > 0);
    CHECK(st.comparisons < 300);
    CHECK(st.comparisons < st.searches * 11);

    /* Disjoint empty SW quadrant (x < half, y >= half): stops at level 1 with at most 2 searches. */
    struct area_box sw = {.x0 = 100, .y0 = half + 100, .x1 = 500, .y1 = half + 500};
    CHECK_EQ_U64(0, area_count_stats(&tf, &sw, &st));
    CHECK(st.searches <= 2 && st.comparisons <= 34);

    free(buf);
    free(pts);
}

/* ---- Step 37: Exact Integer Single-Polygon Tests (Grammar, Topology, 10,000 Differential, All 9 Limits) ---- */

static FILE *poly_test_open_tmp(void *ctx)
{
    (void)ctx;
    return tmpfile();
}

static void poly_put64(unsigned char *p, uint64_t v)
{
    for (unsigned k = 0u; k < 8u; k++)
        p[k] = (unsigned char)(v >> (8u * k));
}

/* Independent exact 128-bit schoolbook-limb orientation oracle (zero shared logic with src/area.c:poly_orient).
 * Splits |dx|, |dy|, |px|, |py| (< 2^32) into 16-bit limbs to form exact unsigned 64-bit products via
 * schoolbook partial sums, then compares signed 128-bit terms without relying on native 64x64 multiply. */
static uint64_t oracle_mul32_schoolbook(uint32_t u, uint32_t v)
{
    uint64_t u0 = u & 0xFFFFu, u1 = u >> 16;
    uint64_t v0 = v & 0xFFFFu, v1 = v >> 16;
    uint64_t p00 = u0 * v0;
    uint64_t mid = u0 * v1 + u1 * v0;
    uint64_t p11 = u1 * v1;
    return p00 + (mid << 16) + (p11 << 32);
}

static int oracle_orient(struct area_xy a, struct area_xy b, struct area_xy p)
{
    uint32_t dx_m = b.x >= a.x ? (b.x - a.x) : (a.x - b.x);
    int dx_s = (b.x > a.x) - (b.x < a.x);
    uint32_t dy_m = b.y >= a.y ? (b.y - a.y) : (a.y - b.y);
    int dy_s = (b.y > a.y) - (b.y < a.y);
    uint32_t px_m = p.x >= a.x ? (p.x - a.x) : (a.x - p.x);
    int px_s = (p.x > a.x) - (p.x < a.x);
    uint32_t py_m = p.y >= a.y ? (p.y - a.y) : (a.y - p.y);
    int py_s = (p.y > a.y) - (p.y < a.y);

    uint64_t t1 = oracle_mul32_schoolbook(dx_m, py_m);
    int s1 = dx_s * py_s;
    uint64_t t2 = oracle_mul32_schoolbook(dy_m, px_m);
    int s2 = dy_s * px_s;
    /* Want sign of (s1 * t1) - (s2 * t2) = (s1 * t1) + ((-s2) * t2). */
    int ns2 = -s2;
    if (s1 == 0)
        return ns2;
    if (ns2 == 0)
        return s1;
    if (s1 == ns2)
        return s1;
    if (t1 == t2)
        return 0;
    return t1 > t2 ? s1 : ns2;
}

static int oracle_covers_wn(const struct area_polygon *poly, struct area_xy p)
{
    int wn = 0;
    for (uint32_t i = 0u; i < poly->n; i++) {
        struct area_xy a = poly->v[i];
        struct area_xy b = poly->v[i + 1u == poly->n ? 0u : i + 1u];
        int o = oracle_orient(a, b, p);
        uint32_t x0 = a.x < b.x ? a.x : b.x, x1 = a.x < b.x ? b.x : a.x;
        uint32_t y0 = a.y < b.y ? a.y : b.y, y1 = a.y < b.y ? b.y : a.y;
        if (o == 0 && p.x >= x0 && p.x <= x1 && p.y >= y0 && p.y <= y1)
            return 1;
        if (a.y <= p.y) {
            if (b.y > p.y && o > 0)
                wn++;
        } else {
            if (b.y <= p.y && o < 0)
                wn--;
        }
    }
    return wn != 0;
}

static void poly_set_bounds(struct area_polygon *poly)
{
    poly->bounds.x0 = poly->bounds.x1 = poly->v[0].x;
    poly->bounds.y0 = poly->bounds.y1 = poly->v[0].y;
    for (uint32_t i = 1u; i < poly->n; i++) {
        if (poly->v[i].x < poly->bounds.x0) poly->bounds.x0 = poly->v[i].x;
        if (poly->v[i].x > poly->bounds.x1) poly->bounds.x1 = poly->v[i].x;
        if (poly->v[i].y < poly->bounds.y0) poly->bounds.y0 = poly->v[i].y;
        if (poly->v[i].y > poly->bounds.y1) poly->bounds.y1 = poly->v[i].y;
    }
}

struct poly_pt_rec {
    uint64_t code;
    int64_t ts;
    uint32_t x, y;
    uint16_t bkt;
};

static int compare_poly_rec(const void *pa, const void *pb)
{
    const struct poly_pt_rec *a = pa, *b = pb;
    if (a->code != b->code)
        return a->code < b->code ? -1 : 1;
    if (a->ts != b->ts)
        return a->ts < b->ts ? -1 : 1;
    return 0;
}

static void build_timed_v2_from_recs(const struct poly_pt_rec *recs, size_t n, uint32_t t_step,
                                     unsigned char **buf_out, size_t *len_out)
{
    *buf_out = NULL;
    *len_out = 0u;
    FILE *in = tmpfile();
    FILE *runs = tmpfile();
    FILE *out = tmpfile();
    CHECK(in != NULL && runs != NULL && out != NULL);
    unsigned char thdr[IMPORT_TIMED_HEADER_SIZE];
    import_encode_timed_header(thdr, (uint64_t)n);
    CHECK(fwrite(thdr, 1, sizeof thdr, in) == sizeof thdr);
    for (size_t i = 0u; i < n; i++) {
        unsigned char rec[16];
        poly_put64(rec, recs[i].code);
        poly_put64(rec + 8, (uint64_t)recs[i].ts);
        CHECK(fwrite(rec, 1, sizeof rec, in) == sizeof rec);
    }
    CHECK(fflush(in) == 0 && fseeko(in, 0, SEEK_SET) == 0);
    struct build *b = build_start(16384u, runs);
    CHECK(b != NULL && build_add_mode(b, in, 2) == BUILD_OK);
    struct build_finish_opts opts = {
        .format = BUILD_FORMAT_V2, .pyr_thresh = 4096u, .time_step = t_step, .open_tmp = poly_test_open_tmp};
    struct build_header hdr;
    size_t runs_used = 0u;
    CHECK(build_finish_opts(b, out, &opts, &hdr, &runs_used) == BUILD_OK);
    build_free(b);
    CHECK(fseeko(out, 0, SEEK_END) == 0);
    off_t sz = ftello(out);
    CHECK(sz > 0 && fseeko(out, 0, SEEK_SET) == 0);
    unsigned char *buf = malloc((size_t)sz);
    CHECK(buf != NULL && fread(buf, 1, (size_t)sz, out) == (size_t)sz);
    *buf_out = buf;
    *len_out = (size_t)sz;
    fclose(in);
    fclose(runs);
    fclose(out);
}

static void polygon_parsing_grammar_domain_and_topology(void)
{
    struct area_polygon p;
    const char *why = NULL;

    /* Valid triangles (CW & CCW), +180 edge snap, exact 24-byte token, exact 64 vertices. */
    CHECK(area_parse_poly_msg("-74.02,40.70,-73.96,40.70,-73.99,40.78", &p, &why) == AREA_OK && p.n == 3u);
    CHECK(area_parse_poly_msg("-74.02,40.70,-73.99,40.78,-73.96,40.70", &p, &why) == AREA_OK && p.n == 3u);
    CHECK(area_parse_poly_msg("179,0,180,0,179.5,1", &p, &why) == AREA_OK && p.v[1].x == UINT32_MAX);
    CHECK(area_parse_poly_msg("-0,0,1.0000000000000000000000,0,0.5,1", &p, &why) == AREA_OK); /* 24-byte token */

    /* 25-byte token rejected (AREA_BAD_POLY). */
    CHECK(area_parse_poly_msg("0,0,1.00000000000000000000000,0,0.5,1", &p, &why) == AREA_BAD_POLY);

    /* Exact 64-vertex convex polygon succeeds; 65-vertex returns AREA_LIMIT;
     * malformed extra tokens past 64 vertices (trailing comma, non-number, odd coord, empty) return AREA_BAD_POLY. */
    char ring64[2048], ring65[sizeof ring64 + 32], ring64_tc[sizeof ring64 + 16];
    size_t pos = 0u;
    for (int i = 0; i < 64; i++) {
        double ang = (double)i * (6.2831853071795864769 / 64.0);
        double c = cos(ang) * 5.0;
        double s = sin(ang) * 5.0;
        int wn = snprintf(ring64 + pos, sizeof ring64 - pos, "%s%.5f,%.5f", i > 0 ? "," : "", c, s);
        CHECK(wn > 0 && (size_t)wn < sizeof ring64 - pos);
        pos += (size_t)wn;
    }
    CHECK(area_parse_poly_msg(ring64, &p, &why) == AREA_OK && p.n == 64u);
    int wn65 = snprintf(ring65, sizeof ring65, "%s,0.1,0.2", ring64);
    CHECK(wn65 > 0 && (size_t)wn65 < sizeof ring65);
    CHECK(area_parse_poly_msg(ring65, &p, &why) == AREA_LIMIT);
    const char *bad_past64[] = {",", ",abc", ",0.1", ",,"};
    for (size_t i = 0u; i < sizeof bad_past64 / sizeof bad_past64[0]; i++) {
        int wnt = snprintf(ring64_tc, sizeof ring64_tc, "%s%s", ring64, bad_past64[i]);
        CHECK(wnt > 0 && (size_t)wnt < sizeof ring64_tc);
        CHECK(area_parse_poly_msg(ring64_tc, &p, &why) == AREA_BAD_POLY);
    }

    /* Decoded byte cap: exact 3199-byte valid 64-gon succeeds vs 3200 bytes -> AREA_LIMIT. */
    char valid3199[3205];
    size_t vp = 0u;
    for (int i = 0; i < 64; i++) {
        double ang = (double)i * (6.2831853071795864769 / 64.0);
        double c = cos(ang) * 5.0;
        double s = sin(ang) * 5.0;
        char sx[32], sy[32];
        int lx = snprintf(sx, sizeof sx, "%.5f", c);
        int ly = snprintf(sy, sizeof sy, "%.5f", s);
        CHECK(lx > 0 && ly > 0);
        /* Pad each coordinate with trailing fractional zeros to 24 B so 64 vertices = 64*48 + 127 commas = 3199 B exact. */
        while ((size_t)lx < 24u)
            sx[lx++] = '0';
        sx[lx] = '\0';
        while ((size_t)ly < 24u)
            sy[ly++] = '0';
        sy[ly] = '\0';
        int wn = snprintf(valid3199 + vp, sizeof valid3199 - vp, "%s%s,%s", i > 0 ? "," : "", sx, sy);
        CHECK(wn > 0 && (size_t)wn < sizeof valid3199 - vp);
        vp += (size_t)wn;
    }
    CHECK(vp == AREA_POLY_MAX_TEXT);
    CHECK(area_parse_poly_msg(valid3199, &p, &why) == AREA_OK && p.n == 64u);

    char long3200[3205];
    memset(long3200, '0', 3200u);
    long3200[3200] = '\0';
    CHECK(area_parse_poly_msg(long3200, &p, &why) == AREA_LIMIT);

    /* Syntax, domain, span > 2^31, repeated/collapsed vertices, collinear wraparound, self-crossing, T-touch. */
    const char *bad[] = {
        "",
        "0,0,1,0",                         /* < 3 vertices */
        "0,0,1,0,1",                       /* odd coord count */
        "0,0,1,0,1,1,",                    /* trailing comma */
        ",0,0,1,0,1,1",                    /* leading comma */
        "0,0,,1,0,1,1",                    /* empty field */
        " 0,0,1,0,1,1",                    /* leading space */
        "0,0,1,0,1,1 ",                    /* trailing space */
        "+0,0,1,0,1,1",                    /* plus sign */
        "0.,0,1,0,1,1",                    /* trailing dot */
        ".5,0,1,0,1,1",                    /* leading dot */
        "1e1,0,1,0,1,1",                   /* exponent */
        "nan,0,1,0,1,1",                   /* NaN */
        "inf,0,1,0,1,1",                   /* Inf */
        "-181,0,0,0,0,1",                  /* lon < -180 */
        "181,0,0,0,0,1",                   /* lon > 180 */
        "0,-86,1,0,0,1",                   /* lat < -GEO_MAX_LAT */
        "0,86,1,0,0,1",                    /* lat > GEO_MAX_LAT */
        "-100,0,100,0,0,10",               /* span 200 deg > 2^31 */
        "0,0,1,0,1,1,0,0",                 /* repeated closing vertex */
        "0,0,0,0,1,0,1,1",                 /* zero-length edge */
        "0,0,0.000000000001,0,1,0,1,1",    /* collapsed projected vertex */
        "0,0,1,0,2,0,1,1",                 /* consecutive collinear triple */
        "1,0,2,0,1,1,0,0",                 /* wraparound collinear triple (n-1, 0, 1) */
        "2,0,1,1,0,0,1,0",                 /* wraparound collinear triple (n-2, n-1, 0) */
        "0,0,2,0,1,0,1,1",                 /* 0-deg spike-back reversal */
        "0,0,2,2,2,0,0,2",                 /* bow-tie self-crossing */
        "0,0,4,0,4,4,2,0,0,4",             /* nonadjacent vertex touching edge (T-junction) */
    };
    for (size_t i = 0u; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(area_parse_poly_msg(bad[i], &p, &why) == AREA_BAD_POLY);
    CHECK(area_parse_poly_msg(NULL, &p, &why) == AREA_BAD_POLY);

    /* Exact span == 2^31 (-90 to +90 deg) is accepted. */
    CHECK(area_parse_poly_msg("-90,0,90,0,0,10", &p, &why) == AREA_OK);
    CHECK(p.bounds.x1 - p.bounds.x0 == (UINT32_C(1) << 31));
}

static void polygon_10000_seeded_differential_v1_and_v2(void)
{
    /* Build rich 2,500-point clustered + extreme + duplicate fixture as both v1 .gpt and timed v2 .gpt2. */
    const size_t N = 2500u;
    const int64_t t_base = INT64_C(1700000000);
    const uint32_t t_step = 60u;
    struct poly_pt_rec *recs = malloc(N * sizeof *recs);
    CHECK(recs != NULL);
    if (recs == NULL)
        return;

    uint32_t cx = UINT32_C(0x60000000), cy = UINT32_C(0x50000000);
    for (size_t i = 0u; i < N; i++) {
        uint32_t x, y;
        if (i < 40u) {
            /* World extremes & grid boundaries with duplicates */
            static const uint32_t xs[8] = {0u, 1u, 2u, UINT32_C(0x7FFFFFFF), UINT32_C(0x80000000), UINT32_MAX - 2u, UINT32_MAX - 1u, UINT32_MAX};
            static const uint32_t ys[5] = {0u, 1u, UINT32_C(0x80000000), UINT32_MAX - 1u, UINT32_MAX};
            x = xs[i % 8u];
            y = ys[(i / 8u) % 5u];
        } else if (i < 160u) {
            /* 120 identical duplicates at one integer point (forces level-32 fast take/drop) */
            x = cx + 100u;
            y = cy + 100u;
        } else if (i % 5u == 0u) {
            /* Duplicate of previous point with distinct signed timestamp */
            x = recs[i - 1u].x;
            y = recs[i - 1u].y;
        } else {
            unsigned spread = (unsigned)(check_rand() % 24u) + 1u;
            uint32_t mask = (UINT32_C(1) << spread) - 1u;
            x = (cx - (mask >> 1)) + ((uint32_t)check_rand() & mask);
            y = (cy - (mask >> 1)) + ((uint32_t)check_rand() & mask);
        }
        recs[i].x = x;
        recs[i].y = y;
        recs[i].code = geo_code(x, y);
        recs[i].ts = t_base + (int64_t)(check_rand() % 100000u);
    }
    qsort(recs, N, sizeof *recs, compare_poly_rec);
    int64_t t_min = recs[0].ts;
    for (size_t i = 1u; i < N; i++) {
        if (recs[i].ts < t_min)
            t_min = recs[i].ts;
    }
    for (size_t i = 0u; i < N; i++)
        recs[i].bkt = (uint16_t)(((uint64_t)recs[i].ts - (uint64_t)t_min) / t_step);

    /* Build v1 .gpt buffer */
    uint64_t *v1_codes = malloc(N * sizeof *v1_codes);
    unsigned char *v1_buf = malloc(BUILD_HEADER_SIZE + 8u * N);
    CHECK(v1_codes != NULL && v1_buf != NULL);
    for (size_t i = 0u; i < N; i++)
        v1_codes[i] = recs[i].code;
    struct tilefile tf_v1;
    make_gpt_buf(v1_codes, N, v1_buf, &tf_v1);

    /* Build timed v2 .gpt2 buffer (tested both uncached and with blkcache) */
    size_t v2_len = 0u;
    unsigned char *v2_buf = NULL;
    build_timed_v2_from_recs(recs, N, t_step, &v2_buf, &v2_len);
    CHECK(v2_buf != NULL);
    struct tilefile tf_v2;
    CHECK(tilefile_check(v2_buf, v2_len, &tf_v2) == TILEFILE_OK);
    struct blkcache *cache = blkcache_new_bytes(4u * 1024u * 1024u);
    CHECK(cache != NULL);

    /* Independent Python big-int golden vectors for Bezout +-1 / +-2 cross products (where float64 rounds to 0.0!). */
    {
        struct poly_pt_rec gpts[8] = {
            {.x = UINT32_C(0x7FFFFFFE), .y = UINT32_C(0x7FFFFFFD)}, /* bz1 cross = -1 -> OUTSIDE; bz2 cross > 0 -> INSIDE */
            {.x = UINT32_C(0x7FFFFFFD), .y = UINT32_C(0x7FFFFFFE)}, /* bz2 cross = +1 -> INSIDE */
            {.x = UINT32_C(0xBFFFFFFF), .y = UINT32_C(0x7FFFFFFF)}, /* tri2 exact midpoint ON edge (cross = 0) -> INSIDE */
            {.x = UINT32_C(0xBFFFFFFF), .y = UINT32_C(0x7FFFFFFE)}, /* tri2 1 unit outside -> OUTSIDE */
            {.x = UINT32_C(0xBFFFFFFF), .y = UINT32_C(0x80000000)}, /* tri2 1 unit inside -> INSIDE */
            {.x = UINT32_C(0xFFFFFFFE), .y = UINT32_C(0xFFFFFFFC)}, /* tri2 cross = -2 -> OUTSIDE */
            {.x = UINT32_C(0x80000000), .y = UINT32_C(1)},          /* tri2 cross = -2^31+2 -> OUTSIDE */
            {.x = UINT32_C(0x80000000), .y = UINT32_C(2)},          /* tri2 cross = +2 -> INSIDE */
        };
        uint64_t gcodes[8];
        for (size_t gi = 0u; gi < 8u; gi++) {
            gpts[gi].code = geo_code(gpts[gi].x, gpts[gi].y);
            gpts[gi].ts = t_base + (int64_t)gi * 60;
        }
        qsort(gpts, 8u, sizeof *gpts, compare_poly_rec);
        for (size_t gi = 0u; gi < 8u; gi++)
            gcodes[gi] = gpts[gi].code;
        unsigned char gv1_buf[BUILD_HEADER_SIZE + 8u * 8u];
        struct tilefile gtf1;
        make_gpt_buf(gcodes, 8u, gv1_buf, &gtf1);
        size_t gv2_len = 0u;
        unsigned char *gv2_buf = NULL;
        build_timed_v2_from_recs(gpts, 8u, t_step, &gv2_buf, &gv2_len);
        struct tilefile gtf2;
        CHECK(gv2_buf != NULL && tilefile_check(gv2_buf, gv2_len, &gtf2) == TILEFILE_OK);

        /* bz1: (0,0)-(0x7FFFFFFF,0x7FFFFFFE)-(0,0xFFFFFFFF): contains ONLY p1=(0x7FFFFFFD,0x7FFFFFFE) (count == 1). */
        struct area_polygon bz1 = {.n = 3u, .v = {{0u, 0u}, {UINT32_C(0x7FFFFFFF), UINT32_C(0x7FFFFFFE)}, {0u, UINT32_MAX}}};
        poly_set_bounds(&bz1);
        /* bz2: (0,0)-(0x7FFFFFFE,0x7FFFFFFF)-(0,0xFFFFFFFF): contains ONLY p1=(0x7FFFFFFD,0x7FFFFFFE) (count == 1). */
        struct area_polygon bz2 = {.n = 3u, .v = {{0u, 0u}, {UINT32_C(0x7FFFFFFE), UINT32_C(0x7FFFFFFF)}, {0u, UINT32_MAX}}};
        poly_set_bounds(&bz2);
        /* tri2: (0x7FFFFFFF,0)-(0xFFFFFFFF,0xFFFFFFFE)-(0x7FFFFFFF,0xFFFFFFFF): contains 3 of the 8 points. */
        struct area_polygon tri2 = {
            .n = 3u,
            .v = {{UINT32_C(0x7FFFFFFF), 0u}, {UINT32_MAX, UINT32_MAX - 1u}, {UINT32_C(0x7FFFFFFF), UINT32_MAX}},
        };
        poly_set_bounds(&tri2);
        struct area_poly_request greq = {0};
        struct area_poly_result gres;
        CHECK(area_poly_query(&gtf1, &bz1, &greq, &gres) == AREA_OK && gres.total == 1u);
        CHECK(area_poly_query(&gtf2, &bz1, &greq, &gres) == AREA_OK && gres.total == 1u);
        CHECK(area_poly_query(&gtf1, &bz2, &greq, &gres) == AREA_OK && gres.total == 1u);
        CHECK(area_poly_query(&gtf2, &bz2, &greq, &gres) == AREA_OK && gres.total == 1u);
        CHECK(area_poly_query(&gtf1, &tri2, &greq, &gres) == AREA_OK && gres.total == 3u);
        CHECK(area_poly_query(&gtf2, &tri2, &greq, &gres) == AREA_OK && gres.total == 3u);
        tilefile_close(&gtf2);
        free(gv2_buf);
    }

    /* 10,000 seeded differential polygon cases with independent RNG selection across shapes, formats & operations! */
    for (uint32_t tc = 0u; tc < 10000u; tc++) {
        if (tc == 5000u)
            tilefile_set_cache(&tf_v2, cache);

        struct area_polygon poly;
        memset(&poly, 0, sizeof poly);
        uint32_t kind = (uint32_t)(check_rand() % 10u);

        if (kind == 0u) {
            /* Axis-aligned rectangle -> also verify exact parity against bbox engine! */
            size_t pi = (size_t)(check_rand() % N);
            uint32_t w = 1u + (uint32_t)(check_rand() % 65536u);
            uint32_t h = 1u + (uint32_t)(check_rand() % 65536u);
            uint32_t x0 = recs[pi].x > w / 2u ? recs[pi].x - w / 2u : 0u;
            uint32_t y0 = recs[pi].y > h / 2u ? recs[pi].y - h / 2u : 0u;
            uint32_t x1 = add_clamped(x0, w);
            uint32_t y1 = add_clamped(y0, h);
            if (x1 == x0) x1 = x0 < UINT32_MAX ? x0 + 1u : x0 - 1u;
            if (y1 == y0) y1 = y0 < UINT32_MAX ? y0 + 1u : y0 - 1u;
            if (x0 > x1) { uint32_t t = x0; x0 = x1; x1 = t; }
            if (y0 > y1) { uint32_t t = y0; y0 = y1; y1 = t; }
            poly.n = 4u;
            poly.v[0] = (struct area_xy){x0, y0};
            poly.v[1] = (struct area_xy){x1, y0};
            poly.v[2] = (struct area_xy){x1, y1};
            poly.v[3] = (struct area_xy){x0, y1};
        } else if (kind == 1u) {
            /* Tiny 1-unit / 2-unit triangle inside a large quadtree cell (segment wholly inside cell!) */
            size_t pi = (size_t)(check_rand() % N);
            uint32_t x = recs[pi].x > UINT32_MAX - 4u ? UINT32_MAX - 4u : recs[pi].x;
            uint32_t y = recs[pi].y > UINT32_MAX - 4u ? UINT32_MAX - 4u : recs[pi].y;
            uint32_t d = 1u + (uint32_t)(check_rand() % 3u);
            poly.n = 3u;
            poly.v[0] = (struct area_xy){x, y};
            poly.v[1] = (struct area_xy){x + d, y};
            poly.v[2] = (struct area_xy){x, y + d};
        } else if (kind == 2u) {
            /* Concave U-shape / inward notch (breaks naive 4-corner-inside cell tests!) */
            uint32_t s = 10u + (uint32_t)(check_rand() % 200000u);
            uint32_t bx = cx - s, by = cy - s;
            poly.n = 8u;
            poly.v[0] = (struct area_xy){bx, by};
            poly.v[1] = (struct area_xy){bx + 3u * s, by};
            poly.v[2] = (struct area_xy){bx + 3u * s, by + 3u * s};
            poly.v[3] = (struct area_xy){bx + 2u * s, by + 3u * s};
            poly.v[4] = (struct area_xy){bx + 2u * s, by + s};
            poly.v[5] = (struct area_xy){bx + s, by + s};
            poly.v[6] = (struct area_xy){bx + s, by + 3u * s};
            poly.v[7] = (struct area_xy){bx, by + 3u * s};
        } else if (kind == 3u) {
            /* Extreme 32-bit coordinate products: span up to 2^31 at world corners (0,0) and (UINT32_MAX, UINT32_MAX) */
            if (tc & 16u) {
                poly.n = 3u;
                poly.v[0] = (struct area_xy){0u, 0u};
                poly.v[1] = (struct area_xy){UINT32_C(0x80000000), 1u};
                poly.v[2] = (struct area_xy){1u, UINT32_MAX};
            } else {
                poly.n = 3u;
                poly.v[0] = (struct area_xy){UINT32_MAX, UINT32_MAX};
                poly.v[1] = (struct area_xy){UINT32_C(0x7FFFFFFF), UINT32_MAX - 1u};
                poly.v[2] = (struct area_xy){UINT32_MAX - 1u, 0u};
            }
        } else if (kind == 4u) {
            /* Empty region far from cluster */
            uint32_t bx = UINT32_C(0x10000000) + (uint32_t)(check_rand() % 100000u);
            uint32_t by = UINT32_C(0x10000000) + (uint32_t)(check_rand() % 100000u);
            poly.n = 3u;
            poly.v[0] = (struct area_xy){bx, by};
            poly.v[1] = (struct area_xy){bx + 500u, by + 10u};
            poly.v[2] = (struct area_xy){bx + 200u, by + 500u};
        } else if (kind == 5u) {
            /* Concave 8-vertex star centered near cluster or duplicate point */
            uint32_t ox = (tc % 20u == 5u) ? (cx + 100u) : (cx + (uint32_t)(check_rand() % 4096u) - 2048u);
            uint32_t oy = (tc % 20u == 5u) ? (cy + 100u) : (cy + (uint32_t)(check_rand() % 4096u) - 2048u);
            uint32_t r1 = 200u + (uint32_t)(check_rand() % 50000u);
            uint32_t r2 = r1 / 3u;
            poly.n = 8u;
            poly.v[0] = (struct area_xy){ox, oy - r1};
            poly.v[1] = (struct area_xy){ox + r2, oy - r2};
            poly.v[2] = (struct area_xy){ox + r1, oy};
            poly.v[3] = (struct area_xy){ox + r2, oy + r2};
            poly.v[4] = (struct area_xy){ox, oy + r1};
            poly.v[5] = (struct area_xy){ox - r2, oy + r2};
            poly.v[6] = (struct area_xy){ox - r1, oy};
            poly.v[7] = (struct area_xy){ox - r2, oy - r2};
        } else {
            /* Random triangle / quad / pentagon near points, testing boundary hits & grid edges */
            size_t pi = (size_t)(check_rand() % N);
            uint32_t span = 4u + (uint32_t)(check_rand() % 500000u);
            uint32_t bx = recs[pi].x > span ? recs[pi].x - span / 2u : 0u;
            uint32_t by = recs[pi].y > span ? recs[pi].y - span / 2u : 0u;
            if (bx > UINT32_MAX - span) bx = UINT32_MAX - span;
            if (by > UINT32_MAX - span) by = UINT32_MAX - span;
            poly.n = 3u + (tc % 3u);
            if (poly.n == 3u) {
                poly.v[0] = (struct area_xy){bx, by};
                poly.v[1] = (struct area_xy){bx + span, by + (span / 5u)};
                poly.v[2] = (struct area_xy){bx + (span / 3u), by + span};
            } else if (poly.n == 4u) {
                poly.v[0] = (struct area_xy){bx + (span / 4u), by};
                poly.v[1] = (struct area_xy){bx + span, by + (span / 3u)};
                poly.v[2] = (struct area_xy){bx + (3u * span / 4u), by + span};
                poly.v[3] = (struct area_xy){bx, by + (2u * span / 3u)};
            } else {
                poly.v[0] = (struct area_xy){bx + span / 2u, by};
                poly.v[1] = (struct area_xy){bx + span, by + span / 3u};
                poly.v[2] = (struct area_xy){bx + 3u * span / 4u, by + span};
                poly.v[3] = (struct area_xy){bx + span / 4u, by + span};
                poly.v[4] = (struct area_xy){bx, by + span / 3u};
            }
        }

        /* Apply random reversal and cyclic rotation on every case to verify winding/start-vertex invariance! */
        if (check_rand() & 1u) {
            for (uint32_t i = 0u; i < poly.n / 2u; i++) {
                struct area_xy tmp = poly.v[i];
                poly.v[i] = poly.v[poly.n - 1u - i];
                poly.v[poly.n - 1u - i] = tmp;
            }
        }
        uint32_t rot = (uint32_t)(check_rand() % poly.n);
        if (rot > 0u) {
            struct area_xy tmp[AREA_POLY_MAX_VERTS];
            for (uint32_t i = 0u; i < poly.n; i++)
                tmp[i] = poly.v[(i + rot) % poly.n];
            memcpy(poly.v, tmp, poly.n * sizeof tmp[0]);
        }
        poly_set_bounds(&poly);

        /* Choose off-grid or on-grid time window & operations via independent RNG draws (no modulo correlation). */
        int use_time = (check_rand() % 3u) != 0u;
        int64_t qt0 = t_min + (int64_t)(check_rand() % 110000u) - 5000;
        int64_t qt1 = qt0 + (int64_t)(check_rand() % 60000u);

        uint64_t exp_unfilt = 0u, exp_timed = 0u;
        for (size_t i = 0u; i < N; i++) {
            if (!oracle_covers_wn(&poly, (struct area_xy){recs[i].x, recs[i].y}))
                continue;
            exp_unfilt++;
            int64_t q = t_min + (int64_t)recs[i].bkt * (int64_t)t_step;
            if (q >= qt0 && q <= qt1)
                exp_timed++;
        }

        /* 1. Untimed count on v2 (and independently sampled v1 across ALL shapes) */
        struct area_poly_request req = {0};
        struct area_poly_result res;
        CHECK(area_poly_query(&tf_v2, &poly, &req, &res) == AREA_OK);
        CHECK_EQ_U64(exp_unfilt, res.total);
        if ((check_rand() % 5u) == 0u) {
            CHECK(area_poly_query(&tf_v1, &poly, &req, &res) == AREA_OK);
            CHECK_EQ_U64(exp_unfilt, res.total);
        }

        /* 2. Timed count on v2 */
        if (use_time) {
            req = (struct area_poly_request){.has_time = 1, .t0 = qt0, .t1 = qt1};
            CHECK(area_poly_query(&tf_v2, &poly, &req, &res) == AREA_OK);
            CHECK_EQ_U64(exp_timed, res.total);
        }

        /* 3. Rectangle parity against bbox engine */
        if (kind == 0u) {
            uint64_t bc = 0u;
            CHECK(area_count_checked(&tf_v2, &poly.bounds, &bc, NULL) == AREA_OK);
            CHECK_EQ_U64(exp_unfilt, bc);
            if (use_time) {
                CHECK(area_count_checked_time(&tf_v2, &poly.bounds, qt0, qt1, &bc, NULL) == AREA_OK);
                CHECK_EQ_U64(exp_timed, bc);
            }
        }

        /* 4. Histogram (64/128/256 bins) independently verified bin-for-bin across ALL shape kinds */
        if ((check_rand() % 25u) == 0u) {
            static const uint32_t bchoices[3] = {64u, 128u, 256u};
            uint32_t bins = bchoices[check_rand() % 3u];
            req = (struct area_poly_request){.bins = bins};
            CHECK(area_poly_query(&tf_v2, &poly, &req, &res) == AREA_OK);
            CHECK_EQ_U64(exp_unfilt, res.total);
            CHECK_EQ_U64(exp_unfilt, res.hist.total);
            uint64_t exp_bins[AREA_HIST_MAX_BINS];
            memset(exp_bins, 0, sizeof exp_bins);
            uint64_t b_per_bin = res.hist.bin_buckets;
            for (size_t i = 0u; i < N; i++) {
                if (oracle_covers_wn(&poly, (struct area_xy){recs[i].x, recs[i].y}))
                    exp_bins[recs[i].bkt / b_per_bin]++;
            }
            for (uint32_t b = 0u; b < bins; b++)
                CHECK_EQ_U64(exp_bins[b], res.hist.counts[b]);
            for (uint32_t b = res.hist.active_bins; b < bins; b++)
                CHECK_EQ_U64(0u, res.hist.counts[b]);
            if (kind == 0u) {
                struct area_histogram bhist;
                CHECK(area_histogram_checked(&tf_v2, &poly.bounds, bins, &bhist, NULL) == AREA_OK);
                CHECK(res.hist.bins == bhist.bins && res.hist.active_bins == bhist.active_bins &&
                      res.hist.total == bhist.total && res.hist.bin_buckets == bhist.bin_buckets);
                for (uint32_t b = 0u; b < bins; b++)
                    CHECK_EQ_U64(bhist.counts[b], res.hist.counts[b]);
            }
        }

        /* 5. Staged export independently sampled across ALL shapes, v1 & v2, timed & untimed, include_time=0|1 */
        if ((check_rand() % 20u) == 0u) {
            uint32_t lim = (check_rand() & 1u) ? 50u : 5000u;
            int inc_time = (int)(check_rand() & 1u);
            int do_v1_exp = (!use_time && !inc_time && (check_rand() % 4u) == 0u);
            const struct tilefile *exp_tf = do_v1_exp ? &tf_v1 : &tf_v2;
            req = (struct area_poly_request){
                .has_time = use_time, .export_rows = 1, .include_time = inc_time,
                .t0 = qt0, .t1 = qt1, .limit = lim};
            CHECK(area_poly_query(exp_tf, &poly, &req, &res) == AREA_OK);
            uint64_t want_tot = use_time ? exp_timed : exp_unfilt;
            uint32_t want_n = want_tot < lim ? (uint32_t)want_tot : lim;
            CHECK_EQ_U64(want_tot, res.total);
            CHECK_EQ_U64(want_n, res.nrows);
            uint32_t ri = 0u;
            for (size_t i = 0u; i < N && ri < want_n; i++) {
                if (!oracle_covers_wn(&poly, (struct area_xy){recs[i].x, recs[i].y}))
                    continue;
                int64_t q = t_min + (int64_t)recs[i].bkt * (int64_t)t_step;
                if (use_time && (q < qt0 || q > qt1))
                    continue;
                CHECK(res.rows[ri].x == recs[i].x && res.rows[ri].y == recs[i].y);
                if (req.include_time)
                    CHECK(res.rows[ri].time == q);
                ri++;
            }
            CHECK_EQ_U64(want_n, ri);
            free(res.rows);
        }
    }

    tilefile_set_cache(&tf_v2, NULL);
    blkcache_free(cache);
    tilefile_close(&tf_v2);
    free(v2_buf);
    free(v1_buf);
    free(v1_codes);
    free(recs);
}

/* Finds the exact minimum passing value of a single budget counter in [0, hi] via binary search,
 * verifying exact-at-limit succeeds with `want_total` and `exact - 1` returns AREA_LIMIT. */
static void verify_exact_limit_boundary(const struct tilefile *tf, const struct area_polygon *poly,
                                        const struct area_poly_request *req, uint64_t *field_ptr,
                                        struct area_poly_limits *lim, uint64_t hi, uint64_t want_total,
                                        uint64_t *min_out)
{
    *min_out = 0u;
    uint64_t lo = 0u, r = hi;
    while (lo < r) {
        uint64_t mid = lo + (r - lo) / 2u;
        *field_ptr = mid;
        struct area_poly_result res;
        enum area_status st = area_poly_query_limits(tf, poly, req, lim, &res, NULL);
        free(res.rows);
        if (st == AREA_OK) {
            CHECK_EQ_U64(want_total, res.total);
            r = mid;
        } else {
            CHECK(st == AREA_LIMIT);
            CHECK(res.total == 0u && res.nrows == 0u && res.rows == NULL);
            lo = mid + 1u;
        }
    }
    /* Exact at limit passes; exact - 1 fails cleanly with AREA_LIMIT. */
    *field_ptr = lo;
    struct area_poly_result ok_res;
    CHECK(area_poly_query_limits(tf, poly, req, lim, &ok_res, NULL) == AREA_OK);
    CHECK_EQ_U64(want_total, ok_res.total);
    free(ok_res.rows);
    if (lo > 0u) {
        *field_ptr = lo - 1u;
        struct area_poly_result fail_res;
        CHECK(area_poly_query_limits(tf, poly, req, lim, &fail_res, NULL) == AREA_LIMIT);
        CHECK(fail_res.total == 0u && fail_res.nrows == 0u && fail_res.rows == NULL);
    }
    *min_out = lo;
}

static void polygon_every_budget_exact_at_and_one_past_limit(void)
{
    /* Build 5,000-point timed .gpt2 (2 superblocks -> non-trivial payload & WM chunks). */
    const size_t N = 5000u;
    const int64_t t_base = INT64_C(1700000000);
    const uint32_t t_step = 60u;
    struct poly_pt_rec *recs = malloc(N * sizeof *recs);
    CHECK(recs != NULL);
    if (recs == NULL)
        return;
    for (size_t i = 0u; i < N; i++) {
        uint32_t x = UINT32_C(0x40000000) + (uint32_t)((i * 2654435761u) & 0x00FFFFFFu);
        uint32_t y = UINT32_C(0x40000000) + (uint32_t)((i * 2246822519u) & 0x00FFFFFFu);
        recs[i].x = x;
        recs[i].y = y;
        recs[i].code = geo_code(x, y);
        recs[i].ts = t_base + (int64_t)((i % 500u) * 60u);
    }
    qsort(recs, N, sizeof *recs, compare_poly_rec);
    size_t v2_len = 0u;
    unsigned char *v2_buf = NULL;
    build_timed_v2_from_recs(recs, N, t_step, &v2_buf, &v2_len);
    CHECK(v2_buf != NULL);
    struct tilefile tf;
    CHECK(tilefile_check(v2_buf, v2_len, &tf) == TILEFILE_OK);

    /* Diagonal diamond cutting across many quadtree cells so every single counter is strictly > 0. */
    struct area_polygon poly;
    memset(&poly, 0, sizeof poly);
    poly.n = 4u;
    poly.v[0] = (struct area_xy){UINT32_C(0x40800000), UINT32_C(0x40100000)};
    poly.v[1] = (struct area_xy){UINT32_C(0x40F00000), UINT32_C(0x40800000)};
    poly.v[2] = (struct area_xy){UINT32_C(0x40800000), UINT32_C(0x40F00000)};
    poly.v[3] = (struct area_xy){UINT32_C(0x40100000), UINT32_C(0x40800000)};
    poly_set_bounds(&poly);

    struct area_poly_request req = {
        .has_time = 1, .export_rows = 1, .include_time = 1,
        .t0 = t_base + 3000, .t1 = t_base + 18000, .limit = 500u};
    struct area_poly_result base;
    CHECK(area_poly_query(&tf, &poly, &req, &base) == AREA_OK && base.total > 50u && base.nrows > 50u);
    uint64_t want_total = base.total;
    uint32_t want_rows = base.nrows;
    free(base.rows);

    struct area_poly_limits lim;
    uint64_t min_v = 0u;
    area_poly_default_limits(&lim);
    verify_exact_limit_boundary(&tf, &poly, &req, &lim.max_cells, &lim, 131072u, want_total, &min_v);
    CHECK(min_v > 10u);

    area_poly_default_limits(&lim);
    verify_exact_limit_boundary(&tf, &poly, &req, &lim.max_lower_bounds, &lim, 131072u, want_total, &min_v);
    CHECK(min_v > 10u);

    area_poly_default_limits(&lim);
    verify_exact_limit_boundary(&tf, &poly, &req, &lim.max_geom_ops, &lim, 1000000u, want_total, &min_v);
    CHECK(min_v > 100u);

    area_poly_default_limits(&lim);
    verify_exact_limit_boundary(&tf, &poly, &req, &lim.max_partial_pts, &lim, 100000u, want_total, &min_v);
    CHECK(min_v > 10u);

    area_poly_default_limits(&lim);
    uint64_t min_wm = 0u;
    verify_exact_limit_boundary(&tf, &poly, &req, &lim.max_wm_positions, &lim, 4194304u, want_total, &min_wm);
    CHECK(min_wm > 100u);

    /* Uncached payload bytes boundary (> 0 because buffer copies debit demand reads too!) */
    area_poly_default_limits(&lim);
    uint64_t min_pay_uncached = 0u;
    verify_exact_limit_boundary(&tf, &poly, &req, &lim.max_payload_bytes, &lim, 10000000u, want_total, &min_pay_uncached);
    CHECK(min_pay_uncached > 4096u);

    /* Export considered positions & staged rows boundaries */
    area_poly_default_limits(&lim);
    verify_exact_limit_boundary(&tf, &poly, &req, &lim.max_export_considered, &lim, 262144u, want_total, &min_v);
    CHECK(min_v >= want_rows);

    area_poly_default_limits(&lim);
    lim.max_export_rows = want_rows;
    struct area_poly_result r_ok;
    CHECK(area_poly_query_limits(&tf, &poly, &req, &lim, &r_ok, NULL) == AREA_OK && r_ok.nrows == want_rows);
    free(r_ok.rows);
    lim.max_export_rows = want_rows - 1u;
    struct area_poly_result r_fail;
    CHECK(area_poly_query_limits(&tf, &poly, &req, &lim, &r_fail, NULL) == AREA_LIMIT && r_fail.rows == NULL);

    /* Merged spatial intervals boundary (u32 counter): verify exact-at-limit and exact-1. */
    area_poly_default_limits(&lim);
    uint32_t lo_iv = 1u, hi_iv = 16384u;
    while (lo_iv < hi_iv) {
        uint32_t mid = lo_iv + (hi_iv - lo_iv) / 2u;
        lim.max_intervals = mid;
        struct area_poly_result tr;
        enum area_status st = area_poly_query_limits(&tf, &poly, &req, &lim, &tr, NULL);
        free(tr.rows);
        if (st == AREA_OK) hi_iv = mid; else lo_iv = mid + 1u;
    }
    CHECK(lo_iv > 5u);
    lim.max_intervals = lo_iv;
    CHECK(area_poly_query_limits(&tf, &poly, &req, &lim, &r_ok, NULL) == AREA_OK);
    free(r_ok.rows);
    lim.max_intervals = lo_iv - 1u;
    CHECK(area_poly_query_limits(&tf, &poly, &req, &lim, &r_fail, NULL) == AREA_LIMIT && r_fail.rows == NULL);

    /* Cache warmth check: warm cache consumes 0 payload bytes, yet wm_positions cap still triggers! */
    struct blkcache *cache = blkcache_new_bytes(8u * 1024u * 1024u);
    CHECK(cache != NULL);
    tilefile_set_cache(&tf, cache);
    CHECK(area_poly_query(&tf, &poly, &req, &r_ok) == AREA_OK); /* warm cache */
    free(r_ok.rows);
    area_poly_default_limits(&lim);
    lim.max_payload_bytes = 0u; /* 0 miss bytes allowed -> warm cache hit MUST succeed! */
    CHECK(area_poly_query_limits(&tf, &poly, &req, &lim, &r_ok, NULL) == AREA_OK && r_ok.total == want_total);
    free(r_ok.rows);
    lim.max_wm_positions = min_wm - 1u; /* WM CPU cap MUST still trigger on warm cache hits! */
    CHECK(area_poly_query_limits(&tf, &poly, &req, &lim, &r_fail, NULL) == AREA_LIMIT && r_fail.rows == NULL);

    /* Touching-interval merge before capacity check + hand-calculated analytical budget assertions:
     * full_sq = [0x3F000000..0x42000000]^2 covers all points in tf and atf ([0x40100000..0x40200000]^2). */
    {
        struct area_polygon full_sq;
        memset(&full_sq, 0, sizeof full_sq);
        full_sq.n = 4u;
        full_sq.v[0] = (struct area_xy){UINT32_C(0x3F000000), UINT32_C(0x3F000000)};
        full_sq.v[1] = (struct area_xy){UINT32_C(0x42000000), UINT32_C(0x3F000000)};
        full_sq.v[2] = (struct area_xy){UINT32_C(0x42000000), UINT32_C(0x42000000)};
        full_sq.v[3] = (struct area_xy){UINT32_C(0x3F000000), UINT32_C(0x42000000)};
        poly_set_bounds(&full_sq);
        area_poly_default_limits(&lim);
        lim.max_intervals = 1u;
        struct area_poly_request creq = {0};
        CHECK(area_poly_query_limits(&tf, &full_sq, &creq, &lim, &r_ok, NULL) == AREA_OK && r_ok.total == N);

        /* Untimed export budget exactness (want_rows = 30 -> max_export_rows=30 & max_export_considered=30 exact). */
        struct area_poly_request uexp = {.export_rows = 1, .limit = 30u};
        area_poly_default_limits(&lim);
        lim.max_export_rows = 30u;
        lim.max_export_considered = 30u;
        CHECK(area_poly_query_limits(&tf, &full_sq, &uexp, &lim, &r_ok, NULL) == AREA_OK && r_ok.nrows == 30u);
        free(r_ok.rows);
        lim.max_export_considered = 29u;
        CHECK(area_poly_query_limits(&tf, &full_sq, &uexp, &lim, &r_fail, NULL) == AREA_LIMIT && r_fail.rows == NULL);

        /* Timed export chunk-clamping check (Helium L1 Scenario B): want=10 on 5,000-pt interval with
         * max_export_considered=500 succeeds cleanly because chunk clamps to considered_left! */
        struct area_poly_request texp_small = {
            .has_time = 1, .export_rows = 1, .include_time = 1, .t0 = t_base, .t1 = t_base + 15000, .limit = 10u};
        area_poly_default_limits(&lim);
        lim.max_export_considered = 500u;
        CHECK(area_poly_query_limits(&tf, &full_sq, &texp_small, &lim, &r_ok, NULL) == AREA_OK && r_ok.nrows == 10u);
        free(r_ok.rows);

        /* Analytical val_pairs check on empty dataset: 64-gon has 64*61/2 = 1952 non-adjacent pairs. */
        struct tilefile empty_tf;
        memset(&empty_tf, 0, sizeof empty_tf);
        empty_tf.format = TILEFILE_FORMAT_V1;
        struct area_polygon g64;
        memset(&g64, 0, sizeof g64);
        g64.n = 64u;
        for (uint32_t i = 0u; i < 64u; i++) {
            double ang = (double)i * (6.2831853071795864769 / 64.0);
            g64.v[i].x = UINT32_C(0x40000000) + (uint32_t)(int64_t)(cos(ang) * 1e6);
            g64.v[i].y = UINT32_C(0x40000000) + (uint32_t)(int64_t)(sin(ang) * 1e6);
        }
        poly_set_bounds(&g64);
        area_poly_default_limits(&lim);
        lim.max_geom_ops = 1952u;
        CHECK(area_poly_query_limits(&empty_tf, &g64, &creq, &lim, &r_ok, NULL) == AREA_OK && r_ok.total == 0u);
        lim.max_geom_ops = 1951u;
        CHECK(area_poly_query_limits(&empty_tf, &g64, &creq, &lim, &r_fail, NULL) == AREA_LIMIT);

        /* Analytical WM position formula check on 100-pt 1-interval fixture (buckets 0 & 63 -> wm_bits=6):
         * [lo=0, hi=31] is a single level-0 prefix -> EXACTLY 2 WM positions!
         * Histogram depth=6 on 2 active buckets {0,63} -> level 0: {0,100} (2 pos) + levels 1..5: {0,50} U {50,100}
         * deduplicated to {0,50,100} (3 pos each) = EXACTLY 2 + 5*3 = 17 WM positions!
         * Extract 50 pts with include_time=1 -> EXACTLY 50 * 6 = 300 WM positions! */
        struct poly_pt_rec a_recs[100];
        for (size_t i = 0u; i < 100u; i++) {
            a_recs[i].x = UINT32_C(0x40100000) + (uint32_t)i * 100u;
            a_recs[i].y = UINT32_C(0x40100000) + (uint32_t)i * 100u;
            a_recs[i].code = geo_code(a_recs[i].x, a_recs[i].y);
            a_recs[i].ts = t_base + ((i & 1u) ? 63 * 60 : 0);
        }
        qsort(a_recs, 100u, sizeof *a_recs, compare_poly_rec);
        size_t av2_len = 0u;
        unsigned char *av2_buf = NULL;
        build_timed_v2_from_recs(a_recs, 100u, 60u, &av2_buf, &av2_len);
        struct tilefile atf;
        CHECK(av2_buf != NULL && tilefile_check(av2_buf, av2_len, &atf) == TILEFILE_OK);

        struct area_poly_request a_tcnt = {.has_time = 1, .t0 = t_base, .t1 = t_base + 31 * 60};
        area_poly_default_limits(&lim);
        lim.max_wm_positions = 2u;
        CHECK(area_poly_query_limits(&atf, &full_sq, &a_tcnt, &lim, &r_ok, NULL) == AREA_OK && r_ok.total == 50u);
        lim.max_wm_positions = 1u;
        CHECK(area_poly_query_limits(&atf, &full_sq, &a_tcnt, &lim, &r_fail, NULL) == AREA_LIMIT);

        struct area_poly_request a_hist = {.bins = 64u};
        area_poly_default_limits(&lim);
        lim.max_wm_positions = 17u;
        CHECK(area_poly_query_limits(&atf, &full_sq, &a_hist, &lim, &r_ok, NULL) == AREA_OK && r_ok.total == 100u);
        lim.max_wm_positions = 16u;
        CHECK(area_poly_query_limits(&atf, &full_sq, &a_hist, &lim, &r_fail, NULL) == AREA_LIMIT);

        struct area_poly_request a_iexp = {.export_rows = 1, .include_time = 1, .limit = 50u};
        area_poly_default_limits(&lim);
        lim.max_wm_positions = 300u;
        CHECK(area_poly_query_limits(&atf, &full_sq, &a_iexp, &lim, &r_ok, NULL) == AREA_OK && r_ok.nrows == 50u);
        free(r_ok.rows);
        lim.max_wm_positions = 299u;
        CHECK(area_poly_query_limits(&atf, &full_sq, &a_iexp, &lim, &r_fail, NULL) == AREA_LIMIT);

        tilefile_close(&atf);
        free(av2_buf);

        /* Hand-counted spatial budget fixture (ZERO binary search, independently derived from first principles):
         * 65 points: (10, 1..64) in level-1 k=0 plus (UINT32_MAX, UINT32_MAX) in level-1 k=3.
         * 8-vertex concave C-shape U = (5,5)-(20,5)-(20,25)-(5,25)-(5,20)-(15,20)-(15,10)-(5,10) (val_pairs=20):
         *   - covers y in [5..10] (6 pts) and y in [20..25] (6 pts) -> total=12, exact merged_intervals=2
         *   - level 0 (65 > 64) splits to child k=0 (1 lower_bound), level 1 k=0 (64 <= 64) scans leaf:
         *     exact cells=2, exact lower_bounds=1, exact partial_pts=64
         *   - exact geom_ops = 20 (val_pairs) + 1 (L0 edge 0) + 1 (L1 edge 0) +
         *     (1 [y=5] + 4*8 [y=6..9] + 7 [y=10] + 9*8 [y=11..19] + 5 [y=20] + 4*8 [y=21..24] + 3 [y=25]) = 174! */
        struct poly_pt_rec h_recs[65];
        for (size_t i = 0u; i < 64u; i++) {
            h_recs[i].x = 10u;
            h_recs[i].y = (uint32_t)(1u + i);
            h_recs[i].code = geo_code(h_recs[i].x, h_recs[i].y);
            h_recs[i].ts = t_base + (int64_t)i * 60;
        }
        h_recs[64].x = UINT32_MAX;
        h_recs[64].y = UINT32_MAX;
        h_recs[64].code = geo_code(UINT32_MAX, UINT32_MAX);
        h_recs[64].ts = t_base;
        qsort(h_recs, 65u, sizeof *h_recs, compare_poly_rec);
        size_t hv2_len = 0u;
        unsigned char *hv2_buf = NULL;
        build_timed_v2_from_recs(h_recs, 65u, 60u, &hv2_buf, &hv2_len);
        struct tilefile htf;
        CHECK(hv2_buf != NULL && tilefile_check(hv2_buf, hv2_len, &htf) == TILEFILE_OK);

        struct area_polygon cpoly = {
            .n = 8u,
            .v = {{5u, 5u}, {20u, 5u}, {20u, 25u}, {5u, 25u}, {5u, 20u}, {15u, 20u}, {15u, 10u}, {5u, 10u}},
        };
        poly_set_bounds(&cpoly);
        /* Also check invalid req->bins returns AREA_BAD_POLY (Helium R2 L2). */
        struct area_poly_request bad_bins = {.bins = 32u};
        CHECK(area_poly_query(&htf, &cpoly, &bad_bins, &r_fail) == AREA_BAD_POLY);

        /* Exact hand-counted PASS with ALL 5 spatial budgets set simultaneously to their exact values! */
        area_poly_default_limits(&lim);
        lim.max_cells = 2u;
        lim.max_lower_bounds = 1u;
        lim.max_partial_pts = 64u;
        lim.max_intervals = 2u;
        lim.max_geom_ops = 174u;
        CHECK(area_poly_query_limits(&htf, &cpoly, &creq, &lim, &r_ok, NULL) == AREA_OK && r_ok.total == 12u);

        /* Tightening ANY ONE of those 5 exact hand-counted budgets by 1 MUST return AREA_LIMIT! */
        lim.max_cells = 1u;
        CHECK(area_poly_query_limits(&htf, &cpoly, &creq, &lim, &r_fail, NULL) == AREA_LIMIT);
        lim.max_cells = 2u;
        lim.max_lower_bounds = 0u;
        CHECK(area_poly_query_limits(&htf, &cpoly, &creq, &lim, &r_fail, NULL) == AREA_LIMIT);
        lim.max_lower_bounds = 1u;
        lim.max_partial_pts = 63u;
        CHECK(area_poly_query_limits(&htf, &cpoly, &creq, &lim, &r_fail, NULL) == AREA_LIMIT);
        lim.max_partial_pts = 64u;
        lim.max_intervals = 1u;
        CHECK(area_poly_query_limits(&htf, &cpoly, &creq, &lim, &r_fail, NULL) == AREA_LIMIT);
        lim.max_intervals = 2u;
        lim.max_geom_ops = 173u;
        CHECK(area_poly_query_limits(&htf, &cpoly, &creq, &lim, &r_fail, NULL) == AREA_LIMIT);

        tilefile_close(&htf);
        free(hv2_buf);
    }

    /* Multi-chunk (>= 4 WM chunks of 28,672 pos) fd-backed cold-cache multi-span ReadBatch payload budget test:
     * 100,000 points split evenly across 4 corners of [0x40000000..0x40FFFFFF]^2 (NW=chunk 0, NE=chunks 0-1,
     * SW=chunks 1-2, SE=chunks 2-3). A diagonal corridor NW->SE hits chunk 0 and chunk 3 while skipping
     * chunks 1-2, guaranteeing a genuine multi-span ReadBatch (wm_cursor_multi_span_batches >= 1)! */
    {
        const size_t MN = 100000u;
        struct poly_pt_rec *mrecs = malloc(MN * sizeof *mrecs);
        CHECK(mrecs != NULL);
        for (size_t i = 0u; i < MN; i++) {
            uint32_t q = (uint32_t)(i / 25000u);
            uint32_t j = (uint32_t)(i % 25000u);
            uint32_t bx = (q & 1u) ? UINT32_C(0x40C00000) : UINT32_C(0x40000000);
            uint32_t by = (q & 2u) ? UINT32_C(0x40C00000) : UINT32_C(0x40000000);
            uint32_t x = bx + ((j * 2654435761u) & 0x001FFFFFu);
            uint32_t y = by + ((j * 2246822519u) & 0x001FFFFFu);
            mrecs[i].x = x;
            mrecs[i].y = y;
            mrecs[i].code = geo_code(x, y);
            mrecs[i].ts = t_base + (int64_t)((j % 500u) * 60u);
        }
        qsort(mrecs, MN, sizeof *mrecs, compare_poly_rec);
        size_t mv2_len = 0u;
        unsigned char *mv2_buf = NULL;
        build_timed_v2_from_recs(mrecs, MN, t_step, &mv2_buf, &mv2_len);
        CHECK(mv2_buf != NULL);
        FILE *mf = tmpfile();
        CHECK(mf != NULL && fwrite(mv2_buf, 1, mv2_len, mf) == mv2_len && fflush(mf) == 0);
        int mfd = dup(fileno(mf));
        CHECK(mfd >= 0);
        struct tilefile mtf;
        memset(&mtf, 0, sizeof mtf);
        CHECK(gpt2_open_fd(mfd, (uint64_t)mv2_len, &mtf.v2, &mtf.header) == TILEFILE_OK);
        mtf.format = TILEFILE_FORMAT_V2;
        mtf.size = (uint64_t)mv2_len;
        tilefile_set_cache(&mtf, cache);

        /* Narrow diagonal corridor NW corner (chunk 0) -> SE corner (chunk 3), skipping NE & SW (chunks 1 & 2). */
        struct area_polygon diag = {
            .n = 4u,
            .v = {
                {UINT32_C(0x40000000), UINT32_C(0x40000000)},
                {UINT32_C(0x40100000), UINT32_C(0x40000000)},
                {UINT32_C(0x40E00000), UINT32_C(0x40D00000)},
                {UINT32_C(0x40D00000), UINT32_C(0x40E00000)},
            },
        };
        poly_set_bounds(&diag);

        /* Verify directly on mtf's WM that disjoint intervals across chunks 0 and 3 fire multi-span ReadBatch
         * AND charge the exact independent byte count (m_io * WM_CHUNK_BYTES? Note tail chunk may be <= 4096 B). */
        struct wm_interval d_ivs[2] = {{0u, 20000u}, {80000u, 99999u}};
        struct wm_cursor *dc = wm_cursor_new(tilefile_wm(&mtf));
        CHECK(dc != NULL);
        blkcache_purge(cache, tilefile_dataset_id(&mtf));
        wm_cursor_reset_stats(dc);
        uint64_t dtot = 0u;
        CHECK(wm_range_count_total(dc, d_ivs, 2u, 50u, 300u, &dtot) == 0 && dtot > 0u);
        uint64_t m_io = wm_cursor_io_reads(dc);
        uint64_t m_msb = wm_cursor_multi_span_batches(dc);
        CHECK(m_msb >= 1u && m_io >= 4u);
        /* Independent exact WM demand bytes: every non-tail chunk is 4096 B; tail chunk is <= 4096 B,
         * so full multi-span query MUST debit > (m_io - wm_bits) * 4096 bytes and fail at 1 byte less! */
        uint64_t wm_min_bytes = (m_io > 9u ? (m_io - 9u) : 1u) * 4096u;
        blkcache_purge(cache, tilefile_dataset_id(&mtf));
        struct wm_work_budget wb_fail = {.wm_positions_left = 1000000u, .payload_bytes_left = wm_min_bytes - 1u};
        wm_cursor_set_budget(dc, &wb_fail);
        uint64_t dtot_fail = 0u;
        CHECK(wm_range_count_total(dc, d_ivs, 2u, 50u, 300u, &dtot_fail) != 0 && wm_cursor_error(dc) == WM_E_LIMIT);
        wm_cursor_set_budget(dc, NULL);
        wm_cursor_free(dc);

        /* Now verify end-to-end cold-cache polygon query on the same fd-backed 4-chunk fixture! */
        struct area_poly_request mreq = {.has_time = 1, .t0 = t_base + 3000, .t1 = t_base + 18000};
        blkcache_purge(cache, tilefile_dataset_id(&mtf));
        tilefile_explain_reset();
        struct area_poly_result mbase;
        CHECK(area_poly_query(&mtf, &diag, &mreq, &mbase) == AREA_OK && mbase.total > 5000u);
        struct tilefile_explain mex;
        tilefile_explain_get(&mex);
        CHECK(mex.chunk_reads >= 4u);

        uint64_t lo_p = 0u, hi_p = 20000000u;
        while (lo_p < hi_p) {
            uint64_t mid = lo_p + (hi_p - lo_p) / 2u;
            blkcache_purge(cache, tilefile_dataset_id(&mtf));
            area_poly_default_limits(&lim);
            lim.max_payload_bytes = mid;
            struct area_poly_result mr;
            enum area_status st = area_poly_query_limits(&mtf, &diag, &mreq, &lim, &mr, NULL);
            if (st == AREA_OK) {
                CHECK_EQ_U64(mbase.total, mr.total);
                hi_p = mid;
            } else {
                CHECK(st == AREA_LIMIT);
                lo_p = mid + 1u;
            }
        }
        /* Cold payload budget MUST cover at least every full WM chunk read plus superblock misses. */
        CHECK(lo_p >= wm_min_bytes);
        blkcache_purge(cache, tilefile_dataset_id(&mtf));
        area_poly_default_limits(&lim);
        lim.max_payload_bytes = lo_p;
        CHECK(area_poly_query_limits(&mtf, &diag, &mreq, &lim, &r_ok, NULL) == AREA_OK && r_ok.total == mbase.total);
        blkcache_purge(cache, tilefile_dataset_id(&mtf));
        lim.max_payload_bytes = lo_p - 1u;
        CHECK(area_poly_query_limits(&mtf, &diag, &mreq, &lim, &r_fail, NULL) == AREA_LIMIT);

        /* Immediately run an unrelated bbox query on the SAME thread after AREA_LIMIT -> cursor budget MUST be NULL! */
        uint64_t bbox_c = 0u;
        struct area_histogram bbox_h;
        CHECK(area_count_checked_time(&mtf, &diag.bounds, t_base + 3000, t_base + 18000, &bbox_c, NULL) == AREA_OK &&
              bbox_c >= mbase.total);
        CHECK(area_histogram_checked(&mtf, &diag.bounds, 64u, &bbox_h, NULL) == AREA_OK && bbox_h.total > 0u);

        tilefile_set_cache(&mtf, NULL);
        tilefile_close(&mtf);
        fclose(mf);
        free(mv2_buf);
        free(mrecs);
    }

    tilefile_set_cache(&tf, NULL);
    blkcache_free(cache);
    tilefile_close(&tf);
    free(v2_buf);
    free(recs);
}

const struct check_case area_cases[] = {
    {"box_count_and_points_equal_a_slow_check_of_every_point",
     "a point on a box edge or a square edge lost or counted twice, an edge square counted whole, or export rows out of order or past the limit",
     box_count_and_points_equal_a_slow_check_of_every_point},
    {"bbox_text_is_checked_and_turned_into_world_units",
     "west > east, NaN, infinity or an out-of-range bbox accepted; north/south swapped; lon 180 as an east edge wrapping to x = 0",
     bbox_text_is_checked_and_turned_into_world_units},
    {"parent_narrowing_edge_cases_and_unsorted_safety",
     "west-half skip reusing child 0's end for child 2 (including child 1), level-32 shift/overflow on UINT64_MAX duplicates, limit=0 emitting a point, or an unsorted file causing OOB reads or counts > header.count",
     parent_narrowing_edge_cases_and_unsorted_safety},
    {"parent_narrowing_reduces_binary_search_comparisons",
     "area walk searching the whole file instead of narrowing within the parent slice, or bypassing search_bound",
     parent_narrowing_reduces_binary_search_comparisons},
    {"polygon_parsing_grammar_domain_and_topology",
     "invalid decimal syntax, >24B tokens, >64 vertices not returning AREA_LIMIT, >3199B not returning AREA_LIMIT, span >2^31, collapsed/repeated vertices, collinear wraparound, or self-crossing polygons slipping past area_parse_poly (step 37)",
     polygon_parsing_grammar_domain_and_topology},
    {"polygon_10000_seeded_differential_v1_and_v2",
     "polygon count/histogram/export diverging from independent winding-number oracle on boundary points, tiny rings inside cells, concave notches, extreme 32-bit products, reversals/rotations, duplicates, or rectangle-vs-bbox parity (step 37)",
     polygon_10000_seeded_differential_v1_and_v2},
    {"polygon_every_budget_exact_at_and_one_past_limit",
     "any of the 9 polygon work limits failing off-by-one, leaking staged rows, failing to merge touching intervals before capacity check, or bypassing WM position limits on warm cache hits (step 37)",
     polygon_every_budget_exact_at_and_one_past_limit},
};
const size_t area_cases_count = sizeof area_cases / sizeof area_cases[0];
