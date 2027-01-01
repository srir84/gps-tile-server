/* Unit tests for src/lib.c and src/rows.c through include/gpstiles.h (step 43): random questions against a count of the
 * points one by one, wrong calls, broken files, scans with several handles, threads, and what stays behind. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include "suites.h"

#include <errno.h>
#include <fcntl.h>
#ifdef __APPLE__
#include <malloc/malloc.h>
#else
#include <malloc.h>
#endif
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include "../../include/gpstiles.h"
#include "arrow_abi.h"
#include "geo.h"
#include "manifest.h"
#include "rows.h"
#include "threadctx.h"
#include "unit_files.h"

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define SANITIZED 1
#endif
#endif
#ifndef SANITIZED
#define SANITIZED 0
#endif

__extension__ typedef __int128 wide;

#define N 30000u
#define ANCHOR INT64_C(1700000000)
#define STEP 60
#define SLOT ((int64_t)65536 * STEP)
/* Three parts of 20,000 steps, a segment each: the end of the first slot, and two in the second. One file has room for all. */
#define PART ((int64_t)20000 * STEP)
#define BEGIN (ANCHOR + SLOT - PART)

/* One world, five files: the points as one .gpt2, as a .gpsm of three segments, as one with a rollup too, without times, and
 * as a .gpt of version 1. `row` has them in the order of the files, by place and time, and for the .gpsm segment by segment: so
 * row[i] is the point with the number i. There is a second such world, whose files know the points' seconds, and a third one, in which all segments
 * but the first know them: its .gpsm answers by steps, like the first world's. */
enum { STEPS, SECONDS, MIXED };
struct row {
    uint32_t x, y;
    int64_t t;
    uint64_t code;
    uint32_t segment;
};
struct world {
    char dir[64], one[96], many[96], rolled[96], plain[96], old[96];
    struct row *row;
};

static int by_place(const void *a, const void *b)
{
    const struct row *p = a, *q = b;
    return p->segment != q->segment ? (p->segment > q->segment) - (p->segment < q->segment)
           : p->code != q->code     ? (p->code > q->code) - (p->code < q->code)
                                    : (p->t > q->t) - (p->t < q->t);
}

static void sort_rows(struct world *w, int segments)
{
    for (uint32_t i = 0u; i < N; i++)
        w->row[i].segment = segments ? (uint32_t)((w->row[i].t - BEGIN) / PART) : 0u;
    qsort(w->row, N, sizeof *w->row, by_place);
}

/* Nobody calls this: a function pointer that the library must overwrite. */
static void abort_stream(void)
{
    abort();
}

static uint64_t below(uint64_t n)
{
    return check_rand() % n;
}

/* Points around a few places, some at the same place, their times in three parts with a gap in each. A row's time is the one that
 * the files know: the beginning of its step, or its second. */
static int make_world_of(struct world *w, int kind)
{
    const int seconds = kind == SECONDS;
    memset(w, 0, sizeof *w);
    snprintf(w->dir, sizeof w->dir, "/tmp/gpstiles_lib_XXXXXX");
    w->row = malloc(N * sizeof *w->row);
    struct pt_rec *pts = malloc(N * sizeof *pts);
    if (w->row == NULL || pts == NULL || mkdtemp(w->dir) == NULL) {
        free(pts);
        return -1;
    }
    for (uint32_t i = 0u; i < N; i++) {
        struct row *r = &w->row[i];
        const uint32_t place = (uint32_t)below(5u), spread = UINT32_C(1) << (12u + 4u * place);
        r->x = 0x88000000u + place * 0x01000000u + (uint32_t)(below(spread) + below(spread)) / 2u;
        r->y = 0x55000000u + place * 0x00700000u + (uint32_t)below(spread);
        if (i > 0u && below(8u) == 0u) {
            r->x = r[-1].x;
            r->y = r[-1].y;
        }
        /* the second day gets more points than its neighbors: two files with the same number of points couldn't be told apart by it */
        r->t = BEGIN + (int64_t)((below(7u) + 1u) / 3u) * PART + STEP * (int64_t)(100u + below(140u) * below(140u)) + (seconds ? (int64_t)below(STEP) : 0);
        r->code = geo_code(r->x, r->y);
    }
    int ok = 1;
    const char *seg[3];
    char name[3][96];
    sort_rows(w, 1);
    for (uint32_t s = 0u, at = 0u; ok && s < 3u; s++) {
        uint32_t n = 0u;
        for (; at < N && w->row[at].segment == s; at++, n++)
            pts[n] = (struct pt_rec){w->row[at].code, w->row[at].t + (seconds ? 0 : (int64_t)below(STEP))}; /* the file rounds it down */
        snprintf(name[s], sizeof name[s], "%s/day%u.gpt2", w->dir, s);
        seg[s] = name[s];
        ok = (seconds || (kind == MIXED && s > 0u) ? build_seconds_file(name[s], pts, n, 1, ANCHOR, STEP)
                                                   : build_epoch_gpt2_file(name[s], pts, n, 1, ANCHOR, STEP, 0, 0, 4096u)) == 0;
    }
    for (uint32_t i = 0u; i < N; i++)
        pts[i] = (struct pt_rec){w->row[i].code, w->row[i].t};
    snprintf(w->one, sizeof w->one, "%s/one.gpt2", w->dir);
    snprintf(w->plain, sizeof w->plain, "%s/plain.gpt2", w->dir);
    snprintf(w->old, sizeof w->old, "%s/old.gpt", w->dir);
    snprintf(w->many, sizeof w->many, "%s/many.gpsm", w->dir);
    snprintf(w->rolled, sizeof w->rolled, "%s/rolled.gpsm", w->dir);
    struct manifest_commit_info ci;
    const struct manifest_merge_opts opts = {.mem_bytes = 8u * 1024u * 1024u};
    char err[256];
    ok = ok && (seconds ? build_seconds_file(w->one, pts, N, 0, 0, STEP) : build_epoch_gpt2_file(w->one, pts, N, 0, 0, STEP, 0, 0, 4096u)) == 0 &&
         build_plain_file(w->plain, pts, N, 2) == 0 && build_plain_file(w->old, pts, N, 1) == 0 &&
         manifest_cmd_add(w->many, seg, 3u, &ci, err, sizeof err) == 0 &&
         manifest_cmd_add(w->rolled, seg, 3u, &ci, err, sizeof err) == 0 &&
         manifest_cmd_rollup(w->rolled, &opts, &ci, err, sizeof err) == 0;
    free(pts);
    return ok ? 0 : -1;
}

static int make_world(struct world *w)
{
    return make_world_of(w, STEPS);
}

static void end_world(struct world *w)
{
    free(w->row);
    if (w->dir[0] != '\0')
        rm_tree_shallow(w->dir);
}

/* ---- Questions, and their answers from the rows ---- */

struct question {
    gpstiles_where where;
    double corner[14];
    uint32_t x0, x1, y0, y1; /* the box */
    uint32_t px[7], py[7], pn;
};

static double middle_lon(uint32_t x)
{
    return geo_lon(x + 0.5);
}

static double middle_lat(uint32_t y)
{
    return geo_lat(y + 0.5);
}

static wide side(const struct question *q, uint32_t a, uint32_t b, uint32_t x, uint32_t y)
{
    return (wide)((int64_t)q->px[b] - q->px[a]) * ((int64_t)y - q->py[a]) -
           (wide)((int64_t)q->py[b] - q->py[a]) * ((int64_t)x - q->px[a]);
}

/* A star around its middle: its corners go round once, so its sides don't cross. */
static int in_star(const struct question *q, uint32_t x, uint32_t y)
{
    int inside = 0;
    for (uint32_t i = 0u, j = q->pn - 1u; i < q->pn; j = i++) {
        const uint32_t lo_x = q->px[i] < q->px[j] ? q->px[i] : q->px[j], hi_x = q->px[i] ^ q->px[j] ^ lo_x;
        const uint32_t lo_y = q->py[i] < q->py[j] ? q->py[i] : q->py[j], hi_y = q->py[i] ^ q->py[j] ^ lo_y;
        const wide s = side(q, j, i, x, y);
        if (s == 0 && x >= lo_x && x <= hi_x && y >= lo_y && y <= hi_y)
            return 1;
        if ((q->py[i] > y) != (q->py[j] > y) && (s > 0) == (q->py[i] > q->py[j]))
            inside = !inside;
    }
    return inside;
}

static int wanted(const struct question *q, const struct row *r)
{
    if ((q->where.use & GPSTILES_WHERE_BBOX) != 0u && (r->x < q->x0 || r->x > q->x1 || r->y < q->y0 || r->y > q->y1))
        return 0;
    if ((q->where.use & GPSTILES_WHERE_POLYGON) != 0u && !in_star(q, r->x, r->y))
        return 0;
    return (q->where.use & GPSTILES_WHERE_TIME) == 0u || (r->t >= q->where.t0 && r->t <= q->where.t1);
}

static void ask(struct question *q, const struct world *w, uint32_t use)
{
    memset(q, 0, sizeof *q);
    q->where.struct_size = sizeof q->where;
    q->where.use = use;
    const struct row *a = &w->row[below(N)], *b = &w->row[below(N)];
    if ((use & GPSTILES_WHERE_BBOX) != 0u) {
        q->x0 = a->x < b->x ? a->x : b->x;
        q->x1 = a->x ^ b->x ^ q->x0;
        q->y0 = a->y < b->y ? a->y : b->y;
        q->y1 = a->y ^ b->y ^ q->y0;
        q->where.west = middle_lon(q->x0);
        q->where.east = middle_lon(q->x1);
        q->where.north = middle_lat(q->y0);
        q->where.south = middle_lat(q->y1);
    }
    if ((use & GPSTILES_WHERE_POLYGON) != 0u) {
        const double size = ldexp(1.0, 10 + (int)below(18u));
        q->pn = 3u + (uint32_t)below(4u);
        for (uint32_t i = 0u; i < q->pn; i++) {
            const double angle = 6.283185307179586 * (i + 0.8 * (double)below(1000u) / 1000.0) / q->pn;
            q->px[i] = a->x + (uint32_t)(int64_t)(size * cos(angle));
            q->py[i] = a->y + (uint32_t)(int64_t)(size * sin(angle));
            q->corner[2u * i] = middle_lon(q->px[i]);
            q->corner[2u * i + 1u] = middle_lat(q->py[i]);
        }
        q->where.corner_count = q->pn;
        if (below(2u) == 0u) {
            q->corner[2u * q->pn] = q->corner[0];
            q->corner[2u * q->pn + 1u] = q->corner[1];
            q->where.corner_count++;
        }
        q->where.corners = q->corner;
    }
    if ((use & GPSTILES_WHERE_TIME) != 0u) {
        const int64_t s = a->t + (int64_t)below(3u) - 1, e = b->t + (int64_t)below(3u) - 1;
        q->where.t0 = s < e || below(40u) == 0u ? s : e;
        q->where.t1 = q->where.t0 == s ? e : s;
    }
}

static int by_value(const void *a, const void *b)
{
    const int64_t p = *(const int64_t *)a, q = *(const int64_t *)b;
    return (p > q) - (p < q);
}

struct piece {
    uint64_t first;
    uint32_t at, n;
};

static int by_first(const void *a, const void *b)
{
    const struct piece *p = a, *q = b;
    return (p->first > q->first) - (p->first < q->first);
}

/* What a scan has said about a row: nothing in the columns that weren't asked. */
struct seen {
    uint32_t columns, x, y;
    double lon, lat;
    int64_t t;
    uint64_t number;
};

static int is_row(const struct seen *g, const struct row *r, uint32_t number)
{
    return ((g->columns & 1u) == 0u || g->lon == middle_lon(r->x)) && ((g->columns & 2u) == 0u || g->lat == middle_lat(r->y)) &&
           ((g->columns & 4u) == 0u || g->t == r->t) && ((g->columns & 8u) == 0u || g->number == number) &&
           ((g->columns & 16u) == 0u || g->x == r->x) && ((g->columns & 32u) == 0u || g->y == r->y);
}

/* Reads a scan with 1 to 4 handles in turn, batches of random length and random columns, and puts the batches in order. 0 if
 * they are exactly the wanted rows, as many as it said, with the numbers that they have in w->row. */
static int compare_scan(gpstiles_dataset *ds, const struct world *w, const struct question *q, int timed)
{
    enum { MOST = 5000 };
    static double lon[MOST], lat[MOST];
    static uint32_t x[MOST], y[MOST];
    static int64_t t[MOST];
    static uint64_t row[MOST];
    struct seen *got = malloc((N + 1u) * sizeof *got);
    struct piece *piece = malloc((N + 1u) * sizeof *piece);
    gpstiles_scan *h[4] = {NULL};
    const uint32_t handles = 1u + (uint32_t)below(4u);
    uint64_t most = 0u;
    uint32_t n = 0u, pieces = 0u, live = handles;
    int ok = got != NULL && piece != NULL && gpstiles_scan_open(ds, &q->where, &h[0], &most, NULL) == GPSTILES_OK;
    for (uint32_t i = 1u; ok && i < handles; i++)
        ok = gpstiles_scan_fork(h[0], &h[i], NULL) == GPSTILES_OK;
    int done[4] = {0};
    while (ok && live > 0u) {
        /* Often none that says where the points are, and other ones than before in the middle of a block. */
        const uint32_t i = (uint32_t)below(handles), columns = (uint32_t)below(64u) & (below(3u) == 0u ? 12u : 63u) & (timed ? 63u : 59u);
        gpstiles_batch b = {
            .struct_size = sizeof b, .capacity = 1u + (uint32_t)below(below(4u) == 0u ? 9u : MOST), .rows = 77u, .first_row = N};
        b.lon = (columns & 1u) != 0u ? lon : NULL;
        b.lat = (columns & 2u) != 0u ? lat : NULL;
        b.time = (columns & 4u) != 0u ? t : NULL;
        b.row = (columns & 8u) != 0u ? row : NULL;
        b.x = (columns & 16u) != 0u ? x : NULL;
        b.y = (columns & 32u) != 0u ? y : NULL;
        const int rc = gpstiles_scan_next(h[i], &b, NULL);
        ok = rc == GPSTILES_DONE ? b.rows == 0u && b.first_row == N
                                 : rc == GPSTILES_OK && !done[i] && b.rows > 0u && b.rows <= b.capacity && b.rows <= N - n;
        if (!ok)
            break;
        if (rc == GPSTILES_DONE) {
            live -= !done[i];
            done[i] = 1;
            continue;
        }
        piece[pieces++] = (struct piece){b.first_row, n, b.rows};
        for (uint32_t k = 0u; k < b.rows; k++)
            got[n++] = (struct seen){columns, x[k], y[k], lon[k], lat[k], t[k], row[k]};
    }
    for (uint32_t i = 0u; i < handles; i++)
        gpstiles_scan_close(h[i]);
    if (ok)
        qsort(piece, pieces, sizeof *piece, by_first);
    uint32_t next = 0u;
    for (uint32_t i = 0u; ok && i < pieces; i++) {
        for (uint32_t k = 0u; ok && k < piece[i].n; k++, next++) {
            while (next < N && !wanted(q, &w->row[next]))
                next++;
            ok = next < N && is_row(&got[piece[i].at + k], &w->row[next], next) && (k > 0u || piece[i].first == next);
        }
    }
    while (next < N && !wanted(q, &w->row[next]))
        next++;
    ok = ok && next == N && n == most; /* the header promises only that it isn't more */
    free(piece);
    free(got);
    return ok ? 0 : -1;
}

