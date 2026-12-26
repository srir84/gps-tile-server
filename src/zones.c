/* zones.c: counts the points in areas (zones.h).
 *
 * The points of a .gpt2 are sorted along a Z-order curve, so those of a square lie next to each other, and so do those of its four quarters.
 * walk() goes down these squares, each with the edges that touch it. A square without edges is inside a polygon or outside, with all its
 * points: most points are counted without being looked at. That leaves pieces of the file whose points are in the same zones. Their
 * times are read many at once from the time index, and go into one table for all threads: a number for each zone and step.
 *
 * Inside or outside: we follow a place that lies beside a square's north-west corner, d to the east and e to the south of it, where e is much
 * smaller than d, and d than 1. It is on no edge, and at no corner's height, because edges end at whole numbers. Each edge that it
 * crosses on its way along a row or a column changes inside to outside. A point on an edge is always in the zone. */
#define _POSIX_C_SOURCE 200809L
#include "zones.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include "area.h"
#include "geo.h"
#include "gpt2.h"
#include "parallel.h"
#include "radix.h"
#include "sys.h"
#include "tempfile.h"
#include "wm.h"
#include "ztable.h"

#define LEAF 64u   /* so few points in a square are looked at one by one */
#define LEVELS 33u /* of squares, from the whole world down to one place */
#ifndef ZONES_MOST_PIECES        /* the fault tests, with their small files, have small batches */
#define ZONES_MOST_PIECES 65536u /* in a batch */
#define ZONES_LEAST_POINTS WM_EXTRACT_LIMIT
#endif
#define MOST_IN_PIECES (UINT32_C(1) << 20) /* zones, added up over the pieces of a batch */
/* Bytes for a batch's points. Each batch reads much of the time index's last levels, however few points it has: so with little memory a few threads with
 * many points at once are faster than many with few. */
#define GOOD_BATCH (UINT64_C(64) << 20)
#define LEAST_BATCH (UINT64_C(8) << 20)
#define MOST_NUMBERS (UINT64_C(1) << 27)   /* zones times steps */

struct polygon {
    uint32_t zone;
    uint32_t first, edges; /* in zones.edge */
};

struct zones {
    struct zones_head head;
    const unsigned char *data;
    size_t size;
    struct area_xy *corner;  /* ring after ring, and after each ring its first corner again */
    uint32_t *edge;          /* edge i goes from corner[edge[i]] to the one after it */
    struct polygon *polygon; /* those of a zone lie next to each other */
};

/* ---- Reading a .gpzone ---- */

struct numbers {
    const unsigned char *p, *end;
    int bad;
};

static uint64_t next_number(struct numbers *n, uint64_t most)
{
    uint64_t v = 0u;
    n->bad = n->bad || gpt2_decode_leb128(&n->p, n->end, &v) != 0 || v > most;
    return n->bad ? 0u : v;
}

/* The next corner's place along one axis: a signed difference to `before`, twice its size, or for one below 0 twice its size less 1. */
static uint32_t next_place(struct numbers *n, uint32_t before)
{
    const uint64_t v = next_number(n, UINT64_C(1) << 33), at = v & 1u ? before - (v >> 1) - 1u : before + (v >> 1);
    n->bad = n->bad || at > UINT32_MAX;
    return (uint32_t)at;
}

static int read_shapes(struct zones *z)
{
    const struct zones_head *h = &z->head;
    struct numbers n = {z->data + ZONES_HEADER + h->names_bytes, z->data + z->size, 0};
    uint32_t polygons = 0u, rings = 0u, corners = 0u, at = 0u;
    struct area_xy c = {0u, 0u};
    for (uint32_t zone = 0u; zone < h->zones; zone++) {
        for (uint64_t p = next_number(&n, h->polygons - polygons); p > 0u; p--) {
            struct polygon *g = &z->polygon[polygons++];
            *g = (struct polygon){zone, corners, 0u};
            for (uint64_t r = next_number(&n, h->rings - rings); r > 0u; r--, rings++) {
                const uint32_t start = at;
                uint64_t left = next_number(&n, h->corners - corners);
                n.bad = n.bad || left < 3u;
                for (; left > 0u && !n.bad; left--) {
                    c.x = next_place(&n, c.x);
                    c.y = next_place(&n, c.y);
                    z->edge[corners++] = at;
                    z->corner[at++] = c;
                }
                z->corner[at++] = z->corner[start];
            }
            g->edges = corners - g->first;
        }
    }
    return n.bad || n.p != n.end || polygons != h->polygons || rings != h->rings || corners != h->corners ? -1 : 0;
}

/* What the zones take in memory, with their file: zones_read() allocates this, and their names for a moment. */
static uint64_t memory_of(const struct zones_head *h, size_t size)
{
    const uint64_t corners = h->corners;
    return size + (corners + h->rings) * sizeof(struct area_xy) + corners * sizeof(uint32_t) + h->polygons * (uint64_t)sizeof(struct polygon);
}