/* All four kinds of question about the same points. Returns 0, or the line that found a difference. */
static int compare_all(gpstiles_dataset *ds, const struct world *w, const struct question *q, int timed)
{
    static int64_t times[N], edges[4097];
    static uint64_t counts[4096], expected[4096], tile[65536];
    uint64_t n = 0u, got = 77u;
    for (uint32_t i = 0u; i < N; i++) {
        if (wanted(q, &w->row[i]))
            times[n++] = w->row[i].t;
    }
    if (gpstiles_count(ds, &q->where, &got, NULL) != GPSTILES_OK || got != n)
        return __LINE__;
    if (compare_scan(ds, w, q, timed) != 0 || compare_scan(ds, w, q, timed) != 0)
        return __LINE__;
    if ((q->where.use & (GPSTILES_WHERE_BBOX | GPSTILES_WHERE_POLYGON)) == 0u) {
        const struct row *r = &w->row[below(N)];
        const uint32_t zoom = (uint32_t)below(25u), tx = zoom == 0u ? 0u : r->x >> (32u - zoom),
                       ty = zoom == 0u ? 0u : r->y >> (32u - zoom);
        if (gpstiles_tile_counts(ds, zoom, tx, ty, &q->where, tile, &got, NULL) != GPSTILES_OK)
            return __LINE__;
        for (uint32_t i = 0u; i < N; i++) {
            const struct row *p = &w->row[i];
            if (!wanted(q, p) || (zoom > 0u && (p->x >> (32u - zoom) != tx || p->y >> (32u - zoom) != ty)))
                continue;
            const uint32_t cx = (p->x >> (24u - zoom)) & 255u, cy = (p->y >> (24u - zoom)) & 255u;
            if (tile[cy * 256u + cx]-- == 0u)
                return __LINE__;
            got--;
        }
        for (uint32_t i = 0u; i < 65536u; i++) {
            if (tile[i] != 0u || got != 0u)
                return __LINE__;
        }
    }
    if (!timed)
        return 0;

    qsort(times, n, sizeof *times, by_value);
    uint32_t m = 2u + (uint32_t)below(below(8u) == 0u ? 4096u : 40u), kept = 1u;
    for (uint32_t i = 0u; i < m; i++)
        edges[i] = BEGIN - 5000 + (int64_t)below((uint64_t)(3 * PART + 10000));
    if (below(4u) == 0u) {
        edges[0] = INT64_MIN;
        edges[1] = INT64_MAX;
    }
    qsort(edges, m, sizeof *edges, by_value);
    for (uint32_t i = 1u; i < m; i++) {
        if (edges[i] != edges[kept - 1u])
            edges[kept++] = edges[i];
    }
    if (kept >= 2u) {
        memset(expected, 0, sizeof expected);
        for (uint64_t i = 0u, e = 0u; i < n; i++) {
            while (e < kept && edges[e] <= times[i])
                e++;
            if (e > 0u && e < kept)
                expected[e - 1u]++;
        }
        if (gpstiles_time_histogram(ds, &q->where, edges, kept, counts, NULL) != GPSTILES_OK ||
            memcmp(counts, expected, (kept - 1u) * sizeof *counts) != 0)
            return __LINE__;
    }
    double share[256];
    uint64_t millionths[256];
    int64_t t[256];
    const uint32_t shares = 1u + (uint32_t)below(256u);
    for (uint32_t i = 0u; i < shares; i++) {
        millionths[i] = i < 3u ? i * 500000u : i % 2u == 0u ? below(1000001u) : below(101u) * 10000u;
        share[i] = (double)millionths[i] / 1000000.0;
        t[i] = 5;
    }
    if (gpstiles_time_quantiles(ds, &q->where, share, shares, t, &got, NULL) != GPSTILES_OK || got != n)
        return __LINE__;
    for (uint32_t i = 0u; i < shares; i++) {
        const uint64_t k = (n * millionths[i] + 999999u) / 1000000u; /* the share as it is written, without rounding */
        if (t[i] != (n > 0u ? times[k > 1u ? k - 1u : 0u] : 5))
            return __LINE__;
    }
    return 0;
}

static void answers_like_a_count(int kind)
{
    const int seconds = kind == SECONDS;
    struct world w;
    CHECK(make_world_of(&w, kind) == 0);
    const struct {
        const char *path;
        int segments, timed;
    } file[] = {{w.one, 0, 1}, {w.many, 1, 1}, {w.rolled, 1, 1}, {w.plain, 0, 0}};
    for (size_t f = kind == MIXED; f < (kind == STEPS ? 4u : 3u); f++) { /* without what is the same in the first world */
        gpstiles_dataset *ds;
        CHECK(gpstiles_open(file[f].path, NULL, &ds, NULL) == GPSTILES_OK);
        sort_rows(&w, file[f].segments);
        struct question q;
        for (uint32_t i = 0u; i < 60u; i++) {
            const uint32_t place = i % 3u; /* everywhere, a box, a polygon */
            ask(&q, &w, place | (file[f].timed && below(2u) == 0u ? (uint32_t)GPSTILES_WHERE_TIME : 0u));
            CHECK_EQ_U64(0u, (uint64_t)compare_all(ds, &w, &q, file[f].timed));
        }
        gpstiles_info info = {.struct_size = sizeof info};
        CHECK(gpstiles_get_info(ds, &info, NULL) == GPSTILES_OK && info.points == N &&
              info.has_time == (uint32_t)file[f].timed);
        uint32_t x0 = UINT32_MAX, x1 = 0u, y0 = UINT32_MAX, y1 = 0u;
        int64_t t0 = INT64_MAX, t1 = INT64_MIN;
        for (uint32_t i = 0u; i < N; i++) {
            const struct row *r = &w.row[i];
            x0 = r->x < x0 ? r->x : x0;
            x1 = r->x > x1 ? r->x : x1;
            y0 = r->y < y0 ? r->y : y0;
            y1 = r->y > y1 ? r->y : y1;
            t0 = r->t < t0 ? r->t : t0;
            t1 = r->t > t1 ? r->t : t1;
        }
        CHECK(info.west == middle_lon(x0) && info.east == middle_lon(x1) && info.north == middle_lat(y0) &&
              info.south == middle_lat(y1));
        CHECK(!file[f].timed ? info.time_step == 0u && info.time_min == 0 && info.time_max == 0
                             : info.time_step == (seconds ? 1u : STEP) && info.time_min == t0 && info.time_max == t1);
        CHECK(info.segments == (file[f].segments ? 3u : 1u) && (info.generation > 0u) == file[f].segments &&
              strlen(info.fingerprint) == 32u);
        /* The box that the info gives holds all points. */
        gpstiles_where all = {.struct_size = sizeof all,
                              .use = GPSTILES_WHERE_BBOX,
                              .west = info.west,
                              .south = info.south,
                              .east = info.east,
                              .north = info.north};
        uint64_t n = 0u;
        CHECK(gpstiles_count(ds, &all, &n, NULL) == GPSTILES_OK && n == N &&
              gpstiles_count(ds, NULL, &n, NULL) == GPSTILES_OK && n == N);
        CHECK(gpstiles_verify(ds, NULL) == GPSTILES_OK);
        gpstiles_close(ds);
    }
    end_world(&w);
}

static void lib_answers_like_a_count_of_the_points(void)
{
    answers_like_a_count(STEPS);
    answers_like_a_count(SECONDS);
    answers_like_a_count(MIXED);
}

/* A segment of a .gpsm opened on its own: its time index begins where its slot does, but its first time is that of a point. */
static void opens_a_segment_alone(int seconds)
{
    struct world w;
    CHECK(make_world_of(&w, seconds) == 0);
    for (int64_t s = 0; s < 3; s++) {
        char path[96];
        snprintf(path, sizeof path, "%s/day%d.gpt2", w.dir, (int)s);
        gpstiles_dataset *ds = NULL;
        gpstiles_info info = {.struct_size = sizeof info};
        CHECK(gpstiles_open(path, NULL, &ds, NULL) == GPSTILES_OK && gpstiles_get_info(ds, &info, NULL) == GPSTILES_OK);
        uint64_t n = 0u, got = 0u;
        int64_t first = INT64_MAX, last = INT64_MIN, t[2] = {0, 0};
        for (uint32_t i = 0u; i < N; i++) {
            if ((w.row[i].t - BEGIN) / PART != s)
                continue;
            n++;
            first = w.row[i].t < first ? w.row[i].t : first;
            last = w.row[i].t > last ? w.row[i].t : last;
        }
        CHECK(info.points == n && info.time_min == first && info.time_max == last && first > ANCHOR);
        CHECK(gpstiles_time_quantiles(ds, NULL, (const double[]){0.0, 1.0}, 2u, t, &got, NULL) == GPSTILES_OK);
        CHECK(got == n && t[0] == first && t[1] == last);
        gpstiles_close(ds);
    }
    end_world(&w);
}

static void lib_opens_a_segment_alone(void)
{
    opens_a_segment_alone(STEPS);
    opens_a_segment_alone(SECONDS);
}

static uint64_t points_of(gpstiles_dataset *ds)
{
    uint64_t n = 0u;
    return gpstiles_count(ds, NULL, &n, NULL) == GPSTILES_OK ? n : UINT64_MAX;
}

/* gpstiles_options.known, for programs that keep files open: the same dataset again if the path leads to the same file, and another
 * one if not, whatever has become of the file. */
static void lib_opens_only_what_is_new(void)
{
    struct world w;
    CHECK(make_world(&w) == 0);
    char other[96], day[3][96];
    snprintf(other, sizeof other, "%s/other", w.dir);
    for (int i = 0; i < 3; i++)
        snprintf(day[i], sizeof day[i], "%s/day%d.gpt2", w.dir, i);
    struct manifest_commit_info ci;
    char err[256];
    CHECK(unlink(w.many) == 0 && manifest_cmd_add(w.many, (const char *const[]){day[0]}, 1u, &ci, err, sizeof err) == 0);
    for (int manifest = 0; manifest < 2; manifest++) {
        const char *path = manifest ? w.many : w.one;
        gpstiles_dataset *a, *b;
        gpstiles_error e;
        gpstiles_scan *scan;
        CHECK(gpstiles_open(path, NULL, &a, NULL) == GPSTILES_OK);
        const gpstiles_options o = {.struct_size = sizeof o, .cache_bytes = 1u << 20, .known = a};
        const uint64_t n = points_of(a);

        /* Nothing has changed. Each of the two is closed on its own, and a scan holds the dataset, too. */
        CHECK(gpstiles_open(path, &o, &b, &e) == GPSTILES_OK && b == a);
        gpstiles_close(b);
        CHECK(points_of(a) == n && gpstiles_open(path, &o, &b, NULL) == GPSTILES_OK && b == a);
        CHECK(gpstiles_scan_open(b, NULL, &scan, NULL, NULL) == GPSTILES_OK);
        gpstiles_close(b);
        CHECK(points_of(a) == n);
        gpstiles_scan_close(scan);

        /* Wrong options are refused all the same. */
        gpstiles_options bad = o;
        bad.reserved = 1u;
        CHECK(gpstiles_open(path, &bad, &b, &e) == GPSTILES_ERR_UNSUPPORTED && b == NULL);

        /* Another file, and none: a stays what it is. */
        CHECK(gpstiles_open(day[1], &o, &b, NULL) == GPSTILES_OK && b != a && points_of(b) != n);
        gpstiles_close(b);
        CHECK(rename(path, other) == 0 && gpstiles_open(path, &o, &b, &e) == GPSTILES_ERR_IO && e.system_error == ENOENT && b == NULL);
        CHECK(rename(other, path) == 0 && points_of(a) == n);

        /* New data: a .gpsm gets segments; of a .gpt2 there is another one. The dataset before still answers. */
        if (manifest)
            CHECK(manifest_cmd_add(path, (const char *const[]){day[1]}, 1u, &ci, err, sizeof err) == 0);
        else
            CHECK(rename(day[2], path) == 0);
        CHECK(gpstiles_open(path, &o, &b, NULL) == GPSTILES_OK && b != a && points_of(b) != n && points_of(a) == n);
        const gpstiles_options p = {.struct_size = sizeof p, .known = b};
        gpstiles_close(a);
        CHECK(gpstiles_open(path, &p, &a, NULL) == GPSTILES_OK && a == b);
        gpstiles_close(a);

        /* The same file, but somebody has written to it, or only says so. */
        const struct timespec then[2] = {{.tv_sec = 1000000000}, {.tv_sec = 1000000000}};
        CHECK(utimensat(AT_FDCWD, path, then, 0) == 0 && gpstiles_open(path, &p, &a, NULL) == GPSTILES_OK && a != b);
        CHECK(points_of(a) == points_of(b));
        gpstiles_close(a);
        gpstiles_close(b);
    }
    end_world(&w);
}

/* Without its last field, which takes time, the struct of gpstiles_get_info() is the same. */
static void lib_describes_a_file_quickly(void)
{
    struct world w;
    CHECK(make_world(&w) == 0);
    const char *const path[] = {w.one, w.plain, w.rolled};
    for (int i = 0; i < 3; i++) {
        gpstiles_dataset *ds;
        gpstiles_info all = {.struct_size = sizeof all}, some = {.struct_size = offsetof(gpstiles_info, fingerprint)};
        memset(some.fingerprint, '?', sizeof some.fingerprint);
        CHECK(gpstiles_open(path[i], NULL, &ds, NULL) == GPSTILES_OK);
        CHECK(gpstiles_get_info(ds, &all, NULL) == GPSTILES_OK && gpstiles_get_info(ds, &some, NULL) == GPSTILES_OK);
        CHECK(some.struct_size == offsetof(gpstiles_info, fingerprint) && all.struct_size == sizeof all && strlen(all.fingerprint) == 32u);
        for (size_t k = 0u; k < sizeof some.fingerprint; k++)
            CHECK(some.fingerprint[k] == '?');
        some.struct_size = all.struct_size;
        CHECK(memcmp(&all, &some, offsetof(gpstiles_info, fingerprint)) == 0 && all.points == N);
        gpstiles_close(ds);
    }
    end_world(&w);
}

/* ---- Wrong calls ---- */

/* Wrong: gives `code` with and without an err, whose text has `words`, and leaves `result` (8 bytes) alone. */
#define REFUSED(code_, words, result, call)                                                                                   \
    do {                                                                                                                      \
        gpstiles_error e_ = {.code = 99}, *err = NULL;                                                                        \
        uint64_t before_ = 0u, after_ = 0u;                                                                                   \
        memcpy(&before_, (result), sizeof before_);                                                                           \
        CHECK((call) == (code_));                                                                                             \
        err = &e_;                                                                                                            \
        CHECK((call) == (code_) && e_.code == (code_));                                                                       \
        memcpy(&after_, (result), sizeof after_);                                                                             \
        CHECK(before_ == after_);                                                                                             \
        if (strstr(e_.message, (words)) == NULL) {                                                                            \
            check_fail_(__FILE__, __LINE__, e_.message);                                                                      \
            return;                                                                                                           \
        }                                                                                                                     \
    } while (0)