struct zones *zones_read(const unsigned char *data, size_t size, uint64_t mem, const char **why)
{
    struct zones *z = sys_calloc(1u, sizeof *z);
    struct zone_label *names = NULL;
    *why = "out of memory";
    if (z == NULL)
        return NULL;
    z->data = data;
    z->size = size;
    const struct zones_head *h = &z->head;
    /* a number for each zone, polygon and ring, and two for each corner */
    if (zones_read_head(data, size, &z->head) != 0 ||
        (uint64_t)h->zones + h->polygons + h->rings + UINT64_C(2) * h->corners > h->shapes_bytes) {
        *why = "not a zones file (.gpzone) that this program can read";
        goto failed;
    }
    if (memory_of(h, size) > mem) {
        *why = "these zones need more memory: a larger --mem";
        goto failed;
    }
    z->corner = sys_malloc(((size_t)h->corners + h->rings + 1u) * sizeof *z->corner);
    z->edge = sys_malloc(((size_t)h->corners + 1u) * sizeof *z->edge);
    z->polygon = sys_malloc(((size_t)h->polygons + 1u) * sizeof *z->polygon);
    names = sys_malloc(h->zones * sizeof *names);
    if (z->corner == NULL || z->edge == NULL || z->polygon == NULL || names == NULL)
        goto failed;
    const unsigned char *shapes = data + ZONES_HEADER + h->names_bytes;
    if ((uint32_t)crc32(0u, shapes, h->shapes_bytes) != h->shapes_crc || zones_read_names(data + ZONES_HEADER, h, names) != 0 ||
        read_shapes(z) != 0) {
        *why = "a broken zones file";
        goto failed;
    }
    free(names);
    return z;
failed:
    free(names);
    zones_free(z);
    return NULL;
}

void zones_free(struct zones *z)
{
    if (z == NULL)
        return;
    free(z->corner);
    free(z->edge);
    free(z->polygon);
    free(z);
}

/* ---- An edge from a to b ---- */

/* Does it cross the row of our place beside (x, y) to the east of it? For an edge that crosses that row. */
static int east_of(struct area_xy a, struct area_xy b, uint32_t x, uint32_t y)
{
    const int side = area_orient(a, b, (struct area_xy){x, y});
    return b.y > a.y ? side > 0 : side < 0;
}

/* Does the place cross it on its way from beside (x0, y) to beside (x1, y)? */
static int crossed_along(struct area_xy a, struct area_xy b, uint32_t y, uint32_t x0, uint32_t x1)
{
    if ((a.y > y) == (b.y > y) || (a.x < x0 && b.x < x0) || (a.x > x1 && b.x > x1))
        return 0;
    return east_of(a, b, x0, y) != east_of(a, b, x1, y);
}

/* Is it to the south of our place beside (x, y), where it crosses its column? Through (x, y) itself it is if it goes south to the east, as d is
 * larger than e. */
static int south_of(struct area_xy a, struct area_xy b, uint32_t x, uint32_t y)
{
    const int side = area_orient(a, b, (struct area_xy){x, y});
    if (side == 0)
        return a.y != b.y && (b.y > a.y) == (b.x > a.x);
    return b.x > a.x ? side < 0 : side > 0;
}

/* ... from beside (x, y0) to beside (x, y1)? */
static int crossed_down(struct area_xy a, struct area_xy b, uint32_t x, uint32_t y0, uint32_t y1)
{
    if ((a.x > x) == (b.x > x) || (a.y < y0 && b.y < y0) || (a.y > y1 && b.y > y1))
        return 0;
    return south_of(a, b, x, y0) != south_of(a, b, x, y1);
}

/* Does it have a place in common with the square from `at` to `at` + `size`? Not if all four corners are on one side of it. */
static int touches(struct area_xy a, struct area_xy b, struct area_xy at, uint32_t size)
{
    const uint32_t x1 = at.x + size, y1 = at.y + size;
    if ((a.x < at.x && b.x < at.x) || (a.x > x1 && b.x > x1) || (a.y < at.y && b.y < at.y) || (a.y > y1 && b.y > y1))
        return 0;
    const int side = area_orient(a, b, at);
    return side == 0 || area_orient(a, b, (struct area_xy){x1, at.y}) != side || area_orient(a, b, (struct area_xy){at.x, y1}) != side ||
           area_orient(a, b, (struct area_xy){x1, y1}) != side;
}

/* ---- The walk ---- */

/* A polygon in a square: how many of its edges touch it, and whether the place beside the square's corner is inside. */
struct part {
    uint32_t polygon, edges; /* the first ones of the polygon's edges in worker.edge */
    int in;
};

struct square {
    unsigned level;     /* its sides are 2^(32 - level) */
    struct area_xy at;  /* its north-west corner */
    uint64_t code;      /* of that */
    uint64_t lo, hi;    /* its points in the file */
    size_t part, parts; /* in worker.part */
    uint32_t zones;     /* all of it is in worker.zone[0..zones); none of these has a part */
};

struct worker {
    struct count *c;
    struct gpt2_cursor *keys;
    struct wm_cursor *times;
    uint32_t *edge;    /* as zones.edge, but those that touch the square, and the quarter of it, and so on, come first */
    struct part *part; /* of all squares on the way down, one behind the other */
    uint32_t *zone;
    /* Pieces of the file whose points are in the same zones: iv[i] in set[first[i]..first[i + 1]). */
    struct wm_interval *iv;
    size_t *first;
    size_t pieces;
    uint32_t *set;
    uint16_t *bucket; /* of each point in them */
    uint64_t *in_any; /* points in any zone at each step, and behind these: in several */
};

struct count {
    const struct zones *z;
    const struct tilefile *tf;
    struct part *root;     /* each polygon in the whole world */
    _Atomic uint64_t next; /* the first point that no thread has taken */
    uint64_t batch;        /* so many they take at once */
    size_t steps;                  /* a row of the table; 1 for points without times */
    size_t shift;                  /* a point in the file's bucket b belongs to step b + shift */
    uint32_t bucket_lo, bucket_hi; /* the first and the last one with a point */
    _Atomic uint64_t *table;       /* zone after zone */
    struct worker worker[RADIX_MAX_THREADS];
    atomic_int failed;
    char *err;
    size_t err_size;
};

static void fail(struct count *c, const char *format, ...)
{
    if (atomic_exchange(&c->failed, 1) != 0)
        return;
    va_list args;
    va_start(args, format);
    vsnprintf(c->err, c->err_size, format, args);
    va_end(args);
}

/* `keys` or `times` met an error; with neither, what they read doesn't fit together. */
static void fail_reading(struct count *c, const struct gpt2_cursor *keys, const struct wm_cursor *times)
{
    const enum gpt2_err_code k = keys != NULL ? gpt2_cursor_error(keys)->code : GPT2_OK;
    const enum wm_err t = times != NULL ? wm_cursor_error(times) : WM_OK;
    fail(c, k == GPT2_E_IO || t == WM_E_IO         ? "the data can't be read"
            : k == GPT2_E_NOMEM || t == WM_E_NOMEM ? "out of memory"
                                                   : "the data is damaged: gpstiles verify says where");
}

/* Adds the pieces' points to the table. */
static void count_pieces(struct worker *w)
{
    struct count *c = w->c;
    const size_t steps = c->steps, shift = c->shift, pieces = w->pieces;
    const int timed = w->times != NULL;
    w->pieces = 0u; /* also after a failure: the walk goes on for a while */
    if (timed && wm_extract_many(w->times, w->iv, pieces, c->bucket_lo, c->bucket_hi, 1, w->bucket) != 0) {
        fail_reading(c, NULL, w->times);
        return;
    }
    const uint16_t *bucket = w->bucket;
    for (size_t i = 0u; i < pieces; i++) {
        const uint64_t points = w->iv[i].b - w->iv[i].a;
        const uint32_t *set = w->set + w->first[i];
        const size_t zones = w->first[i + 1u] - w->first[i];
        uint64_t *any = w->in_any, *several = zones > 1u ? any + steps : NULL;
        if (!timed) {
            any[0] += points;
            if (several != NULL)
                several[0] += points;
        }
        for (uint64_t p = 0u; timed && p < points; p++) {
            if (bucket[p] < c->bucket_lo || bucket[p] > c->bucket_hi) { /* opening the file has made sure of it, but it would be a write anywhere */
                fail_reading(c, NULL, NULL);
                return;
            }
            any[bucket[p] + shift]++;
            if (several != NULL)
                several[bucket[p] + shift]++;
        }
        for (size_t k = 0u; k < zones; k++) {
            _Atomic uint64_t *row = c->table + set[k] * steps;
            if (!timed)
                atomic_fetch_add_explicit(&row[0], points, memory_order_relaxed);
            for (uint64_t p = 0u; timed && p < points; p++)
                atomic_fetch_add_explicit(&row[bucket[p] + shift], 1u, memory_order_relaxed);
        }
        bucket = timed ? bucket + points : NULL;
    }
}

/* The points from lo to hi are in the first n of worker.zone, and in no other zones. */
static void note(struct worker *w, uint64_t lo, uint64_t hi, uint32_t n)
{
    if (n == 0u)
        return;
    if (w->pieces > 0u) {
        const size_t last = w->pieces - 1u;
        if (w->iv[last].b == lo && w->first[last + 1u] - w->first[last] == n && memcmp(w->set + w->first[last], w->zone, n * sizeof *w->zone) == 0) {
            w->iv[last].b = hi;
            return;
        }
    }
    if (w->pieces == ZONES_MOST_PIECES || w->first[w->pieces] + n > MOST_IN_PIECES)
        count_pieces(w);
    const size_t at = w->first[w->pieces];
    memcpy(w->set + at, w->zone, n * sizeof *w->zone);
    w->iv[w->pieces++] = (struct wm_interval){lo, hi};
    w->first[w->pieces] = at + n;
}

/* The points from lo to hi all lie at `code`, a place in the square. */
static void look(struct worker *w, const struct square *q, uint64_t code, uint64_t lo, uint64_t hi)
{
    const struct zones *z = w->c->z;
    struct area_xy at;
    uint32_t n = q->zones;
    geo_split(code, &at.x, &at.y);
    for (size_t i = 0u; i < q->parts; i++) {
        const struct part *p = &w->part[q->part + i];
        const struct polygon *g = &z->polygon[p->polygon];
        if (n > q->zones && w->zone[n - 1u] == g->zone)
            continue; /* it is in another polygon of this zone */
        int in = p->in, on = 0;
        for (uint32_t j = 0u; j < p->edges && !on; j++) {
            const struct area_xy *e = &z->corner[w->edge[g->first + j]];
            in ^= crossed_down(e[0], e[1], q->at.x, q->at.y, at.y) ^ crossed_along(e[0], e[1], at.y, q->at.x, at.x);
            on = touches(e[0], e[1], at, 0u);
        }
        if (in || on)
            w->zone[n++] = g->zone;
    }
    note(w, lo, hi, n);
}

struct leaf {
    struct worker *w;
    const struct square *q;
    uint64_t at;
};