static void lib_refuses_wrong_calls(void)
{
    struct world w;
    CHECK(make_world(&w) == 0);
    static uint64_t counts[65536] = {42u};
    uint64_t n = 42u;
    int64_t times[256] = {42};
    gpstiles_dataset *ds = NULL, *plain = NULL, *none = NULL;
    void *nothing = NULL;
    CHECK(gpstiles_open(w.one, NULL, &ds, NULL) == GPSTILES_OK && gpstiles_open(w.plain, NULL, &plain, NULL) == GPSTILES_OK);

    /* Structs: too short, not set, longer with nothing in it (fine), longer with something in it. */
    struct {
        gpstiles_where w;
        uint64_t later[2];
    } longer = {.w = {.struct_size = sizeof longer}};
    gpstiles_where q = {.struct_size = offsetof(gpstiles_where, values) - 8u};
    REFUSED(GPSTILES_ERR_ARGUMENT, "gpstiles_where.struct_size is 64", &n, gpstiles_count(ds, &q, &n, err));
    q.struct_size = sizeof q - 4u;
    REFUSED(GPSTILES_ERR_ARGUMENT, "gpstiles_where.struct_size is 76", &n, gpstiles_count(ds, &q, &n, err));
    q.struct_size = offsetof(gpstiles_where, values); /* as the first header had it: what follows isn't read */
    q.values = "what stands here isn't asked for";
    CHECK(gpstiles_count(ds, &q, &n, NULL) == GPSTILES_OK && n == N);
    q.use = GPSTILES_WHERE_VALUES; /* that header didn't know this bit */
    n = 42u;
    REFUSED(GPSTILES_ERR_UNSUPPORTED, "use", &n, gpstiles_count(ds, &q, &n, err));
    q.struct_size = sizeof q;
    REFUSED(GPSTILES_ERR_NO_VALUES, "values", &n, gpstiles_count(ds, &q, &n, err));
    q.values = NULL;
    REFUSED(GPSTILES_ERR_ARGUMENT, "gpstiles_where.values is NULL", &n, gpstiles_count(ds, &q, &n, err));
    q.use = 0u;
    q.struct_size = 0u;
    REFUSED(GPSTILES_ERR_ARGUMENT, "struct_size is 0", &n, gpstiles_count(ds, &q, &n, err));
    q.struct_size = UINT32_MAX;
    REFUSED(GPSTILES_ERR_ARGUMENT, "struct_size", &n, gpstiles_count(ds, &q, &n, err));
    CHECK(gpstiles_count(ds, &longer.w, &n, NULL) == GPSTILES_OK && n == N);
    n = 42u;
    longer.later[1] = 1u;
    REFUSED(GPSTILES_ERR_UNSUPPORTED, "newer", &n, gpstiles_count(ds, &longer.w, &n, err));
    q = (gpstiles_where){.struct_size = sizeof q, .use = GPSTILES_WHERE_VALUES << 1};
    REFUSED(GPSTILES_ERR_UNSUPPORTED, "use", &n, gpstiles_count(ds, &q, &n, err));

    /* Places. */
    const double square[] = {1, 1, 3, 1, 3, 3, 1, 3}, cross[] = {1, 1, 3, 3, 3, 1, 1, 3}, line[] = {1, 1, 2, 1, 3, 1, 3, 3},
                 twice[] = {1, 1, 3, 1, 3, 3, 3, 1}, outside[] = {1, 1, 181, 1, 3, 3}, closed[] = {1, 1, 3, 1, 1, 1};
    q = (gpstiles_where){.struct_size = sizeof q, .use = 3u, .corners = square, .corner_count = 4u};
    REFUSED(GPSTILES_ERR_ARGUMENT, "not both", &n, gpstiles_count(ds, &q, &n, err));
    q.use = GPSTILES_WHERE_POLYGON;
    CHECK(gpstiles_count(ds, &q, &n, NULL) == GPSTILES_OK);
    n = 42u;
    const struct {
        const double *corners;
        uint32_t n;
        const char *words;
    } bad[] = {{NULL, 4u, "NULL"},      {square, 2u, "3 to 64"},     {closed, 3u, "3 to 64"},
               {square, 0u, "3 to 64"}, {square, 66u, "3 to 64"},    {cross, 4u, "cross"},
               {line, 4u, "one line"},  {twice, 4u, "at one place"}, {outside, 3u, "outside the map"}};
    for (size_t i = 0u; i < sizeof bad / sizeof bad[0]; i++) {
        q.corners = bad[i].corners;
        q.corner_count = bad[i].n;
        REFUSED(GPSTILES_ERR_ARGUMENT, bad[i].words, &n, gpstiles_count(ds, &q, &n, err));
    }
    q = (gpstiles_where){.struct_size = sizeof q, .effort = 1001u};
    REFUSED(GPSTILES_ERR_ARGUMENT, "1,000", &n, gpstiles_count(ds, &q, &n, err));
    const double boxes[][4] = {{2, 1, 1, 2}, {1, 2, 2, 1}, {-181, 1, 2, 2}, {1, 1, 2, 86}, {NAN, 1, 2, 2}, {1, 1, 2, NAN}};
    for (size_t i = 0u; i < sizeof boxes / sizeof boxes[0]; i++) {
        q = (gpstiles_where){.struct_size = sizeof q,
                             .use = GPSTILES_WHERE_BBOX,
                             .west = boxes[i][0],
                             .south = boxes[i][1],
                             .east = boxes[i][2],
                             .north = boxes[i][3]};
        REFUSED(GPSTILES_ERR_ARGUMENT, "bbox", &n, gpstiles_count(ds, &q, &n, err));
    }

    /* Times, and files without them. */
    const int64_t edges[] = {1, 2, 2, 3};
    const double shares[] = {0.5, 1.5, NAN};
    q = (gpstiles_where){.struct_size = sizeof q, .use = GPSTILES_WHERE_TIME, .t0 = 1, .t1 = INT64_MAX};
    REFUSED(GPSTILES_ERR_NO_TIME, "no times", &n, gpstiles_count(plain, &q, &n, err));
    REFUSED(GPSTILES_ERR_NO_TIME, "no times", counts, gpstiles_time_histogram(plain, NULL, edges, 2u, counts, err));
    REFUSED(GPSTILES_ERR_NO_TIME, "no times", &n, gpstiles_time_quantiles(plain, NULL, shares, 1u, times, &n, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "edges[2]", counts, gpstiles_time_histogram(ds, NULL, edges, 4u, counts, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "2 to 4,097", counts, gpstiles_time_histogram(ds, NULL, edges, 1u, counts, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "2 to 4,097", counts, gpstiles_time_histogram(ds, NULL, edges, 4098u, counts, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "q[1]", &n, gpstiles_time_quantiles(ds, NULL, shares, 2u, times, &n, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "q[0]", &n, gpstiles_time_quantiles(ds, NULL, shares + 2, 1u, times, &n, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "1 to 256", &n, gpstiles_time_quantiles(ds, NULL, shares, 0u, times, &n, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "1 to 256", &n, gpstiles_time_quantiles(ds, NULL, shares, 257u, times, &n, err));
    CHECK(times[0] == 42);

    /* Tiles. */
    q = (gpstiles_where){.struct_size = sizeof q, .use = GPSTILES_WHERE_BBOX, .east = 1, .north = 1};
    REFUSED(GPSTILES_ERR_ARGUMENT, "no box", counts, gpstiles_tile_counts(ds, 0u, 0u, 0u, &q, counts, &n, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "no such tile", counts, gpstiles_tile_counts(ds, 25u, 0u, 0u, NULL, counts, &n, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "no such tile", counts, gpstiles_tile_counts(ds, 1u, 2u, 0u, NULL, counts, &n, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "no such tile", counts, gpstiles_tile_counts(ds, 0u, 0u, 1u, NULL, counts, &n, err));

    /* NULL where something is needed. */
    REFUSED(GPSTILES_ERR_ARGUMENT, "no dataset", &n, gpstiles_count(NULL, NULL, &n, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "count is NULL", &n, gpstiles_count(ds, NULL, NULL, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "edges is NULL", &n, gpstiles_time_histogram(ds, NULL, NULL, 2u, counts, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "counts is NULL", &n, gpstiles_time_histogram(ds, NULL, edges, 2u, NULL, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "times is NULL", &n, gpstiles_time_quantiles(ds, NULL, shares, 1u, NULL, &n, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "total is NULL", &n, gpstiles_tile_counts(ds, 0u, 0u, 0u, NULL, counts, NULL, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "info is NULL", &n, gpstiles_get_info(ds, NULL, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "no dataset", &n, gpstiles_verify(NULL, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "out is NULL", &n, gpstiles_scan_open(ds, NULL, NULL, &n, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "out is NULL", &n, gpstiles_open(w.one, NULL, NULL, err));

    /* Opening. A handle that isn't made is NULL. */
    none = ds;
    REFUSED(GPSTILES_ERR_ARGUMENT, "no path", &nothing, gpstiles_open("", NULL, &none, err));
    CHECK(none == NULL);
    gpstiles_cache *cache = NULL, *small = (gpstiles_cache *)ds;
    CHECK(gpstiles_cache_create(1u << 20, &cache, NULL) == GPSTILES_OK && cache != NULL);
    REFUSED(GPSTILES_ERR_ARGUMENT, "1 MiB to 4 GiB", &nothing, gpstiles_cache_create((1u << 20) - 1u, &small, err));
    CHECK(small == NULL);
    REFUSED(GPSTILES_ERR_ARGUMENT, "1 MiB to 4 GiB", &nothing, gpstiles_cache_create((UINT64_C(4) << 30) + 1u, &small, err));
    gpstiles_options o = {.struct_size = sizeof o, .cache = cache, .cache_bytes = 1u << 20};
    REFUSED(GPSTILES_ERR_ARGUMENT, "not both", &nothing, gpstiles_open(w.one, &o, &none, err));
    o = (gpstiles_options){.struct_size = sizeof o, .cache_bytes = 1u};
    REFUSED(GPSTILES_ERR_ARGUMENT, "1 MiB to 4 GiB", &nothing, gpstiles_open(w.one, &o, &none, err));
    o = (gpstiles_options){.struct_size = sizeof o, .reserved = 1u};
    REFUSED(GPSTILES_ERR_UNSUPPORTED, "reserved", &nothing, gpstiles_open(w.one, &o, &none, err));

    /* A wrong batch changes nothing: the scan goes on, and has all rows in the end. */
    gpstiles_scan *s = NULL;
    static uint32_t x[1000];
    static int64_t t[1000];
    CHECK(gpstiles_scan_open(plain, NULL, &s, &n, NULL) == GPSTILES_OK && n == N);
    gpstiles_batch b = {.struct_size = sizeof b, .capacity = 1000u, .x = x, .time = t, .rows = 42u};
    REFUSED(GPSTILES_ERR_NO_TIME, "no times", &b, gpstiles_scan_next(s, &b, err));
    b = (gpstiles_batch){.struct_size = sizeof b, .x = x};
    REFUSED(GPSTILES_ERR_ARGUMENT, "capacity", &b, gpstiles_scan_next(s, &b, err));
    b = (gpstiles_batch){.struct_size = sizeof b, .capacity = 1000u, .x = x, .reserved = 1u};
    REFUSED(GPSTILES_ERR_UNSUPPORTED, "reserved", &b, gpstiles_scan_next(s, &b, err));
    b = (gpstiles_batch){.capacity = 1000u, .x = x};
    REFUSED(GPSTILES_ERR_ARGUMENT, "gpstiles_batch.struct_size", &b, gpstiles_scan_next(s, &b, err));
    REFUSED(GPSTILES_ERR_ARGUMENT, "batch is NULL", &n, gpstiles_scan_next(s, NULL, err));
    b = (gpstiles_batch){.struct_size = sizeof b, .capacity = 1000u, .x = x};
    int rc;
    for (n = 0u; (rc = gpstiles_scan_next(s, &b, NULL)) == GPSTILES_OK; n += b.rows) {
    }
    CHECK(rc == GPSTILES_DONE && n == N);
    gpstiles_scan_close(s);

    gpstiles_scan_close(NULL);
    gpstiles_scan_cancel(NULL);
    gpstiles_close(NULL);
    gpstiles_cache_release(NULL);
    gpstiles_cache_release(cache);
    gpstiles_close(ds);
    gpstiles_close(plain);
    end_world(&w);
}

/* ---- Files that are no good ---- */

static int patch_file(const char *path, off_t at, unsigned char with)
{
    unsigned char c;
    const int fd = open(path, O_RDWR);
    const int ok = fd >= 0 && pread(fd, &c, 1u, at) == 1 && (c = (unsigned char)(c ^ with), pwrite(fd, &c, 1u, at) == 1);
    if (fd >= 0)
        close(fd);
    return ok ? 0 : -1;
}

/* A place in a file's time index that isn't checked when the file is opened, as the index's own directory at its end is; or -1. */
static off_t time_spot(const char *path)
{
    struct stat st;
    for (off_t at = stat(path, &st) == 0 ? st.st_size - 5000 : 0; at > 4096; at -= 4096) {
        gpstiles_dataset *ds;
        if (patch_file(path, at, 0x10u) != 0)
            break;
        const int rc = gpstiles_open(path, NULL, &ds, NULL);
        gpstiles_close(ds);
        if (patch_file(path, at, 0x10u) != 0 || rc == GPSTILES_OK)
            return rc == GPSTILES_OK ? at : -1;
    }
    return -1;
}

/* A place among the points' seconds; or -1. */
static off_t seconds_spot(const char *path)
{
    unsigned char h[512];
    uint64_t at = 0u;
    const int fd = open(path, O_RDONLY);
    const int ok = fd >= 0 && pread(fd, h, sizeof h, 0) == (ssize_t)sizeof h && memcmp(h + 408, "SECS", 4u) == 0;
    if (fd >= 0)
        close(fd);
    for (unsigned k = 8u; ok && k-- > 0u;)
        at = at << 8 | h[416u + k];
    return ok ? (off_t)at + 100 : -1;
}

/* Sets a bit in a header field of a .gpt2 or .gpsm and makes its checksum right again. */
static int patch_header(const char *path, size_t at, unsigned char with)
{
    unsigned char h[512];
    const int fd = open(path, O_RDWR);
    int ok = fd >= 0 && pread(fd, h, sizeof h, 0) == (ssize_t)sizeof h;
    if (ok) {
        h[at] ^= with;
        memset(h + 16, 0, 4u);
        const uint32_t crc = (uint32_t)crc32(0u, h, sizeof h);
        for (unsigned i = 0u; i < 4u; i++)
            h[16u + i] = (unsigned char)(crc >> (8u * i));
        ok = pwrite(fd, h, sizeof h, 0) == (ssize_t)sizeof h;
    }
    if (fd >= 0)
        close(fd);
    return ok ? 0 : -1;
}

static int write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    return f != NULL && fputs(text, f) >= 0 && fclose(f) == 0 ? 0 : -1;
}

static void lib_says_what_is_wrong_with_a_file(void)
{
    struct world w;
    CHECK(make_world(&w) == 0);
    void *nothing = NULL;
    gpstiles_dataset *ds = NULL;
    gpstiles_error e;
    char path[128];
    snprintf(path, sizeof path, "%s/missing.gpt2", w.dir);
    CHECK(gpstiles_open(path, NULL, &ds, &e) == GPSTILES_ERR_IO && e.system_error == ENOENT &&
          strstr(e.message, "missing.gpt2: ") != NULL);
    REFUSED(GPSTILES_ERR_CORRUPT, "folder", &nothing, gpstiles_open(w.dir, NULL, &ds, err));
    snprintf(path, sizeof path, "%s/text.csv", w.dir);
    CHECK(write_text(path, "lon,lat\n1,2\n") == 0);
    REFUSED(GPSTILES_ERR_CORRUPT, "text.csv: not a .gpt2 or .gpsm file", &nothing, gpstiles_open(path, NULL, &ds, err));
    CHECK(write_text(path, "") == 0);
    REFUSED(GPSTILES_ERR_CORRUPT, "not a .gpt2", &nothing, gpstiles_open(path, NULL, &ds, err));
    CHECK(write_text(path, "GPSMAN1") == 0); /* with its 0 byte missing */
    REFUSED(GPSTILES_ERR_CORRUPT, "not a .gpt2", &nothing, gpstiles_open(path, NULL, &ds, err));
    REFUSED(GPSTILES_ERR_UNSUPPORTED, "version 1", &nothing, gpstiles_open(w.old, NULL, &ds, err));
    CHECK(ds == NULL);

    /* A newer version, or an unknown flag, under a right checksum: newer, not damaged. */
    CHECK(patch_file(w.one, 8, 4u) == 0);
    REFUSED(GPSTILES_ERR_UNSUPPORTED, "newer", &nothing, gpstiles_open(w.one, NULL, &ds, err));
    CHECK(patch_file(w.one, 8, 4u) == 0 && patch_header(w.one, 23u, 0x40u) == 0);
    REFUSED(GPSTILES_ERR_UNSUPPORTED, "newer", &nothing, gpstiles_open(w.one, NULL, &ds, err));
    CHECK(patch_file(w.one, 20, 0x10u) == 0); /* and this without a right one */
    REFUSED(GPSTILES_ERR_CORRUPT, "damaged", &nothing, gpstiles_open(w.one, NULL, &ds, err));
    CHECK(patch_file(w.one, 20, 0x10u) == 0 && patch_header(w.one, 23u, 0x40u) == 0);
    CHECK(patch_file(w.many, 8, 2u) == 0);
    REFUSED(GPSTILES_ERR_UNSUPPORTED, "version 3", &nothing, gpstiles_open(w.many, NULL, &ds, err));
    CHECK(patch_file(w.many, 8, 2u) == 0 && patch_header(w.many, 23u, 1u) == 0);
    REFUSED(GPSTILES_ERR_UNSUPPORTED, "flags", &nothing, gpstiles_open(w.many, NULL, &ds, err));
    CHECK(patch_header(w.many, 23u, 1u) == 0 && patch_file(w.many, 600, 1u) == 0);
    REFUSED(GPSTILES_ERR_CORRUPT, "CRC", &nothing, gpstiles_open(w.many, NULL, &ds, err));
    CHECK(patch_file(w.many, 600, 1u) == 0 && gpstiles_open(w.many, NULL, &ds, &e) == GPSTILES_OK);
    gpstiles_close(ds);

    /* A section that only a later version knows: questions have answers, but the file can't be checked. */
    uint64_t some = 0u;
    CHECK(gpstiles_open("tests/golden/format/gpt2_section_unknown_ok.gpt2", NULL, &ds, NULL) == GPSTILES_OK);
    CHECK(gpstiles_count(ds, NULL, &some, NULL) == GPSTILES_OK && some == 4206u);
    REFUSED(GPSTILES_ERR_UNSUPPORTED, "can't be checked: it has a section NOTE, which this program doesn't know. The rest is right", &some, gpstiles_verify(ds, err));
    gpstiles_close(ds);

    /* A wrong bit among the points or the times: the questions that need the block say so, others still have answers. */
    const off_t spots[] = {700, time_spot(w.one)};
    for (int i = 0; i < 2; i++) {
        uint64_t n = 42u;
        CHECK(patch_file(w.one, spots[i], 0x10u) == 0 && gpstiles_open(w.one, NULL, &ds, NULL) == GPSTILES_OK);
        const gpstiles_where early = {.struct_size = sizeof early, .use = GPSTILES_WHERE_TIME, .t0 = 0, .t1 = BEGIN + PART};
        REFUSED(GPSTILES_ERR_CORRUPT, "damaged", &n, gpstiles_verify(ds, err));
        CHECK(gpstiles_count(ds, NULL, &n, NULL) == GPSTILES_OK && n == N);
        gpstiles_scan *s[2] = {NULL};
        static int64_t t[4096];
        static uint32_t x[4096];
        gpstiles_batch b = {.struct_size = sizeof b, .capacity = 4096u, .x = x, .time = t};
        const int opened = gpstiles_scan_open(ds, i == 1 ? &early : NULL, &s[0], NULL, &e);
        if (opened == GPSTILES_OK) {
            CHECK(gpstiles_scan_fork(s[0], &s[1], NULL) == GPSTILES_OK);
            int rc[2] = {0};
            for (int turn = 0; rc[turn % 2] == GPSTILES_OK; turn++)
                rc[turn % 2] = gpstiles_scan_next(s[turn % 2], &b, &e);
            /* Both handles give the same error now, however often they are asked. */
            for (int k = 0; k < 4; k++) {
                gpstiles_error again;
                CHECK(gpstiles_scan_next(s[k % 2], &b, &again) == GPSTILES_ERR_CORRUPT &&
                      strcmp(again.message, e.message) == 0);
            }
        } else {
            CHECK(opened == GPSTILES_ERR_CORRUPT && s[0] == NULL);
        }
        gpstiles_scan_close(s[0]);
        gpstiles_scan_close(s[1]);
        gpstiles_close(ds);
        CHECK(patch_file(w.one, spots[i], 0x10u) == 0);
    }
    /* Something writes into the file while it is open. */
    CHECK(gpstiles_open(w.one, NULL, &ds, NULL) == GPSTILES_OK && gpstiles_verify(ds, NULL) == GPSTILES_OK);
    CHECK(patch_file(w.one, 700, 1u) == 0);
    REFUSED(GPSTILES_ERR_CORRUPT, "damaged", &nothing, gpstiles_verify(ds, err));
    gpstiles_close(ds);

    /* The files of a .gpsm lie beside it, not beside a link to it. A link to a .gpt2 is as good as the file. */
    char elsewhere[128];
    snprintf(elsewhere, sizeof elsewhere, "%s/link.gpsm", w.dir);
    CHECK(symlink(w.many, elsewhere) == 0 && gpstiles_open(elsewhere, NULL, &ds, &e) == GPSTILES_ERR_IO && ds == NULL);
    CHECK(e.system_error == ELOOP && strstr(e.message, "link.gpsm: a symbolic link: open the .gpsm by its own name") != NULL);
    CHECK(unlink(elsewhere) == 0 && symlink(w.one, elsewhere) == 0 && patch_file(w.one, 700, 1u) == 0);
    CHECK(gpstiles_open(elsewhere, NULL, &ds, NULL) == GPSTILES_OK && gpstiles_verify(ds, NULL) == GPSTILES_OK);
    gpstiles_close(ds);

    /* A segment that is gone, and one that is newer. */
    CHECK(gpstiles_open(w.many, NULL, &ds, NULL) == GPSTILES_OK);
    struct manifest *m = NULL;
    CHECK(manifest_open(w.many, NULL, &m, path, sizeof path) == 0);
    char segment[160];
    snprintf(segment, sizeof segment, "%s/%s", w.dir, m->segs[1].filename);
    manifest_close(m);
    CHECK(patch_header(segment, 23u, 0x40u) == 0);
    REFUSED(GPSTILES_ERR_CORRUPT, "", &nothing, gpstiles_verify(ds, err)); /* it was opened when it was good */
    gpstiles_close(ds);
    REFUSED(GPSTILES_ERR_UNSUPPORTED, "segment", &nothing, gpstiles_open(w.many, NULL, &ds, err));
    CHECK(unlink(segment) == 0 && gpstiles_open(w.many, NULL, &ds, &e) == GPSTILES_ERR_IO && e.system_error == ENOENT);
    end_world(&w);
}

/* The file of many.gpsm's second segment. */
static int find_segment(const struct world *w, char *out, size_t cap)
{
    struct manifest *m;
    char err[192];
    if (manifest_open(w->many, NULL, &m, err, sizeof err) != 0)
        return -1;
    snprintf(out, cap, "%s/%s", w->dir, m->segs[1].filename);
    manifest_close(m);
    return 0;
}

/* Writes into, lengthens or shortens a file that is open: verify must notice, and be content again when it is as before. */
static void lib_verify_notices_a_changed_file(void)
{
    struct world w;
    CHECK(make_world(&w) == 0);
    char segment[192];
    CHECK(find_segment(&w, segment, sizeof segment) == 0);
    const struct {
        const char *opened, *changed;
    } pair[] = {{w.one, w.one}, {w.many, segment}, {w.many, w.many}};
    for (size_t i = 0u; i < sizeof pair / sizeof pair[0]; i++) {
        const char *path = pair[i].changed;
        gpstiles_dataset *ds = NULL;
        gpstiles_error e;
        struct stat st;
        CHECK(gpstiles_open(pair[i].opened, NULL, &ds, NULL) == GPSTILES_OK && stat(path, &st) == 0);
        const struct timespec long_ago[2] = {{.tv_sec = 1000000000}, {.tv_sec = 1000000000}};
        CHECK(utimensat(AT_FDCWD, path, long_ago, 0) == 0 && gpstiles_verify(ds, &e) == GPSTILES_OK); /* only its dates */

        FILE *f = fopen(path, "ab");
        CHECK(f != NULL && fputc(0, f) == 0 && fclose(f) == 0);
        CHECK(gpstiles_verify(ds, &e) == GPSTILES_ERR_CORRUPT && e.system_error == 0);
        CHECK(strstr(e.message, i == 1u ? ".gpt2 size" : "opened") != NULL);
        CHECK(truncate(path, st.st_size) == 0 && gpstiles_verify(ds, &e) == GPSTILES_OK);
        CHECK(patch_file(path, st.st_size - 3, 0x10u) == 0 && gpstiles_verify(ds, &e) == GPSTILES_ERR_CORRUPT);
        CHECK(patch_file(path, st.st_size - 3, 0x10u) == 0 && gpstiles_verify(ds, &e) == GPSTILES_OK);
        CHECK(truncate(path, st.st_size - 1) == 0 && gpstiles_verify(ds, &e) == GPSTILES_ERR_CORRUPT && e.system_error == 0);
        gpstiles_close(ds);
        CHECK(gpstiles_open(pair[i].opened, NULL, &ds, &e) == GPSTILES_ERR_CORRUPT && ds == NULL && e.system_error == 0);
        end_world(&w);
        CHECK(make_world(&w) == 0 && find_segment(&w, segment, sizeof segment) == 0);
    }
    end_world(&w);
}

/* With more and more work allowed, a polygon's question about times is refused, and from some point on answered right. And
 * `effort` allows more work. */
static void answers_right_or_refuses(int seconds)
{
    struct world w;
    CHECK(make_world_of(&w, seconds) == 0);
    struct manifest *m;
    char err[192];
    const char *why = NULL;
    CHECK(manifest_open(w.many, NULL, &m, err, sizeof err) == 0);
    uint32_t refused = 0u, answered = 0u;
    for (uint32_t i = 0u; i < 60u; i++) {
        struct question q;
        ask(&q, &w, (uint32_t)GPSTILES_WHERE_POLYGON | (i % 2u != 0u ? (uint32_t)GPSTILES_WHERE_TIME : 0u));
        struct rows_where rw = {.place = ROWS_POLYGON, .has_time = i % 2u != 0u, .t0 = q.where.t0, .t1 = q.where.t1};
        CHECK(area_make_poly(q.corner, q.pn, &rw.poly, &why) == AREA_OK);
        int64_t edges[300];
        uint64_t want[300] = {0}, counts[300];
        const uint32_t n = 2u + (uint32_t)below(i % 3u == 0u ? 298u : 6u);
        for (uint32_t k = 0u; k < n; k++)
            edges[k] = BEGIN + 3 * PART / n * k + (int64_t)below((uint64_t)(PART / n));
        for (uint32_t r = 0u; r < N; r++) {
            for (uint32_t k = 0u; wanted(&q, &w.row[r]) && k + 1u < n; k++)
                want[k] += w.row[r].t >= edges[k] && w.row[r].t < edges[k + 1u];
        }
        int enough = 0;
        for (uint64_t allowed = 1u; allowed <= UINT64_C(1) << 24; allowed *= 2u) {
            struct rows_set set;
            CHECK(rows_find(NULL, m, &rw, &set, &why) == AREA_OK);
            set.left.wm_positions_left = allowed;
            const enum area_status st = rows_histogram(&set, edges, n, counts);
            CHECK(enough || st == AREA_LIMIT || st == AREA_OK);
            enough |= st == AREA_OK;
            CHECK(!enough || (st == AREA_OK && memcmp(counts, want, (n - 1u) * sizeof *want) == 0));
            refused += st == AREA_LIMIT;
            answered += st == AREA_OK;
            rows_free(&set);
        }
        CHECK(enough);
    }
    CHECK(refused > 300u && answered > 300u);
    static const uint32_t efforts[] = {0u, 1u, 2u, 3u, 500u, 1000u};
    for (size_t i = 0u; i < sizeof efforts / sizeof efforts[0]; i++) {
        const uint32_t effort = efforts[i];
        struct rows_where rw = {.place = ROWS_POLYGON, .effort = effort};
        struct rows_set set;
        CHECK(area_make_poly((const double[]){100.0, 1.0, 101.0, 1.0, 100.5, 2.0}, 3u, &rw.poly, &why) == AREA_OK);
        CHECK(rows_find(NULL, m, &rw, &set, &why) == AREA_OK && set.limited);
        CHECK_EQ_U64(set.left.wm_positions_left, UINT64_C(4194304) * 2u * (effort > 1u ? effort : 1u)); /* twice for three files */
        rows_free(&set);
    }
    /* A question begins with what looking at every pair of sides leaves of the raised limit, as in the server. */
    for (uint32_t effort = 0u; effort <= 3u; effort++) {
        struct rows_where rw = {.place = ROWS_POLYGON, .poly = {.n = 64u}, .effort = effort};
        struct area_poly_limits lim;
        for (uint32_t files = 1u; files <= 4u; files *= 4u) {
            CHECK(rows_limits(&rw, files, &lim) == AREA_OK);
            CHECK_EQ_U64(lim.max_geom_ops, UINT64_C(8388608) * (files == 4u ? 2u : 1u) * (effort > 1u ? effort : 1u) - 1952u);
        }
        rw.place = ROWS_BOX;
        CHECK(rows_limits(&rw, 1u, &lim) == AREA_OK && lim.max_geom_ops % 8388608u == 0u);
    }
    /* What is left after looking at every pair of sides, which the raised limit pays for, too: 64 * 61 / 2 of them. */
    struct area_poly_limits grown;
    struct area_polygon poly = {.n = 64u};
    for (uint32_t effort = 1u; effort <= 3u; effort++) {
        area_poly_default_limits(&grown);
        area_poly_grow_limits(&grown, 1u, effort);
        grown.max_geom_ops -= UINT64_C(8388608) * effort - 1952u;
        CHECK(area_poly_charge_shape(&poly, &grown.max_geom_ops) == 0 && grown.max_geom_ops == 0u);
        CHECK(area_poly_charge_shape(&poly, &grown.max_geom_ops) == -1 && grown.max_geom_ops == 0u);
    }
    manifest_close(m);
    end_world(&w);
}

static void lib_answers_right_or_refuses(void)
{
    answers_right_or_refuses(0);
    answers_right_or_refuses(1);
}

/* The runs of points that a box may cut out have one limit in all files. With any limit below what the box needs there is no
 * answer, also with one that a file, or the files before it, use up exactly. */
static void lib_limits_the_runs_of_a_box(void)
{
    struct world w;
    CHECK(make_world(&w) == 0);
    struct manifest *m;
    char err[192];
    CHECK(manifest_open(w.many, NULL, &m, err, sizeof err) == 0);
    uint32_t files = 0u;
    for (uint32_t i = 0u; i < 40u; i++) {
        struct question q;
        const char *why = NULL;
        struct rows_set all, set;
        ask(&q, &w, GPSTILES_WHERE_BBOX);
        struct rows_where rw = {.place = ROWS_BOX, .box = {.x0 = q.x0, .y0 = q.y0, .x1 = q.x1, .y1 = q.y1}};
        CHECK(rows_find(NULL, m, &rw, &all, &why) == AREA_OK && why == NULL);
        size_t runs = 0u, upto[4] = {0u};
        for (uint32_t f = 0u; f < all.n; f++)
            upto[f] = runs += all.file[f].n;
        CHECK(runs > 0u);
        files += all.n;
        for (uint32_t f = 0u; f <= all.n; f++) { /* a file's runs to the last one, one less, and one more */
            const size_t edge = f < all.n ? upto[f] : 2u;
            for (size_t most = edge - 1u; most <= edge + 1u; most++) {
                rw.most = most;
                if (most == 0u)
                    continue;
                const enum area_status st = rows_find(NULL, m, &rw, &set, &why);
                CHECK(st == (most >= runs ? AREA_OK : AREA_LIMIT));
                CHECK(st == AREA_OK ? set.n == all.n : set.n == 0u && why != NULL && strstr(why, "4,194,304 runs") != NULL);
                rows_free(&set);
            }
        }
        rows_free(&all);
    }
    CHECK(files > 80u && ROWS_MAX_INTERVALS == 4194304u);
    manifest_close(m);
    end_world(&w);
}

/* A name in an error text: '?' for what isn't UTF-8 or is a control character. */
static void lib_error_texts_are_text(void)
{
    static const struct {
        const char *name, *text;
    } c[] = {{"plain.gpt2", "plain.gpt2"},
             {"\xc3\xa4\xe6\xb5\xb7\xf0\x9f\x97\xba", "\xc3\xa4\xe6\xb5\xb7\xf0\x9f\x97\xba"},
             {"a\nb\tc\x7f\x01", "a?b?c??"},
             {"\xe4.gpt2", "?.gpt2"},                          /* Latin-1 */
             {"\x80\xbfx", "??x"},                            /* only the end of a character */
             {"\xc3(\xe6\xb5(\xf0\x9f\x97(", "?(?\?(?\?\?("}, /* only its beginning */
             {"\xc0\xaf\xe0\x80\xaf\xf0\x80\x80\xaf", "?????????"},    /* longer than needed */
             {"\xed\xa0\x80\xf4\x90\x80\x80\xf8\x90\x80\x80", "???????????"}, /* no characters */
             {"\xc2\x85\xc2\xa0", "??\xc2\xa0"}};             /* a control character, and one that isn't */
    for (size_t i = 0u; i < sizeof c / sizeof c[0]; i++) {
        char path[128];
        gpstiles_dataset *ds;
        gpstiles_error e;
        snprintf(path, sizeof path, "/tmp/%s", c[i].name);
        CHECK(gpstiles_open(path, NULL, &ds, &e) == GPSTILES_ERR_IO && e.system_error != 0);
        CHECK(strncmp(e.message, c[i].text, strlen(c[i].text)) == 0 && strncmp(e.message + strlen(c[i].text), ": ", 2u) == 0);
    }
}

/* A file name that is too long for an error text is cut between two characters, not in the middle of one. */
static void lib_cuts_names_between_characters(void)
{
    static const char *const letter[] = {"x", "\xc3\xa4", "\xe6\xb5\xb7", "\xf0\x9f\x97\xba"}; /* 1 to 4 bytes long */
    for (size_t k = 0u; k < 4u; k++) {
        for (size_t before = 0u; before < 4u; before++) {
            char path[256] = "/tmp/";
            memcpy(path + 5, "abc", before);
            for (size_t i = 0u; i < 60u && strlen(path) < 240u; i++)
                strcat(path, letter[k]);
            gpstiles_dataset *ds;
            gpstiles_error e;
            CHECK(gpstiles_open(path, NULL, &ds, &e) == GPSTILES_ERR_IO && e.system_error == ENOENT);
            const size_t whole = before + (79u - before) / (k + 1u) * (k + 1u), all = strlen(path + 5);
            const size_t kept = all < 79u ? all : whole;
            CHECK(strncmp(e.message, path + 5, kept) == 0 && strncmp(e.message + kept, ": ", 2u) == 0);
        }
    }
}

/* ---- Ranks ---- */

/* The answers of DuckDB 1.2.2, 1.4.4, 2.0.0 and 2.0.1 to SELECT quantile_disc(i, q) FROM range(1, n + 1) t(i), q written as a
 * decimal. As a DOUBLE, versions up to 2.0.0 make 0.55 of 100 the 56th. */
static void lib_ranks_like_duckdb(void)
{
    static const struct {
        uint64_t n;
        double q;
        uint64_t rank;
    } c[] = {{1u, 0.0, 1u},       {1u, 1.0, 1u},          {2u, 0.5, 1u},          {3u, 0.5, 2u},          {7u, 0.25, 2u},
             {10u, 0.0, 1u},      {10u, 0.1, 1u},         {10u, 0.5, 5u},         {10u, 0.7, 7u},         {10u, 0.9, 9u},
             {10u, 0.95, 10u},    {10u, 1.0, 10u},        {20u, 0.1, 2u},         {20u, 0.9, 18u},        {80u, 0.1, 8u},
             {80u, 0.9, 72u},     {80u, 0.99, 80u},       {100u, 0.1, 10u},       {100u, 0.7, 70u},       {100u, 0.9, 90u},
             {100u, 0.95, 95u},   {100u, 0.99, 99u},      {1000u, 0.1, 100u},     {1000u, 0.9, 900u},     {1000u, 0.999, 999u},
             {4097u, 0.9, 3688u}, {100000u, 0.1, 10000u}, {100000u, 0.9, 90000u}, {100000u, 1.0, 100000u},
             {25u, 0.28, 7u},     {25u, 0.56, 14u},       {50u, 0.14, 7u},        {50u, 0.56, 28u},       {100u, 0.07, 7u},
             {100u, 0.28, 28u},   {100u, 0.29, 29u},      {100u, 0.55, 55u},      {100u, 0.56, 56u},      {100u, 0.57, 57u}};
    for (size_t i = 0u; i < sizeof c / sizeof c[0]; i++)
        CHECK_EQ_U64(c[i].rank, rows_rank(c[i].n, c[i].q));
    /* Shares of two digits of up to a trillion points, three of a few billion, six of a hundred million: in whole numbers. */
    static const uint64_t parts[] = {100u, 1000u, 1000000u}, most[] = {1000000000000u, 4000000000u, 100000000u};
    for (uint32_t i = 0u; i < 200000u; i++) {
        const uint64_t all = parts[i % 3u], n = 1u + below(i % 2u == 0u ? most[i % 3u] : 1000u), a = below(all + 1u);
        const uint64_t k = n / all * a + (n % all * a + all - 1u) / all;
        CHECK_EQ_U64(k > 1u ? k : 1u, rows_rank(n, (double)a / (double)all));
    }
    /* What the header says about shares that are a little above: 2^-50 of them is forgiven, twice that isn't. */
    CHECK_EQ_U64(1u, rows_rank(2u, 0.5 + 0x1p-50));
    CHECK_EQ_U64(2u, rows_rank(2u, 0.5 + 0x1p-49));
}

/* ---- How scans end ---- */

static void lib_ends_scans_as_promised(void)
{
    struct world w;
    CHECK(make_world(&w) == 0);
    gpstiles_dataset *ds;
    gpstiles_error e;
    static uint32_t x[4096];
    gpstiles_batch b = {.struct_size = sizeof b, .capacity = 100u, .x = x};
    CHECK(gpstiles_open(w.many, NULL, &ds, NULL) == GPSTILES_OK);
    sort_rows(&w, 1);

    /* Cancelled through one handle: every handle says so, also a new one, and one that was done. */
    gpstiles_scan *a = NULL, *c = NULL, *d = NULL;
    CHECK(gpstiles_scan_open(ds, NULL, &a, NULL, NULL) == GPSTILES_OK && gpstiles_scan_fork(a, &c, NULL) == GPSTILES_OK);
    CHECK(gpstiles_scan_next(a, &b, NULL) == GPSTILES_OK && b.rows == 100u && gpstiles_scan_next(c, &b, NULL) == GPSTILES_OK);
    gpstiles_scan_cancel(c);
    CHECK(gpstiles_scan_next(a, &b, &e) == GPSTILES_ERR_CANCELLED && e.code == GPSTILES_ERR_CANCELLED &&
          strstr(e.message, "cancelled") != NULL);
    CHECK(gpstiles_scan_next(c, &b, NULL) == GPSTILES_ERR_CANCELLED && gpstiles_scan_fork(a, &d, NULL) == GPSTILES_OK);
    CHECK(gpstiles_scan_next(d, &b, NULL) == GPSTILES_ERR_CANCELLED);
    gpstiles_scan_close(a);
    gpstiles_scan_close(c);
    gpstiles_scan_close(d);

    /* A handle closed before its first row, after its last, or when it has given all that it took, takes nothing with it. One
     * closed in between does. */
    for (int when = 0; when < 4; when++) {
        CHECK(gpstiles_scan_open(ds, NULL, &a, NULL, NULL) == GPSTILES_OK && gpstiles_scan_fork(a, &c, NULL) == GPSTILES_OK);
        uint64_t n = 0u;
        if (when == 1)
            CHECK(gpstiles_scan_next(c, &b, NULL) == GPSTILES_OK);
        for (; when == 2 && gpstiles_scan_next(c, &b, NULL) == GPSTILES_OK; n += b.rows) {
        }
        for (int more = when == 3; more; n += b.rows) { /* a segment has so few points here that they are one piece */
            CHECK(gpstiles_scan_next(c, &b, NULL) == GPSTILES_OK && b.first_row + b.rows < N);
            more = w.row[b.first_row + b.rows].segment == w.row[b.first_row].segment;
        }
        gpstiles_scan_close(c);
        int rc;
        for (; (rc = gpstiles_scan_next(a, &b, NULL)) == GPSTILES_OK; n += b.rows) {
        }
        CHECK(when == 1 ? rc == GPSTILES_ERR_CANCELLED : rc == GPSTILES_DONE && n == N);
        gpstiles_scan_close(a);
    }

    /* The dataset is closed first, and its files are deleted: the scan goes on. No points: a scan that is done at once. */
    const gpstiles_where never = {.struct_size = sizeof never, .use = GPSTILES_WHERE_TIME, .t0 = 5, .t1 = 4};
    uint64_t most = 42u, n = 0u;
    CHECK(gpstiles_scan_open(ds, &never, &c, &most, NULL) == GPSTILES_OK && most == 0u);
    CHECK(gpstiles_scan_next(c, &b, NULL) == GPSTILES_DONE && b.rows == 0u && gpstiles_scan_next(c, &b, NULL) == GPSTILES_DONE);
    CHECK(gpstiles_scan_open(ds, NULL, &a, NULL, NULL) == GPSTILES_OK);
    gpstiles_close(ds);
    rm_tree_shallow(w.dir);
    int rc;
    for (; (rc = gpstiles_scan_next(a, &b, NULL)) == GPSTILES_OK; n += b.rows) {
    }
    CHECK(rc == GPSTILES_DONE && n == N);
    gpstiles_scan_close(a);
    gpstiles_scan_close(c);
    end_world(&w);
}

/* ---- Arrow ---- */

/* How big a piece of memory from malloc() is. */
static size_t memory_of(void *p)
{
#ifdef __APPLE__
    return malloc_size(p);
#else
    return malloc_usable_size(p);
#endif
}

static const struct {
    const char *name, *format;
} arrow_column[7] = {{"lon", "g"}, {"lat", "g"}, {"time", "tss:UTC"}, {"x", "I"}, {"y", "I"}, {"row", "L"}, {"geometry", "+s"}};

/* Whether Arrow's metadata are the pairs of texts given, up to a NULL. */
static int metadata_are(const char *m, const char *const *texts)
{
    int32_t n, len;
    if (m == NULL)
        return texts[0] == NULL;
    memcpy(&n, m, sizeof n);
    m += sizeof n;
    for (int32_t i = 0; i < 2 * n; i++) {
        memcpy(&len, m, sizeof len);
        if (texts[i] == NULL || (size_t)len != strlen(texts[i]) || memcmp(m + sizeof len, texts[i], (size_t)len) != 0)
            return 0;
        m += (int32_t)sizeof len + len;
    }
    return texts[2 * n] == NULL;
}

static int schema_is_right(const struct ArrowSchema *a, uint32_t columns, const char *step)
{
    const char *const none[] = {NULL}, *const time[] = {"gpstiles:time_step", step, NULL};
    static const char *const point[] = {"ARROW:extension:name", "geoarrow.point", "ARROW:extension:metadata",
                                      "{\"crs\":\"OGC:CRS84\",\"crs_type\":\"authority_code\"}", NULL};
    int64_t n = 0;
    int ok = strcmp(a->format, "+s") == 0 && a->name[0] == '\0' && a->metadata == NULL && a->flags == 0 && a->dictionary == NULL;
    for (uint32_t c = 0u; ok && c < 7u; c++) {
        if ((columns >> c & 1u) == 0u)
            continue;
        ok = n < a->n_children;
        const struct ArrowSchema *f = ok ? a->children[n++] : a;
        ok = ok && strcmp(f->name, arrow_column[c].name) == 0 && strcmp(f->format, arrow_column[c].format) == 0 && f->flags == 0 &&
             f->dictionary == NULL && f->release != NULL && metadata_are(f->metadata, c == 2u ? time : c == 6u ? point : none) &&
             f->n_children == (c == 6u ? 2 : 0);
        for (int k = 0; ok && k < f->n_children; k++)
            ok = strcmp(f->children[k]->name, k == 0 ? "x" : "y") == 0 && strcmp(f->children[k]->format, "g") == 0 &&
                 f->children[k]->flags == 0 && f->children[k]->n_children == 0 && f->children[k]->metadata == NULL;
    }
    return ok && n == a->n_children;
}

/* The values of a column without children, or NULL if its description is wrong. */
static const void *arrow_values(const struct ArrowArray *a, int64_t rows)
{
    const int ok = a->length == rows && a->null_count == 0 && a->offset == 0 && a->n_buffers == 2 && a->n_children == 0 &&
                   a->dictionary == NULL && a->buffers[0] == NULL && (uintptr_t)a->buffers[1] % 64u == 0u;
    return ok ? a->buffers[1] : NULL;
}

/* Whether a batch has `rows` rows, which are those of the world from `first` on. */
static int batch_is_right(const struct ArrowArray *a, uint32_t columns, const struct world *w, uint32_t first, int64_t rows)
{
    const void *v[8] = {NULL};
    int64_t n = 0;
    int ok = a->length == rows && a->null_count == 0 && a->offset == 0 && a->n_buffers == 1 && a->buffers[0] == NULL;
    for (uint32_t c = 0u; ok && c < 7u; c++) {
        if ((columns >> c & 1u) == 0u)
            continue;
        const struct ArrowArray *f = a->children[n++];
        if (c < 6u) {
            ok = (v[c] = arrow_values(f, rows)) != NULL;
        } else {
            ok = f->length == rows && f->null_count == 0 && f->offset == 0 && f->n_buffers == 1 && f->buffers[0] == NULL &&
                 f->n_children == 2 && (v[6] = arrow_values(f->children[0], rows)) != NULL &&
                 (v[7] = arrow_values(f->children[1], rows)) != NULL;
        }
    }
    for (int64_t i = 0; ok && i < rows; i++) {
        const struct row *r = &w->row[first + i];
        for (int c = 0; ok && c < 8; c++) {
            ok = v[c] == NULL || (c == 0 || c == 6   ? ((const double *)v[c])[i] == middle_lon(r->x)
                                  : c == 1 || c == 7 ? ((const double *)v[c])[i] == middle_lat(r->y)
                                  : c == 2           ? ((const int64_t *)v[c])[i] == r->t
                                  : c == 3           ? ((const uint32_t *)v[c])[i] == r->x
                                  : c == 4           ? ((const uint32_t *)v[c])[i] == r->y
                                                     : ((const uint64_t *)v[c])[i] == (uint64_t)(first + i));
        }
    }
    return ok && n == a->n_children;
}

static void streams_rows_to_arrow(int kind)
{
    const char *step = kind == SECONDS ? "1" : "60";
    struct world w;
    CHECK(make_world_of(&w, kind) == 0);
    sort_rows(&w, 1);
    gpstiles_dataset *ds, *plain;
    gpstiles_error e;
    gpstiles_scan *a = NULL, *b = NULL;
    struct ArrowArrayStream s, t;
    struct ArrowSchema schema;
    struct ArrowArray batch, kept[40];
    CHECK(gpstiles_open(w.many, NULL, &ds, NULL) == GPSTILES_OK && gpstiles_open(w.plain, NULL, &plain, NULL) == GPSTILES_OK);

    /* Every choice of columns, with batches of several lengths. */
    for (uint32_t columns = 1u; columns < 128u; columns++) {
        const uint32_t read = (columns >> 6u & 1u) != 0u ? columns | 3u : columns; /* a point's coordinates are lon and lat */
        size_t row_bytes = 0u;
        for (uint32_t c = 0u; c < 6u; c++)
            row_bytes += (read >> c & 1u) == 0u ? 0u : c == 3u || c == 4u ? 4u : 8u;
        static const uint32_t sizes[] = {0u, 1u << 24, 30000u, 29999u, 15000u, 9973u, 1000u, 40000u};
        const uint32_t size = sizes[columns % 8u], full = size == 0u ? 65536u : size;
        CHECK(gpstiles_scan_open(ds, NULL, &a, NULL, NULL) == GPSTILES_OK);
        CHECK(gpstiles_scan_to_arrow(a, columns, size, &s, NULL) == GPSTILES_OK && s.get_last_error(&s) == NULL);
        CHECK(s.get_schema(&s, &schema) == 0 && schema_is_right(&schema, columns, step));
        schema.release(&schema);
        CHECK(schema.release == NULL);
        uint32_t n = 0u;
        for (; s.get_next(&s, &batch) == 0 && batch.release != NULL; n += (uint32_t)batch.length) {
            const uint32_t left = N - n;
            CHECK(batch_is_right(&batch, columns, &w, n, left < full ? left : full));
            const size_t needed = (size_t)batch.length * row_bytes;
            CHECK(memory_of(batch.private_data) < needed + needed / 4u + 40000u); /* macOS 15 rounds up to 32 KiB; and the structs */
            batch.release(&batch);
            CHECK(batch.release == NULL);
        }
        CHECK(n == N && s.get_next(&s, &batch) == 0 && batch.release == NULL && s.get_last_error(&s) == NULL);
        s.release(&s);
        CHECK(s.release == NULL);
    }

    /* Two streams of one scan. Batches, a schema and single columns outlive the streams, the dataset and each other. */
    CHECK(gpstiles_scan_open(ds, NULL, &a, NULL, NULL) == GPSTILES_OK && gpstiles_scan_fork(a, &b, NULL) == GPSTILES_OK);
    CHECK(gpstiles_scan_to_arrow(a, 127u, 1000u, &s, NULL) == GPSTILES_OK);
    CHECK(gpstiles_scan_to_arrow(b, GPSTILES_COLUMN_ROW, 777u, &t, NULL) == GPSTILES_OK);
    unsigned char *seen = calloc(N, 1u);
    CHECK(seen != NULL && s.get_schema(&s, &schema) == 0);
    uint32_t n = 0u, more = 2u;
    for (uint32_t i = 0u; more > 0u; i++) {
        struct ArrowArrayStream *from = i % 3u == 0u ? &t : &s;
        CHECK(n < 40u && from->get_next(from, &kept[n]) == 0);
        if (kept[n].release == NULL) {
            more--;
            from = from == &s ? &t : &s; /* the other one to its end */
            for (; n < 40u && from->get_next(from, &kept[n]) == 0 && kept[n].release != NULL; n++) {
            }
            more--;
        } else {
            n++;
        }
    }
    s.release(&s);
    t.release(&t);
    gpstiles_close(ds);
    CHECK(schema_is_right(&schema, 127u, step));
    struct ArrowSchema field = *schema.children[2]; /* taken out, as the specification says */
    schema.children[2]->release = NULL;
    schema.release(&schema);
    CHECK(strcmp(field.name, "time") == 0);
    field.release(&field);
    uint64_t next[2] = {0u}; /* no stream gives a row before this one */
    for (uint32_t i = 0u; i < n; i++) {
        const int64_t rows = kept[i].length;
        const int which = kept[i].n_children == 1;
        struct ArrowArray *numbers = kept[i].children[which ? 0 : 5], mine = *numbers;
        numbers->release = NULL;
        kept[i].release(&kept[i]);
        const uint64_t *row = arrow_values(&mine, rows);
        for (int64_t k = 0; row != NULL && k < rows; k++) {
            CHECK(row[k] < N && !seen[row[k]] && row[k] >= next[which]);
            seen[row[k]] = 1u;
            next[which] = row[k] + 1u;
        }
        CHECK(row != NULL);
        mine.release(&mine);
    }
    CHECK(memchr(seen, 0, N) == NULL);
    free(seen);

    /* Given up in the middle: nobody else can give the rows that are missing, so the other stream mustn't end as if all was well.
     * At a stream's end nothing is missing. */
    for (int all = 0; all < 2; all++) {
        CHECK(gpstiles_scan_open(plain, NULL, &a, NULL, NULL) == GPSTILES_OK && gpstiles_scan_fork(a, &b, NULL) == GPSTILES_OK);
        CHECK(gpstiles_scan_to_arrow(a, 1u, all ? 1u << 24 : 1000u, &s, NULL) == GPSTILES_OK);
        CHECK(gpstiles_scan_to_arrow(b, 1u, 1000u, &t, NULL) == GPSTILES_OK);
        CHECK(s.get_next(&s, &batch) == 0 && batch.length == (all ? N : 1000));
        batch.release(&batch);
        s.release(&s);
        const int rc = t.get_next(&t, &batch);
        CHECK(batch.release == NULL && (all ? rc == 0 : rc == ECANCELED && strstr(t.get_last_error(&t), "cancelled") != NULL));
        t.release(&t);
    }

    /* Cancelled by another handle. Then wrong calls: the handle stays the caller's. */
    CHECK(gpstiles_scan_open(plain, NULL, &a, NULL, NULL) == GPSTILES_OK && gpstiles_scan_fork(a, &b, NULL) == GPSTILES_OK);
    static const struct {
        uint32_t columns, rows;
        int code;
        const char *says;
    } wrong[] = {{0u, 0u, GPSTILES_ERR_ARGUMENT, "no columns"},
                 {GPSTILES_COLUMN_VALUES << 8, 0u, GPSTILES_ERR_UNSUPPORTED, "columns"},
                 {GPSTILES_COLUMN_VALUES, 0u, GPSTILES_ERR_NO_VALUES, "values"},
                 {GPSTILES_COLUMN_VALUES << 7 | 1u, 0u, GPSTILES_ERR_NO_VALUES, "values"},
                 {1u, (1u << 24) + 1u, GPSTILES_ERR_ARGUMENT, "rows_per_batch"},
                 {5u, 0u, GPSTILES_ERR_NO_TIME, "times"}};
    for (size_t i = 0u; i < sizeof wrong / sizeof wrong[0]; i++) {
        s.release = (void (*)(struct ArrowArrayStream *))abort_stream;
        CHECK(gpstiles_scan_to_arrow(a, wrong[i].columns, wrong[i].rows, &s, &e) == wrong[i].code && e.code == wrong[i].code &&
              strstr(e.message, wrong[i].says) != NULL && s.release == NULL);
    }
    CHECK(gpstiles_scan_to_arrow(NULL, 1u, 0u, &s, &e) == GPSTILES_ERR_ARGUMENT && strcmp(e.message, "no scan") == 0);
    CHECK(gpstiles_scan_to_arrow(a, 1u, 0u, NULL, &e) == GPSTILES_ERR_ARGUMENT && strcmp(e.message, "out is NULL") == 0);
    CHECK(gpstiles_scan_to_arrow(a, 3u, 100u, &s, NULL) == GPSTILES_OK && s.get_next(&s, &batch) == 0 && batch.length == 100);
    batch.release(&batch);
    gpstiles_scan_cancel(b);
    for (int i = 0; i < 2; i++) {
        batch.release = (void (*)(struct ArrowArray *))abort_stream;
        CHECK(s.get_next(&s, &batch) == ECANCELED && batch.release == NULL && strstr(s.get_last_error(&s), "cancelled") != NULL);
    }
    s.release(&s);
    gpstiles_scan_close(b);
    gpstiles_close(plain);
    end_world(&w);
}

/* A part of a batch that somebody else releases, in a thread of its own. */
struct handed {
    struct ArrowArray part;
    const double *lon; /* what it must be equal to */
    pthread_t thread;
    int right;
};

static void lib_streams_rows_to_arrow(void)
{
    streams_rows_to_arrow(STEPS);
    streams_rows_to_arrow(SECONDS);
    streams_rows_to_arrow(MIXED);
}

static void *read_and_release(void *arg)
{
    struct handed *h = arg;
    const double *x = h->part.buffers[1];
    h->right = 1;
    for (int64_t i = 0; i < h->part.length; i++)
        h->right &= x[i] == h->lon[i];
    h->part.release(&h->part);
    return NULL;
}

/* What the specification allows a program to do with the structs: move them, take columns out of batches and coordinates out of
 * points, and release each part whenever and in whatever thread it likes. */
static void lib_leaves_arrow_batches_to_others(void)
{
    struct world w;
    CHECK(make_world(&w) == 0);
    sort_rows(&w, 1);
    gpstiles_dataset *ds;
    gpstiles_scan *scan;
    CHECK(gpstiles_open(w.many, NULL, &ds, NULL) == GPSTILES_OK);

    /* The points of a box in a time window, in order from batch to batch. */
    for (int round = 0; round < 12; round++) {
        struct question q;
        uint64_t most;
        ask(&q, &w, round % 3 == 0 ? GPSTILES_WHERE_TIME : round % 3 == 1 ? GPSTILES_WHERE_BBOX | GPSTILES_WHERE_TIME
                                                                          : GPSTILES_WHERE_POLYGON);
        struct ArrowArrayStream s;
        CHECK(gpstiles_scan_open(ds, &q.where, &scan, &most, NULL) == GPSTILES_OK);
        CHECK(gpstiles_scan_to_arrow(scan, GPSTILES_COLUMN_LON | GPSTILES_COLUMN_X | GPSTILES_COLUMN_ROW, 700u, &s, NULL) == 0);
        struct ArrowArray a;
        uint32_t at = 0u; /* the next row of the world that hasn't been looked at */
        int more = 1;
        while (s.get_next(&s, &a) == 0 && a.release != NULL) {
            const double *lon = arrow_values(a.children[0], a.length);
            const uint32_t *x = arrow_values(a.children[1], a.length);
            const uint64_t *row = arrow_values(a.children[2], a.length);
            CHECK(more && lon != NULL && x != NULL && row != NULL && a.length <= 700);
            more = a.length == 700; /* only the last batch is shorter */
            for (int64_t i = 0; i < a.length; i++, at++) {
                for (; at < N && !wanted(&q, &w.row[at]); at++) {
                }
                CHECK(at < N && row[i] == at && x[i] == w.row[at].x && lon[i] == middle_lon(x[i]));
            }
            a.release(&a);
        }
        for (; at < N && !wanted(&q, &w.row[at]); at++) {
        }
        CHECK(at == N && s.get_last_error(&s) == NULL);
        s.release(&s);
    }

    /* Everything is moved, and where it was is written over. Two schemas of one stream know nothing of each other. */
    struct ArrowArrayStream old, s;
    struct ArrowSchema first, schema[2];
    CHECK(gpstiles_scan_open(ds, NULL, &scan, NULL, NULL) == GPSTILES_OK && gpstiles_scan_to_arrow(scan, 127u, N, &old, NULL) == 0);
    s = old;
    memset(&old, 0xA5, sizeof old);
    CHECK(s.get_schema(&s, &first) == 0 && s.get_schema(&s, &schema[1]) == 0);
    schema[0] = first;
    memset(&first, 0xA5, sizeof first);
    CHECK(schema_is_right(&schema[0], 127u, "60"));
    schema[0].release(&schema[0]);
    CHECK(schema_is_right(&schema[1], 127u, "60"));
    struct ArrowArray moved, a;
    CHECK(s.get_next(&s, &moved) == 0);
    a = moved;
    memset(&moved, 0xA5, sizeof moved);
    s.release(&s);
    gpstiles_close(ds);
    CHECK(batch_is_right(&a, 127u, &w, 0u, N));

    /* lon, and x of the points, are taken out. Then three threads release at once: those two, and the batch with the rest. */
    double *lon = malloc(N * sizeof *lon);
    CHECK(lon != NULL);
    for (uint32_t i = 0u; i < N; i++)
        lon[i] = middle_lon(w.row[i].x);
    struct handed h[2] = {{.part = *a.children[0], .lon = lon}, {.part = *a.children[6]->children[0], .lon = lon}};
    a.children[0]->release = NULL;
    a.children[6]->children[0]->release = NULL;
    struct ArrowSchema x = *schema[1].children[6]->children[0]; /* the same with the schema */
    schema[1].children[6]->children[0]->release = NULL;
    int started[2], joined = 0;
    for (int i = 0; i < 2; i++)
        started[i] = pthread_create(&h[i].thread, NULL, read_and_release, &h[i]) == 0;
    a.release(&a);
    schema[1].release(&schema[1]);
    for (int i = 0; i < 2; i++) /* first of all: they use what is this function's */
        joined += started[i] && pthread_join(h[i].thread, NULL) == 0;
    CHECK(joined == 2 && h[0].right && h[1].right && h[0].part.release == NULL && h[1].part.release == NULL);
    CHECK(a.release == NULL && schema[1].release == NULL && strcmp(x.name, "x") == 0 && strcmp(x.format, "g") == 0);
    x.release(&x);
    free(lon);

    /* Another file, another time step. */
    char path[128];
    snprintf(path, sizeof path, "%s/hours.gpt2", w.dir);
    const struct pt_rec two[] = {{5u, BEGIN}, {7u, BEGIN + 86400}};
    CHECK(build_epoch_gpt2_file(path, two, 2u, 0, 0, 3600u, 0, 0, 4096u) == 0 && gpstiles_open(path, NULL, &ds, NULL) == GPSTILES_OK);
    CHECK(gpstiles_scan_open(ds, NULL, &scan, NULL, NULL) == GPSTILES_OK && gpstiles_scan_to_arrow(scan, 127u, 0u, &s, NULL) == 0);
    CHECK(s.get_schema(&s, &first) == 0 && schema_is_right(&first, 127u, "3600") && s.get_next(&s, &a) == 0 && a.length == 2);
    const int64_t *t = a.children[2]->buffers[1];
    CHECK(t[1] - t[0] == 86400 && t[0] <= BEGIN && t[0] > BEGIN - 3600);
    first.release(&first);
    a.release(&a);
    s.release(&s);
    gpstiles_close(ds);
    end_world(&w);
}

/* Only the columns that somebody wants are read: a file with a damaged block of places still gives all numbers and times. */
static void reads_only_the_columns_asked_for(int seconds)
{
    struct world w;
    CHECK(make_world_of(&w, seconds) == 0);
    sort_rows(&w, 0);
    gpstiles_dataset *ds;
    CHECK(patch_file(w.one, 700, 0x10u) == 0 && gpstiles_open(w.one, NULL, &ds, NULL) == GPSTILES_OK);
    for (uint32_t c = 0u; c < 7u; c++) {
        const int places = c != 2u && c != 5u; /* all but time and row */
        gpstiles_scan *scan;
        struct ArrowArrayStream s;
        struct ArrowArray a;
        CHECK(gpstiles_scan_open(ds, NULL, &scan, NULL, NULL) == GPSTILES_OK && gpstiles_scan_to_arrow(scan, 1u << c, N, &s, NULL) == 0);
        const int rc = s.get_next(&s, &a);
        CHECK(places ? rc == EIO && a.release == NULL && strstr(s.get_last_error(&s), "damaged") != NULL
                     : rc == 0 && batch_is_right(&a, 1u << c, &w, 0u, N));
        CHECK(!places || (s.get_next(&s, &a) == EIO && a.release == NULL));
        if (a.release != NULL)
            a.release(&a);
        s.release(&s);
    }
    gpstiles_close(ds);

    /* The same with a damaged block of the time index, or of the points' seconds: only who wants times gets an error. */
    CHECK(patch_file(w.one, 700, 0x10u) == 0 && patch_file(w.one, seconds ? seconds_spot(w.one) : time_spot(w.one), 0x10u) == 0);
    CHECK(gpstiles_open(w.one, NULL, &ds, NULL) == GPSTILES_OK);
    for (uint32_t columns = 1u; columns < 128u; columns++) {
        const int times = (columns >> 2u & 1u) != 0u;
        gpstiles_scan *scan;
        struct ArrowArrayStream s;
        struct ArrowArray a;
        CHECK(gpstiles_scan_open(ds, NULL, &scan, NULL, NULL) == GPSTILES_OK && gpstiles_scan_to_arrow(scan, columns, N, &s, NULL) == 0);
        const int rc = s.get_next(&s, &a);
        CHECK(times ? rc == EIO && a.release == NULL : rc == 0 && batch_is_right(&a, columns, &w, 0u, N));
        if (a.release != NULL)
            a.release(&a);
        s.release(&s);
    }
    gpstiles_close(ds);

    /* With all blocks of the seconds damaged: a window of whole minutes needs none of them, unless the times are asked for. One that cuts a minute does. */
    off_t begin = seconds ? seconds_spot(w.one) : 0;
    for (off_t at = begin + 4096; seconds && at < begin + N / 5000 * 4096; at += 4096)
        CHECK(patch_file(w.one, at, 0x10u) == 0);
    CHECK(gpstiles_open(w.one, NULL, &ds, NULL) == GPSTILES_OK);
    int64_t first = INT64_MAX;
    for (uint32_t i = 0u; i < N; i++)
        first = w.row[i].t < first ? w.row[i].t : first;
    const int64_t begins = first + 40 * STEP, ends = begins + 9000 * STEP - 1;
    int64_t later = ends, earlier = begins; /* the first and the last point in this window that are in the middle of their minutes */
    for (uint32_t i = 0u; i < N; i++) {
        const int64_t t = w.row[i].t, within = (t - first) % STEP;
        if (t >= begins && t <= ends && within != 0 && within != STEP - 1) {
            later = t < later ? t : later;
            earlier = t > earlier ? t : earlier;
        }
    }
    for (int kind = 0; seconds && kind < 12; kind++) {
        const int cut = kind % 3, times = kind % 2, places = kind / 6; /* no cut, one at the beginning, one at the end */
        const gpstiles_where q = {.struct_size = sizeof q, .use = GPSTILES_WHERE_TIME, .t0 = cut == 1 ? later : begins, .t1 = cut == 2 ? earlier : ends};
        const int refused = times || cut != 0;
        static uint32_t x[N];
        static int64_t t[N];
        gpstiles_scan *scan;
        gpstiles_batch b = {.struct_size = sizeof b, .capacity = N, .x = places ? x : NULL, .time = times ? t : NULL};
        uint64_t want = 0u, got = 0u;
        for (uint32_t i = 0u; i < N; i++)
            want += w.row[i].t >= q.t0 && w.row[i].t <= q.t1;
        int rc = gpstiles_scan_open(ds, &q, &scan, NULL, NULL);
        while (rc == GPSTILES_OK && (rc = gpstiles_scan_next(scan, &b, NULL)) == GPSTILES_OK)
            got += b.rows;
        gpstiles_scan_close(scan);
        CHECK(refused ? rc == GPSTILES_ERR_CORRUPT : rc == GPSTILES_DONE && got == want && want > N / 10u);
    }
    gpstiles_close(ds);
    end_world(&w);
}

static void lib_reads_only_the_columns_asked_for(void)
{
    reads_only_the_columns_asked_for(STEPS);
    reads_only_the_columns_asked_for(SECONDS);
}

/* ---- Threads ---- */

/* Threads that read one scan, each through an Arrow stream of its own. */
struct streamer {
    struct ArrowArrayStream in;
    uint32_t columns;
    const struct world *w;
    _Atomic uint32_t *seen; /* how often each row came */
    pthread_t thread;
    int right;
};

static void *stream_main(void *arg)
{
    struct streamer *m = arg;
    struct ArrowArray a;
    uint64_t next = 0u;
    int rc;
    m->right = 1;
    while ((rc = m->in.get_next(&m->in, &a)) == 0 && a.release != NULL) {
        const void *v[6] = {NULL};
        int64_t n = 0;
        for (uint32_t c = 0u; c < 6u; c++)
            v[c] = (m->columns >> c & 1u) != 0u ? arrow_values(a.children[n++], a.length) : NULL;
        const uint64_t *row = v[5];
        for (int64_t i = 0; i < a.length && m->right; i++) {
            const struct row *want = &m->w->row[row[i] < N ? row[i] : 0u];
            m->right = row[i] >= next && row[i] < N && (v[0] == NULL || ((const double *)v[0])[i] == middle_lon(want->x)) &&
                       (v[1] == NULL || ((const double *)v[1])[i] == middle_lat(want->y)) &&
                       (v[2] == NULL || ((const int64_t *)v[2])[i] == want->t) &&
                       (v[3] == NULL || ((const uint32_t *)v[3])[i] == want->x) &&
                       (v[4] == NULL || ((const uint32_t *)v[4])[i] == want->y);
            next = row[i] + 1u;
            if (m->right)
                atomic_fetch_add(&m->seen[row[i]], 1u);
        }
        a.release(&a);
    }
    m->right &= rc == 0;
    return NULL;
}

static void streams_to_many_threads(int kind)
{
    enum { STREAMS = 4 };
    struct world w;
    CHECK(make_world_of(&w, kind) == 0);
    sort_rows(&w, 1);
    gpstiles_dataset *ds;
    CHECK(gpstiles_open(w.many, NULL, &ds, NULL) == GPSTILES_OK);
    _Atomic uint32_t *seen = calloc(N, sizeof *seen);
    CHECK(seen != NULL);
    for (int round = 0; round < 40; round++) {
        struct streamer m[STREAMS];
        gpstiles_scan *scan[STREAMS] = {NULL};
        int ok = gpstiles_scan_open(ds, NULL, &scan[0], NULL, NULL) == GPSTILES_OK, started = 0;
        for (int i = 1; ok && i < STREAMS; i++)
            ok = gpstiles_scan_fork(scan[0], &scan[i], NULL) == GPSTILES_OK;
        for (int i = 0; ok && i < STREAMS; i++) {
            m[i] = (struct streamer){.columns = i == 0 ? 63u : 32u | (uint32_t)below(32u), .w = &w, .seen = seen};
            /* Often much more than a stream gets: then its rows are moved to a smaller batch. */
            ok = gpstiles_scan_to_arrow(scan[i], m[i].columns, round % 2 == 0 ? 1u << 24 : 1u + (uint32_t)below(9000u), &m[i].in, NULL) == 0;
        }
        for (int i = 0; ok && i < STREAMS; i++, started++)
            ok = pthread_create(&m[i].thread, NULL, stream_main, &m[i]) == 0;
        for (int i = 0; i < started; i++)
            ok &= pthread_join(m[i].thread, NULL) == 0 && m[i].right;
        CHECK(ok);
        for (int i = 0; i < STREAMS; i++)
            m[i].in.release(&m[i].in);
        for (uint32_t i = 0u; i < N; i++)
            CHECK_EQ_U64((uint64_t)round + 1u, atomic_load(&seen[i]));
    }
    free(seen);
    gpstiles_close(ds);
    end_world(&w);
}

static void lib_streams_to_many_threads(void)
{
    streams_to_many_threads(STEPS);
    streams_to_many_threads(SECONDS);
}

#define THREADS 6

struct crew {
    struct world *w;
    gpstiles_dataset *one, *many;
    gpstiles_scan *scan;
    _Atomic uint64_t rows, times, wrong;
    _Atomic int next;
};

/* The next rows of a scan that all threads share, and the sum of their times. */
static int take_rows(struct crew *c, gpstiles_scan *mine, int64_t *time)
{
    gpstiles_batch b = {.struct_size = sizeof b, .capacity = 3000u, .time = time};
    const int rc = gpstiles_scan_next(mine, &b, NULL);
    for (uint32_t i = 0u; rc == GPSTILES_OK && i < b.rows; i++)
        atomic_fetch_add(&c->times, (uint64_t)time[i]);
    atomic_fetch_add(&c->rows, rc == GPSTILES_OK ? b.rows : 0u);
    return rc;
}

static void *crew_main(void *arg)
{
    struct crew *c = arg;
    const int me = atomic_fetch_add(&c->next, 1);
    static const int64_t edges[] = {BEGIN, BEGIN + PART, BEGIN + 2 * PART, BEGIN + 3 * PART};
    uint64_t *tile = malloc(65536u * sizeof *tile);
    int64_t *time = malloc(3000u * sizeof *time);
    gpstiles_scan *mine = NULL;
    int wrong = tile == NULL || time == NULL || gpstiles_scan_fork(c->scan, &mine, NULL) != GPSTILES_OK;
    for (int i = 0; !wrong && i < 12; i++) {
        gpstiles_dataset *ds = (i + me) % 2 == 0 ? c->one : c->many;
        const gpstiles_where q = {.struct_size = sizeof q,
                                  .use = GPSTILES_WHERE_TIME,
                                  .t0 = BEGIN + (i % 3) * PART,
                                  .t1 = BEGIN + (i % 3 + 1) * PART - 1};
        const double half = 0.5;
        uint64_t n = 0u, h[3] = {0u}, total = 0u, m = 0u, all = 0u;
        int64_t t = 0;
        wrong = gpstiles_count(ds, &q, &n, NULL) != 0 || gpstiles_time_histogram(ds, NULL, edges, 4u, h, NULL) != 0 ||
                gpstiles_tile_counts(ds, (uint32_t)i % 4u == 0u ? 0u : 1u, i % 4 == 0 ? 0u : 1u, 0u, NULL, tile, &total,
                                     NULL) != 0 ||
                gpstiles_time_quantiles(ds, &q, &half, 1u, &t, &m, NULL) != 0 || h[i % 3] != n || m != n ||
                h[0] + h[1] + h[2] != N || total != N || t < q.t0 || t > q.t1;
        for (uint32_t k = 0u; !wrong && k < 65536u; k++)
            all += tile[k];
        /* And a window that begins and ends in the middle of a minute. */
        const gpstiles_where cut = {.struct_size = sizeof cut, .use = GPSTILES_WHERE_TIME, .t0 = q.t0 + 600030, .t1 = q.t0 + 660089};
        uint64_t want = 0u;
        for (uint32_t k = 0u; k < N; k++)
            want += c->w->row[k].t >= cut.t0 && c->w->row[k].t <= cut.t1;
        wrong = wrong || gpstiles_count(ds, &cut, &n, NULL) != 0 || n != want || all != N || (i == 5 && me < 2 && gpstiles_verify(ds, NULL) != 0);
        wrong = wrong || take_rows(c, mine, time) < 0;
    }
    int rc = 0;
    while (!wrong && (rc = take_rows(c, mine, time)) == GPSTILES_OK) {
    }
    wrong |= rc != GPSTILES_DONE;
    gpstiles_scan_close(mine);
    atomic_fetch_add(&c->wrong, (uint64_t)wrong + (threadctx_peek() != NULL));
    free(time);
    free(tile);
    return NULL;
}

static void serves_many_threads(int kind)
{
    struct world w;
    CHECK(make_world_of(&w, kind) == 0);
    struct crew c = {.w = &w};
    gpstiles_cache *cache;
    CHECK(gpstiles_cache_create(1u << 20, &cache, NULL) == GPSTILES_OK); /* small: blocks go while others read them */
    const gpstiles_options o = {.struct_size = sizeof o, .cache = cache};
    CHECK(gpstiles_open(w.one, &o, &c.one, NULL) == GPSTILES_OK && gpstiles_open(w.rolled, &o, &c.many, NULL) == GPSTILES_OK);
    gpstiles_cache_release(cache);
    CHECK(gpstiles_scan_open(c.many, NULL, &c.scan, NULL, NULL) == GPSTILES_OK);
    pthread_t t[THREADS];
    for (int i = 0; i < THREADS; i++)
        CHECK(pthread_create(&t[i], NULL, crew_main, &c) == 0);
    for (int i = 0; i < THREADS; i++)
        CHECK(pthread_join(t[i], NULL) == 0);
    gpstiles_scan_close(c.scan);
    gpstiles_close(c.many);
    gpstiles_close(c.one);
    CHECK_EQ_U64(0u, atomic_load(&c.wrong));
    CHECK_EQ_U64(N, atomic_load(&c.rows));
    uint64_t times = 0u;
    for (uint32_t i = 0u; i < N; i++)
        times += (uint64_t)w.row[i].t;
    CHECK_EQ_U64(times, atomic_load(&c.times));
    end_world(&w);
}

static void lib_serves_many_threads(void)
{
    serves_many_threads(STEPS);
    serves_many_threads(SECONDS);
}

/* A handle is cancelled by another thread while it reads, again and again. */
static void *cancel_main(void *arg)
{
    gpstiles_scan_cancel(arg);
    return NULL;
}

static void cancels_from_another_thread(int kind)
{
    struct world w;
    CHECK(make_world_of(&w, kind) == 0);
    gpstiles_dataset *ds;
    CHECK(gpstiles_open(w.one, NULL, &ds, NULL) == GPSTILES_OK);
    static uint32_t x[64];
    static int64_t t[64];
    for (int i = 0; i < 30; i++) {
        gpstiles_scan *s;
        CHECK(gpstiles_scan_open(ds, NULL, &s, NULL, NULL) == GPSTILES_OK);
        pthread_t other;
        CHECK(pthread_create(&other, NULL, cancel_main, s) == 0);
        gpstiles_batch b = {.struct_size = sizeof b, .capacity = 64u, .x = x, .time = kind == SECONDS ? t : NULL};
        int rc;
        while ((rc = gpstiles_scan_next(s, &b, NULL)) == GPSTILES_OK) {
        }
        CHECK(pthread_join(other, NULL) == 0 && (rc == GPSTILES_ERR_CANCELLED || rc == GPSTILES_DONE));
        CHECK(gpstiles_scan_next(s, &b, NULL) == GPSTILES_ERR_CANCELLED);
        gpstiles_scan_close(s);
    }
    gpstiles_close(ds);
    end_world(&w);
}

static void lib_cancels_from_another_thread(void)
{
    cancels_from_another_thread(STEPS);
    cancels_from_another_thread(SECONDS);
}

/* Everything the library can do, on a thread with the 128 KiB of stack that the header promises to be enough. */
static void *small_stack_main(void *arg)
{
    const struct world *w = arg;
    static uint64_t counts[65536];
    static double lon[4096], lat[4096];
    static int64_t t[4096], edges[4097];
    const double corners[] = {10, 40, 60, 40, 60, 80, 35, 60, 10, 80};
    double share[256];
    for (int i = 0; i < 4097; i++)
        edges[i] = BEGIN + i * 900 + 7; /* within a minute */
    for (int i = 0; i < 256; i++)
        share[i] = i / 255.0;
    const char *path[] = {w->one, w->many, w->rolled};
    uint64_t n = 0u, total = 0u;
    int64_t at[256];
    int bad = 0;
    for (int i = 0; i < 3; i++) {
        gpstiles_dataset *ds = NULL;
        gpstiles_scan *s = NULL;
        gpstiles_info info = {.struct_size = sizeof info};
        const gpstiles_where q = {.struct_size = sizeof q,
                                  .use = GPSTILES_WHERE_POLYGON | GPSTILES_WHERE_TIME,
                                  .corners = corners,
                                  .corner_count = 5u,
                                  .t0 = BEGIN + 40000,
                                  .t1 = BEGIN + 2 * PART};
        const gpstiles_where when = {.struct_size = sizeof when, .use = GPSTILES_WHERE_TIME, .t0 = q.t0, .t1 = q.t1};
        bad |= gpstiles_open(path[i], NULL, &ds, NULL) != 0 || gpstiles_get_info(ds, &info, NULL) != 0 ||
               gpstiles_verify(ds, NULL) != 0 || gpstiles_count(ds, &q, &n, NULL) != 0 ||
               gpstiles_time_histogram(ds, &q, edges, 4097u, counts, NULL) != 0 ||
               gpstiles_time_quantiles(ds, &q, share, 256u, at, &n, NULL) != 0 ||
               gpstiles_tile_counts(ds, 0u, 0u, 0u, &when, counts, &total, NULL) != 0 ||
               gpstiles_tile_counts(ds, 2u, 2u, 1u, NULL, counts, &total, NULL) != 0 ||
               gpstiles_scan_open(ds, &q, &s, NULL, NULL) != 0;
        gpstiles_batch b = {.struct_size = sizeof b, .capacity = 4096u, .lon = lon, .lat = lat, .time = t};
        int rc = GPSTILES_DONE;
        while (!bad && (rc = gpstiles_scan_next(s, &b, NULL)) == GPSTILES_OK) {
        }
        bad |= rc != GPSTILES_DONE;
        gpstiles_scan_close(s);
        gpstiles_close(ds);
        bad |= threadctx_peek() != NULL;
    }
    return bad ? arg : NULL;
}

static void needs_little_stack(int kind)
{
    struct world w;
    CHECK(make_world_of(&w, kind) == 0);
    pthread_attr_t a;
    pthread_t t;
    void *bad = &w;
    CHECK(pthread_attr_init(&a) == 0 && pthread_attr_setstacksize(&a, SANITIZED ? 4u << 20 : 128u << 10) == 0);
    CHECK(pthread_create(&t, &a, small_stack_main, &w) == 0 && pthread_join(t, &bad) == 0 && bad == NULL);
    pthread_attr_destroy(&a);
    end_world(&w);
}

static void lib_needs_little_stack_and_leaves_nothing_behind(void)
{
    needs_little_stack(STEPS);
    needs_little_stack(SECONDS);
}

/* ---- Rows of a large piece ---- */

static int by_code_and_time(const void *a, const void *b)
{
    const struct pt_rec *p = a, *q = b;
    return p->code != q->code ? (p->code > q->code) - (p->code < q->code) : (p->ts > q->ts) - (p->ts < q->ts);
}

/* In files of many millions of points a piece of a scan has up to 262,144 rows; here the pieces of a smaller file are taken as one. */
static void lib_reads_the_rows_of_a_large_piece(void)
{
    enum { POINTS = 270000, HALF_AN_HOUR = 1800 };
    char dir[64] = "/tmp/gpstiles_lib_XXXXXX", path[96];
    struct pt_rec *pts = malloc(POINTS * sizeof *pts);
    uint16_t *when = malloc(2u * ROWS_PIECE * sizeof *when);
    struct rows_block *b = malloc(sizeof *b);
    CHECK(pts != NULL && when != NULL && b != NULL && mkdtemp(dir) != NULL);
    snprintf(path, sizeof path, "%s/large.gpt2", dir);
    for (uint32_t i = 0u; i < POINTS; i++)
        pts[i] = (struct pt_rec){geo_code(0x88000000u + (uint32_t)below(70000u), 0x55000000u + (uint32_t)below(3u)), ANCHOR + (int64_t)below(3000u * HALF_AN_HOUR)};
    CHECK(build_seconds_file(path, pts, POINTS, 0, 0, HALF_AN_HOUR) == 0);
    qsort(pts, POINTS, sizeof *pts, by_code_and_time);
    struct tilefile tf;
    CHECK(tilefile_open(path, &tf) == TILEFILE_OK);
    const int64_t origin = wm_get_params(tilefile_wm(&tf))->t_epoch;
    for (int round = 0; round < 2; round++) { /* all rows, and those in a window that leaves out half an hour's half at each end */
        const struct rows_where w = {.place = ROWS_ALL, .has_time = round, .t0 = origin + 900, .t1 = origin + 2999 * HALF_AN_HOUR + 899};
        struct rows_plan p;
        const char *why = NULL;
        CHECK(rows_find(&tf, NULL, &w, &p.set, &why) == AREA_OK && rows_make_plan(&p) == AREA_OK);
        size_t rows = 0u, end = 0u;
        while (end < p.chunks && rows + p.chunk[end].n <= ROWS_PIECE)
            rows += p.chunk[end++].n;
        CHECK(p.pieces > 5u && rows > ROWS_PIECE - FOR64_SUPER);
        memset(when, 0xaa, 2u * ROWS_PIECE * sizeof *when);
        CHECK(rows_times(&p, 0u, end, 1, when) == AREA_OK);
        uint64_t wrong = 0u, given = 0u, wanted = 0u;
        size_t row = 0u;
        for (size_t c = 0u; c < end; row += p.chunk[c++].n) {
            CHECK(rows_read(&p, c, when + row, 1, b) == AREA_OK);
            for (uint32_t i = 0u; i < p.chunk[c].n; i++) {
                const int64_t t = pts[p.chunk[c].at + i].ts;
                wanted += !w.has_time || (t >= w.t0 && t <= w.t1);
            }
            for (uint32_t i = 0u; i < b->n; i++) {
                const struct pt_rec *want = &pts[p.chunk[c].at + b->place[i]];
                wrong += b->key[i] != want->code || origin + (int64_t)b->bucket[i] * HALF_AN_HOUR + b->second[i] != want->ts ||
                         (w.has_time && (want->ts < w.t0 || want->ts > w.t1));
            }
            given += b->n;
        }
        CHECK_EQ_U64(0u, wrong);
        CHECK_EQ_U64(wanted, given);
        rows_plan_free(&p);
    }
    tilefile_close(&tf);
    free(b);
    free(when);
    free(pts);
    rm_tree_shallow(dir);
}

const struct check_case lib_cases[] = {
    {"lib_answers_like_a_count_of_the_points",
     "the library counting, sorting by time or listing other points than there are: at the edges of boxes, polygons, windows or histograms, between segments, with a rollup, with several handles or odd batch lengths (step 43)",
     lib_answers_like_a_count_of_the_points},
    {"lib_refuses_wrong_calls",
     "a wrong argument crashing the program, getting an answer to another question, writing into its results, or ending a scan; a newer program's wish ignored in silence (step 43)",
     lib_refuses_wrong_calls},
    {"lib_says_what_is_wrong_with_a_file",
     "a missing, foreign, old, newer or damaged file called something else, or a damaged block answered from (step 43)",
     lib_says_what_is_wrong_with_a_file},
    {"lib_opens_a_segment_alone",
     "a segment's slot, up to 65,536 steps earlier, given as the time of its first point (step 43)",
     lib_opens_a_segment_alone},
    {"lib_verify_notices_a_changed_file",
     "verify finding no fault with a file that is another one than was opened, or finding one where only the dates have changed (step 43)",
     lib_verify_notices_a_changed_file},
    {"lib_answers_right_or_refuses",
     "part of a polygon's points counted when the limit on its work is reached, or `effort` without an effect (step 43)",
     lib_answers_right_or_refuses},
    {"lib_limits_the_runs_of_a_box",
     "no limit at all, or a sound file called damaged, once the files before it have used up the limit exactly (step 43)",
     lib_limits_the_runs_of_a_box},
    {"lib_error_texts_are_text",
     "a program that takes an error text for UTF-8, as Python and Rust do, stumbling over a file name that isn't (step 43)",
     lib_error_texts_are_text},
    {"lib_cuts_names_between_characters",
     "an error text that isn't UTF-8, over which Python stumbles, because a long file name was cut in the middle of a letter (step 43)",
     lib_cuts_names_between_characters},
    {"lib_opens_only_what_is_new",
     "a program that keeps files open still answering from the old file, or from another one, or losing the one it has (step 44)",
     lib_opens_only_what_is_new},
    {"lib_describes_a_file_quickly",
     "a program that does without the fingerprint getting other numbers, or its own memory written over (step 44)",
     lib_describes_a_file_quickly},
    {"lib_ranks_like_duckdb",
     "the 0.55 quantile of 100 points being the 56th, because a double holds a little more than 0.55, or the 90 % quantile of ten points the tenth (step 43)",
     lib_ranks_like_duckdb},
    {"lib_ends_scans_as_promised",
     "rows missing without a word after a handle was closed or cancelled, or the files closed under a scan (step 43)",
     lib_ends_scans_as_promised},
    {"lib_streams_rows_to_arrow",
     "Arrow programs getting wrong values or types, columns under wrong names, a crash when a column outlives its batch or the stream, or a part of the rows for all (step 44)",
     lib_streams_rows_to_arrow},
    {"lib_leaves_arrow_batches_to_others",
     "a crash, a leak or wrong values when a program moves Arrow's structs, takes columns out or releases parts in several threads, a time step that is always 60, or rows of a window out of order (step 44)",
     lib_leaves_arrow_batches_to_others},
    {"lib_reads_only_the_columns_asked_for",
     "places read, and errors given, for programs that only want row numbers or times, or times for those that only want places (step 44)",
     lib_reads_only_the_columns_asked_for},
    {"lib_streams_to_many_threads",
     "threads with Arrow streams of one scan getting rows twice, out of order, or in the wrong columns after they were moved to a smaller batch (step 44)",
     lib_streams_to_many_threads},
    {"lib_serves_many_threads",
     "threads that share a dataset, a cache or a scan getting each other's answers, or rows twice (step 43)",
     lib_serves_many_threads},
    {"lib_cancels_from_another_thread",
     "a scan that doesn't stop, or a torn error text, when another thread cancels it (step 43)",
     lib_cancels_from_another_thread},
    {"lib_needs_little_stack_and_leaves_nothing_behind",
     "a stack overflow in a program's small worker threads, or memory left in them after dlclose() (step 43)",
     lib_needs_little_stack_and_leaves_nothing_behind},
    {"lib_reads_the_rows_of_a_large_piece",
     "rows of a scan of many millions of points getting another row's time, or being left out, because only the first rows of a piece were tried (step 49)",
     lib_reads_the_rows_of_a_large_piece},
};
const size_t lib_cases_count = sizeof lib_cases / sizeof lib_cases[0];