static int look_at_keys(const uint64_t *keys, size_t n, void *ctx)
{
    struct leaf *l = ctx;
    for (size_t i = 0u, end; i < n; i = end) {
        for (end = i + 1u; end < n && keys[end] == keys[i]; end++)
            ;
        look(l->w, l->q, keys[i], l->at, l->at + (end - i));
        l->at += end - i;
    }
    return 0;
}

/* Finds what the quarter `c` of the square `q` has of its polygons. */
static void take_over(struct worker *w, const struct square *q, struct square *c)
{
    const struct zones *z = w->c->z;
    const uint32_t size = (uint32_t)((UINT64_C(1) << (32u - c->level)) - 1u);
    for (size_t i = 0u; i < q->parts; i++) {
        const struct part from = w->part[q->part + i];
        const uint32_t zone = z->polygon[from.polygon].zone;
        if (c->zones > q->zones && w->zone[c->zones - 1u] == zone)
            continue; /* all of the quarter is in another polygon of this zone */
        struct part to = {from.polygon, 0u, from.in};
        uint32_t *edge = w->edge + z->polygon[from.polygon].first;
        for (uint32_t j = 0u; j < from.edges; j++) {
            const uint32_t id = edge[j];
            const struct area_xy *e = &z->corner[id];
            to.in ^= crossed_along(e[0], e[1], q->at.y, q->at.x, c->at.x) ^ crossed_down(e[0], e[1], c->at.x, q->at.y, c->at.y);
            if (touches(e[0], e[1], c->at, size)) { /* to the front: the square keeps its edges, only in another order */
                edge[j] = edge[to.edges];
                edge[to.edges++] = id;
            }
        }
        if (to.edges > 0u) {
            w->part[c->part + c->parts++] = to;
        } else if (to.in) {
            while (c->parts > 0u && z->polygon[w->part[c->part + c->parts - 1u].polygon].zone == zone)
                c->parts--;
            w->zone[c->zones++] = zone;
        }
    }
}

static void walk(struct worker *w, const struct square *q)
{
    if (q->parts == 0u) {
        note(w, q->lo, q->hi, q->zones);
        return;
    }
    if (q->level == 32u) {
        look(w, q, q->code, q->lo, q->hi);
        return;
    }
    int failed = 0;
    if (q->hi - q->lo <= LEAF) {
        struct leaf leaf = {w, q, q->lo};
        failed = gpt2_scan(w->keys, q->lo, q->hi, look_at_keys, &leaf) != 0;
    } else {
        const uint32_t half = UINT32_C(1) << (31u - q->level);
        uint64_t lo = q->lo;
        for (uint32_t k = 0u; k < 4u && !failed && atomic_load_explicit(&w->c->failed, memory_order_relaxed) == 0; k++) {
            struct square c = {.level = q->level + 1u, .at = {q->at.x + (k & 1u) * half, q->at.y + (k >> 1) * half},
                               .code = q->code + ((uint64_t)k << (62u - 2u * q->level)), .lo = lo, .hi = q->hi, .part = q->part + q->parts,
                               .zones = q->zones};
            if (k < 3u)
                failed = gpt2_lower_bound(w->keys, lo, q->hi, c.code + (UINT64_C(1) << (62u - 2u * q->level)), &c.hi, NULL) != 0;
            if (failed || c.lo == c.hi)
                continue;
            lo = c.hi;
            take_over(w, q, &c);
            walk(w, &c);
        }
    }
    if (failed)
        fail_reading(w->c, w->keys, NULL);
}

/* ---- Counting ---- */

static int start_worker(struct worker *w)
{
    const struct count *c = w->c;
    const struct zones_head *h = &c->z->head;
    w->edge = sys_malloc(((size_t)h->corners + 1u) * sizeof *w->edge);
    w->part = sys_malloc(((size_t)h->polygons + 1u) * LEVELS * sizeof *w->part); /* a quarter has no more polygons than the square */
    w->keys = gpt2_cursor_new(c->tf->v2);
    w->zone = sys_malloc(h->zones * sizeof *w->zone);
    w->iv = sys_malloc(ZONES_MOST_PIECES * sizeof *w->iv);
    w->first = sys_calloc(ZONES_MOST_PIECES + 1u, sizeof *w->first);
    w->set = sys_malloc(MOST_IN_PIECES * sizeof *w->set);
    w->in_any = sys_calloc(2u * c->steps, sizeof *w->in_any);
    if (tilefile_has_time(c->tf)) {
        w->times = wm_cursor_new(tilefile_wm(c->tf));
        w->bucket = sys_malloc(c->batch * sizeof *w->bucket);
    }
    if (w->edge == NULL || w->part == NULL || w->keys == NULL || w->zone == NULL || w->iv == NULL || w->first == NULL || w->set == NULL ||
        w->in_any == NULL || (tilefile_has_time(c->tf) && (w->times == NULL || w->bucket == NULL))) {
        fail(w->c, "out of memory");
        return -1;
    }
    memcpy(w->edge, c->z->edge, h->corners * sizeof *w->edge);
    memcpy(w->part, c->root, h->polygons * sizeof *w->part);
    return 0;
}

static void end_worker(struct worker *w)
{
    gpt2_cursor_free(w->keys);
    wm_cursor_free(w->times);
    free(w->edge);
    free(w->part);
    free(w->zone);
    free(w->iv);
    free(w->first);
    free(w->set);
    free(w->bucket);
    free(w->in_any);
}

/* What thread i does: it takes points and counts them, until there are no more. */
static void count_points(void *ctx, size_t i)
{
    struct count *c = ctx;
    struct worker *w = &c->worker[i];
    w->c = c;
    while (atomic_load(&c->failed) == 0) {
        const uint64_t n = c->tf->header.count, lo = atomic_fetch_add(&c->next, c->batch);
        if (lo >= n || (w->in_any == NULL && start_worker(w) != 0))
            return;
        const struct square world = {.lo = lo, .hi = n - lo < c->batch ? n : lo + c->batch, .parts = c->z->head.polygons};
        walk(w, &world);
        if (atomic_load(&c->failed) == 0)
            count_pieces(w);
    }
}

/* How many points each step has: all[0..steps). */
static void count_all(struct count *c, uint64_t *all)
{
    const uint64_t n = c->tf->header.count;
    if (!tilefile_has_time(c->tf)) {
        all[0] = n;
        return;
    }
    const uint32_t buckets = c->bucket_hi - c->bucket_lo + 1u;
    const struct wm_interval iv = {0u, n};
    struct wm_order *ask = sys_malloc(buckets * sizeof *ask);
    struct wm_cursor *cur = wm_cursor_new(tilefile_wm(c->tf));
    for (uint32_t i = 0u; ask != NULL && i < buckets; i++)
        ask[i] = (struct wm_order){.bucket = c->bucket_lo + i};
    if (ask == NULL || cur == NULL)
        fail(c, "out of memory");
    else if (wm_order_many(cur, &iv, 1u, ask, buckets, 0) != 0)
        fail_reading(c, NULL, cur);
    for (uint32_t i = 0u; atomic_load(&c->failed) == 0 && i < buckets; i++)
        all[c->bucket_lo + i + c->shift] = (i + 1u < buckets ? ask[i + 1u].rank : n) - ask[i].rank;
    wm_cursor_free(cur);
    free(ask);
}

/* ---- Writing the table ---- */

struct writer {
    FILE *out; /* or NULL: compare with fd */
    int fd;
    uint64_t at;
    uint32_t crc;
    int differs, error; /* error: an errno */
};

static void write_bytes(struct writer *w, const void *data, size_t size)
{
    unsigned char is[4096];
    w->crc = (uint32_t)crc32(w->crc, data, (uInt)size);
    if (w->out != NULL && w->error == 0 && sys_fwrite(data, 1u, size, w->out) != size)
        w->error = errno;
    for (size_t i = 0u; w->out == NULL && w->error == 0 && !w->differs && i < size; i += sizeof is) {
        const size_t n = size - i < sizeof is ? size - i : sizeof is;
        const int unread = ztable_read(w->fd, is, n, w->at + i) != 0;
        w->error = unread ? errno : 0; /* 0: it ends before that */
        w->differs = unread || memcmp(is, (const unsigned char *)data + i, n) != 0;
    }
    w->at += size;
}

static void put_token(struct text *t, uint64_t token)
{
    unsigned char bytes[10];
    text_put(t, bytes, gpt2_encode_leb128(token, bytes));
}

static void put_le(struct text *t, uint64_t v, size_t bytes)
{
    unsigned char b[8];
    for (size_t i = 0u; i < bytes; i++)
        b[i] = (unsigned char)(v >> (8u * i));
    text_put(t, b, bytes);
}

/* The numbers of column k: extra[k * steps...] for the first three, then the table's rows. */
static uint64_t number_at(const struct count *c, const uint64_t *extra, uint32_t k, size_t step)
{
    return k < ZTABLE_EXTRA ? extra[k * c->steps + step]
                            : atomic_load_explicit(&c->table[(k - ZTABLE_EXTRA) * c->steps + step], memory_order_relaxed);
}

static void put_row(const struct ztable *t, struct text *rows, uint64_t at, const struct text *block, const uint64_t *total, uint32_t number)
{
    const size_t start = rows->length;
    put_le(rows, at, 8u);
    put_le(rows, block->length, 4u);
    put_le(rows, crc32(0u, (const unsigned char *)block->data, (uInt)block->length), 4u);
    for (uint32_t k = 0u; k < ztable_columns(t); k++)
        put_le(rows, total[k], 8u);
    put_le(rows, number, 4u);
    put_le(rows, rows->failed ? 0u : crc32(t->row_start, (const unsigned char *)rows->data + start, (uInt)(rows->length - start)), 4u);
}

static void write_table(struct count *c, struct ztable *t, const uint64_t *extra, struct writer w)
{
    const uint32_t columns = ztable_columns(t), blocks = ztable_blocks(t);
    unsigned char head[ZTABLE_HEADER] = {0};
    struct text block = {0}, rows = {0};
    uint64_t *total = sys_calloc(columns, sizeof *total);
    if (w.out != NULL) /* its place: the header is written when all is known */
        write_bytes(&w, head, sizeof head);
    w.at = sizeof head;
    w.crc = 0u;
    write_bytes(&w, c->z->data, c->z->size);
    t->crc[0] = w.crc;
    t->row_start = ztable_row_start(t->fp1, t->fp2, c->z->data);
    w.crc = 0u;
    for (uint32_t b = 0u; total != NULL && b < blocks; b++) {
        uint64_t zeros = 0u;
        block.length = 0u;
        for (uint32_t k = 0u; k < columns; k++) {
            for (size_t s = 0u; s < ZTABLE_STEPS; s++) {
                const uint64_t n = number_at(c, extra, k, (size_t)b * ZTABLE_STEPS + s);
                if (n == 0u) {
                    zeros++;
                    continue;
                }
                if (zeros > 0u)
                    put_token(&block, zeros << 1 | 1u);
                put_token(&block, n << 1);
                zeros = 0u;
            }
        }
        if (zeros > 0u)
            put_token(&block, zeros << 1 | 1u);
        put_row(t, &rows, sizeof head + c->z->size + t->block_bytes, &block, total, b);
        if (block.failed || rows.failed)
            break;
        write_bytes(&w, block.data, block.length);
        t->block_bytes += block.length;
        for (uint32_t k = 0u; k < columns; k++) {
            for (size_t s = 0u; s < ZTABLE_STEPS; s++)
                total[k] += number_at(c, extra, k, (size_t)b * ZTABLE_STEPS + s);
        }
    }
    t->crc[1] = w.crc;
    for (uint32_t k = 0u; total != NULL && blocks == 0u && k < columns; k++)
        total[k] = number_at(c, extra, k, 0u);
    block.length = 0u;
    if (total == NULL)
        rows.failed = 1;
    else
        put_row(t, &rows, sizeof head + c->z->size + t->block_bytes, &block, total, blocks);
    if (block.failed || rows.failed) {
        fail(c, "out of memory");
    } else {
        w.crc = 0u;
        write_bytes(&w, rows.data, rows.length);
        t->crc[2] = w.crc;
        ztable_write_header(t, head);
        if (w.out != NULL && w.error == 0 && sys_fseeko(w.out, 0, SEEK_SET) != 0)
            w.error = errno;
        w.at = 0u;
        write_bytes(&w, head, sizeof head);
        if (w.error != 0)
            fail(c, "the table can't be %s: %s", w.out != NULL ? "written" : "read", strerror(w.error));
        else if (w.differs)
            fail(c, "the table isn't what counting the points again gives");
    }
    free(total);
    free(block.data);
    free(rows.data);
}

/* Where the place beside the world's corner is: edges that cross its row east of it, by their number. */
static struct part *root_parts(const struct zones *z)
{
    struct part *root = sys_malloc(((size_t)z->head.polygons + 1u) * sizeof *root);
    for (uint32_t i = 0u; root != NULL && i < z->head.polygons; i++) {
        const struct polygon *g = &z->polygon[i];
        root[i] = (struct part){i, g->edges, 0};
        for (uint32_t j = g->first; j < g->first + g->edges; j++) {
            const struct area_xy *e = &z->corner[z->edge[j]];
            root[i].in ^= (e[0].y > 0u) != (e[1].y > 0u) && east_of(e[0], e[1], 0u, 0u);
        }
    }
    return root;
}

int zones_count(const struct zones *z, const struct zones_file *file, uint64_t mem, FILE *out, int fd, struct zones_result *result, char *err,
                size_t err_size)
{
    const struct tilefile *tf = file->tf;
    const uint64_t n = tf->header.count;
    struct count *c = NULL;
    uint64_t *extra = NULL;
    struct ztable t = {.fd = -1, .zones = z->head, .zones_bytes = (uint32_t)z->size};
    if (tf->format != TILEFILE_FORMAT_V2) {
        snprintf(err, err_size, "it must be a .gpt2");
        return -1;
    }
    c = sys_calloc(1u, sizeof *c);
    if (c == NULL) {
        snprintf(err, err_size, "out of memory");
        return -1;
    }
    *c = (struct count){.z = z, .tf = tf, .steps = 1u, .err = err, .err_size = err_size};
    uint64_t base = 0u;
    if (ztable_describe(&t, file, &base) != 0) {
        fail_reading(c, NULL, NULL);
    } else if (t.step != 0u) {
        c->steps = (size_t)ztable_blocks(&t) * ZTABLE_STEPS;
        c->shift = (size_t)base - (t.first - t.first % ZTABLE_STEPS); /* may be below 0: only sums with a bucket are used */
        c->bucket_lo = (uint32_t)(t.first - base);
        c->bucket_hi = (uint32_t)(t.last - base);
    }
    /* Memory: the zones; the numbers, and 1 byte for each while they are written; and for each thread its lists (start_worker), 80 bytes
     * for each piece of a batch and 45 for each of its points (wm_extract_many), and 6 MB for the rest: also for the few sums at each step. */
    const uint64_t numbers = (uint64_t)z->head.zones * c->steps, corners = z->head.corners, polygons = z->head.polygons;
    const uint64_t shared = memory_of(&z->head, z->size) + 9u * numbers;
    const uint64_t each = 4u * corners + LEVELS * sizeof(struct part) * polygons + 80u * ZONES_MOST_PIECES + (UINT64_C(6) << 20);
    const uint64_t least = shared + each + LEAST_BATCH;
    const int or_more = (mem & ZONES_OR_MORE) != 0u;
    mem &= ~ZONES_OR_MORE;
    if (or_more && mem < least)
        mem = least;
    const uint64_t left = (mem > least ? mem : least) - shared;
    uint64_t threads = radix_default_threads();
    if (threads > left / (each + GOOD_BATCH))
        threads = left / (each + GOOD_BATCH) + (left < each + GOOD_BATCH);
    c->batch = n / (4u * threads);
    if (c->batch < ZONES_LEAST_POINTS)
        c->batch = ZONES_LEAST_POINTS;
    if (c->batch > WM_EXTRACT_MOST)
        c->batch = WM_EXTRACT_MOST;
    if (c->batch > (left / threads - each) / 45u)
        c->batch = (left / threads - each) / (45u * FOR64_SUPER) * FOR64_SUPER;
    if (atomic_load(&c->failed) == 0 && numbers > MOST_NUMBERS)
        fail(c, "%" PRIu32 " zones at %zu times are too many numbers for one table: build the data with a longer time step", z->head.zones, c->steps);
    if (atomic_load(&c->failed) == 0 && mem < least)
        fail(c, "that needs more memory: --mem %" PRIu64 "M", (least >> 20) + 1u);
    if (atomic_load(&c->failed) == 0) {
        c->root = root_parts(z);
        c->table = sys_calloc((size_t)numbers, sizeof *c->table);
        extra = sys_calloc(ZTABLE_EXTRA * c->steps, sizeof *extra);
        if (c->root == NULL || c->table == NULL || extra == NULL)
            fail(c, "out of memory");
    }
    if (atomic_load(&c->failed) == 0) {
        parallel_run((size_t)threads, count_points, c);
        for (size_t i = 0u; i < RADIX_MAX_THREADS; i++) {
            const struct worker *w = &c->worker[i];
            for (size_t s = 0u; w->in_any != NULL && s < 2u * c->steps; s++)
                extra[c->steps + s] += w->in_any[s];
        }
    }
    for (size_t i = 0u; i < RADIX_MAX_THREADS; i++)
        end_worker(&c->worker[i]);
    if (atomic_load(&c->failed) == 0 && n > 0u)
        count_all(c, extra);
    if (atomic_load(&c->failed) == 0)
        write_table(c, &t, extra, (struct writer){.out = out, .fd = fd});
    const int failed = atomic_load(&c->failed);
    if (!failed && result != NULL) {
        *result = (struct zones_result){.points = n};
        for (size_t s = 0u; s < c->steps; s++) {
            result->in_any += extra[c->steps + s];
            result->in_several += extra[2u * c->steps + s];
        }
        result->bytes = ZTABLE_HEADER + t.zones_bytes + t.block_bytes + (uint64_t)(ztable_blocks(&t) + 1u) * ztable_row_bytes(ztable_columns(&t));
    }
    free(c->root);
    free((void *)c->table);
    free(extra);
    free(c);
    return failed ? -1 : 0;
}

/* ---- Tables beside the data ---- */

#define NAME_ROOM 320u  /* of a file, with .SET.gpzt.tmp-XXXXXX, and a byte behind it */
#define TEMP_ENDING 11u /* .tmp-XXXXXX */

/* Writes the table of one file under another name, `temp`. */
static int write_beside(const struct zones *z, const char *set, int dir_fd, const struct zones_file *file, uint64_t mem, char temp[NAME_ROOM],
                        struct zones_result *result, char *err, size_t err_size)
{
    struct stat st;
    snprintf(temp, NAME_ROOM, "%s.%s.gpzt.tmp-XXXXXX", file->name, set);
    const int fd = temp_create(dir_fd, temp, temp + strlen(temp) - 6u);
    FILE *out = fd < 0 ? NULL : sys_fdopen(fd, "w+b");
    const int source = gpt2_fd(file->tf->v2); /* -1 of a .gpt, which is refused below */
    int failed = out == NULL || (source >= 0 && (fstat(source, &st) != 0 || fchmod(fd, st.st_mode & 0666) != 0));
    int error = failed ? errno : 0;
    if (!failed)
        failed = zones_count(z, file, mem, out, -1, result, err, err_size) != 0;
    if (!failed && (sys_fflush(out) != 0 || sys_fsync(fd) != 0))
        error = errno;
    if (error != 0)
        snprintf(err, err_size, "%s.%s.gpzt: %s", file->name, set, strerror(error));
    failed = failed || error != 0;
    if (failed && fd >= 0)
        (void)unlinkat(dir_fd, temp, 0);
    if (out != NULL)
        (void)sys_fclose(out); /* everything is on the disk already */
    else if (fd >= 0)
        close(fd);
    return failed ? -1 : 0;
}

size_t zones_make(const struct zones *z, const char *set, int dir_fd, const struct zones_file *files, size_t n, uint64_t mem, struct text *made,
                  struct zones_result *result, char *err, size_t err_size)
{
    struct zones_result one;
    size_t i = 0u;
    *result = (struct zones_result){0};
    for (; i < n; i++) {
        char temp[NAME_ROOM] = "";
        if (write_beside(z, set, dir_fd, &files[i], mem, temp, &one, err, err_size) != 0)
            break;
        *result = (struct zones_result){result->points + one.points, result->in_any + one.in_any, result->in_several + one.in_several,
                                        result->bytes + one.bytes};
        text_put(made, temp, sizeof temp);
        if (made->failed) {
            (void)unlinkat(dir_fd, temp, 0);
            snprintf(err, err_size, "out of memory");
            break;
        }
    }
    return i;
}

/* Of a table that was made as `temp`, NAME.tmp-XXXXXX: its own NAME, and NAME.old-XXXXXX for an older one meanwhile. */
static void other_names(const char *temp, char name[NAME_ROOM], char old[NAME_ROOM])
{
    const size_t size = strlen(temp) - TEMP_ENDING;
    memcpy(name, temp, NAME_ROOM);
    memcpy(old, temp, NAME_ROOM);
    name[size] = '\0';
    memcpy(old + size, ".old", 4u); /* as long as .tmp */
}

/* The last byte of a name's room says how far its table is. */
enum { WAITS, PLACED, REPLACES /* and the older one has the other name */ };

int zones_place(int dir_fd, struct text *made, char *err, size_t err_size)
{
    for (size_t i = 0u; i < made->length; i += NAME_ROOM) {
        char *temp = made->data + i, name[NAME_ROOM], old[NAME_ROOM];
        other_names(temp, name, old);
        const int kept = sys_linkat(dir_fd, name, dir_fd, old, 0) == 0; /* no: there is none; or here is a file system without links */
        if (sys_renameat(dir_fd, temp, dir_fd, name) != 0) {
            snprintf(err, err_size, "%s: %s", name, strerror(errno));
            if (kept)
                (void)unlinkat(dir_fd, old, 0);
            return -1;
        }
        temp[NAME_ROOM - 1u] = kept ? REPLACES : PLACED;
    }
    return 0;
}

void zones_end(int dir_fd, struct text *made, int well)
{
    for (size_t i = 0u; i < made->length; i += NAME_ROOM) {
        const char *temp = made->data + i, is = temp[NAME_ROOM - 1u];
        char name[NAME_ROOM], old[NAME_ROOM];
        other_names(temp, name, old);
        if (!well)
            (void)unlinkat(dir_fd, is == WAITS ? temp : name, 0);
        if (is == REPLACES && (well || sys_linkat(dir_fd, old, dir_fd, name, 0) == 0))
            (void)unlinkat(dir_fd, old, 0);
    }
    if (made->length > 0u)
        (void)sys_fsync(dir_fd); /* a table that is lost with its folder is only missing */
    free(made->data);
    *made = (struct text){0};
}

struct zones_set *zones_open_set(int dir_fd, const char *set, int names, const struct zones_file *files, size_t n, int *http, char *err,
                                 size_t err_size)
{
    struct zones_set *s = sys_calloc(1u, sizeof *s + n * sizeof *s->table);
    const char *why = "out of memory";
    char name[NAME_ROOM] = "";
    *http = 500;
    if (s == NULL)
        goto failed;
    snprintf(s->name, sizeof s->name, "%s", set);
    for (; s->n < n; s->n++) {
        const struct zones_file *f = &files[s->n];
        struct ztable *t = NULL;
        struct stat st;
        snprintf(name, sizeof name, "%s.%s.gpzt", f->name, set);
        const int fd = openat(dir_fd, name, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) {
            *http = errno == ENOENT ? 404 : 500;
            why = errno == ENOENT ? "isn't there: gpstiles zones makes it" : strerror(errno);
            goto failed;
        }
        const enum ztable_status status = sys_fstat(fd, &st) != 0 ? ZTABLE_IO_ERROR
                                          : S_ISREG(st.st_mode)   ? ztable_open(fd, (uint64_t)st.st_size, names && s->n == 0u, &t)
                                                                  : ZTABLE_NOT_ONE;
        if (status != ZTABLE_OK) {
            *http = status == ZTABLE_NOT_ONE ? 404 : 500;
            why = status == ZTABLE_NO_MEMORY ? "out of memory" : status == ZTABLE_IO_ERROR ? strerror(errno) : "isn't a table that this program can read";
            close(fd);
            goto failed;
        }
        s->table[s->n] = t;
        why = ztable_unfit(t, f, s->table[0]);
        if (why == NULL)
            continue;
        *http = 404;
        s->n++;
        goto failed;
    }
    return s;
failed:
    snprintf(err, err_size, "%s%s%s", name, name[0] != '\0' ? " " : "", why);
    zones_close_set(s);
    return NULL;
}

void zones_close_set(struct zones_set *s)
{
    for (size_t i = 0u; s != NULL && i < s->n; i++)
        ztable_close(s->table[i]);
    free(s);
}

static int by_name(const void *a, const void *b)
{
    return strcmp(a, b);
}

int zones_sets(int dir_fd, const char *file, struct text *sets)
{
    const size_t start = strlen(file) + 1u, before = sets->length;
    const int fd = openat(dir_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *dir = fd < 0 ? NULL : fdopendir(fd);
    for (const struct dirent *e; dir != NULL && (errno = 0, e = readdir(dir)) != NULL;) {
        const size_t size = strlen(e->d_name);
        char set[ZONES_MOST_SET + 1u] = "";
        if (size < start + 6u || size > start + ZONES_MOST_SET + 5u || strncmp(e->d_name, file, start - 1u) != 0 || e->d_name[start - 1u] != '.' ||
            strcmp(e->d_name + size - 5u, ".gpzt") != 0)
            continue;
        memcpy(set, e->d_name + start, size - 5u - start);
        if (set[strspn(set, "abcdefghijklmnopqrstuvwxyz0123456789-_")] == '\0')
            text_put(sets, set, sizeof set);
    }
    int error = errno; /* 0 at the folder's end */
    if (dir != NULL)
        closedir(dir);
    else if (fd >= 0)
        close(fd);
    if (error == 0 && sets->failed)
        error = ENOMEM;
    if (sets->length > before)
        qsort(sets->data + before, (sets->length - before) / (ZONES_MOST_SET + 1u), ZONES_MOST_SET + 1u, by_name);
    errno = error;
    return error != 0 ? -1 : 0;
}
