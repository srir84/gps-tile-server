/* test_zones.c: points in zones (src/zones.c, src/ztable.c), against a look at every point and every edge with 128-bit numbers. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include "../zone_bytes.h"
#include "geo.h"
#include "gpt2.h"
#include "suites.h"
#include "tilefile.h"
#include "unit_files.h"
#include "zones.h"
#include "ztable.h"

enum { MOST_CORNERS = 5000, MOST_POINTS = 700000, MOST_ZONES = 64, MOST_FILES = 3, MOST_FILE = 1 << 20 };

/* ---- Zones: the corners of all rings, in order ---- */

static struct corner corner[MOST_CORNERS];
static size_t corners;
static uint32_t zones; /* the last ones may have no corners */

static void add(uint32_t zone, uint32_t polygon, uint32_t ring, uint32_t x, uint32_t y)
{
    if (corners < MOST_CORNERS)
        corner[corners++] = (struct corner){zone, polygon, ring, x, y};
}

static void add_box(uint32_t zone, uint32_t polygon, uint32_t ring, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    add(zone, polygon, ring, x0, y0);
    add(zone, polygon, ring, x1, y0);
    add(zone, polygon, ring, x1, y1);
    add(zone, polygon, ring, x0, y1);
}

/* An id and a name for zone z. Some need care in JSON and CSV. */
static const char *id_of(uint32_t z)
{
    static char text[16];
    snprintf(text, sizeof text, z % 5u == 4u ? "%u \"\\" : "%u", (unsigned)z + 1u);
    return text;
}

static const char *name_of(uint32_t z)
{
    static const char *const names[] = {"", "Bronx", "\"Zo\\ne\", 7", "K\xc3\xb6ln \xe2\x82\xac \xf0\x9f\x97\xba", "a,b;c"};
    return names[z % 5u];
}

static size_t encode(unsigned char f[MOST_FILE])
{
    return zone_bytes(corner, corners, zones, id_of, name_of, f);
}

/* Bit z: the point is in zone z. */
static uint64_t zones_with(uint64_t code)
{
    uint32_t x, y;
    uint64_t mask = 0u;
    geo_split(code, &x, &y);
    for (size_t i = 0u, end; i < corners; i = end) {
        for (end = i; end < corners && corner[end].zone == corner[i].zone && corner[end].polygon == corner[i].polygon; end++)
            ;
        if (in_polygon(corner, i, end, x, y))
            mask |= UINT64_C(1) << corner[i].zone;
    }
    return mask;
}

/* ---- Points, their files, and a table for each file ---- */

static struct pt_rec point[MOST_POINTS];
static uint64_t in_zones[MOST_POINTS];
static size_t points;

struct data {
    char folder[64];
    int dir_fd;
    int timed;
    int64_t epoch; /* of the first file */
    uint32_t step;
    size_t n;
    char name[MOST_FILES][32];
    struct tilefile tf[MOST_FILES];
    struct zones_file file[MOST_FILES];
    struct zones_set *set;
    int http; /* if there is none: 404, or 500 */
    struct zones_result sum;
    unsigned char zone_file[MOST_FILE];
    size_t zone_size;
};

static void close_data(struct data *d)
{
    zones_close_set(d->set);
    for (size_t i = 0u; i < d->n; i++)
        tilefile_close(&d->tf[i]);
    if (d->dir_fd >= 0)
        close(d->dir_fd);
    if (d->folder[0] != '\0')
        rm_tree_shallow(d->folder);
    d->folder[0] = '\0';
    d->dir_fd = -1;
    d->n = 0u;
    d->set = NULL;
}

/* Without a grid: one file, whose steps begin at the first time. With one: a file for each of its slots, all with points. */
static int make_data(struct data *d, int timed, uint32_t step, int grid, int64_t anchor, uint32_t slots)
{
    memset(d, 0, offsetof(struct data, zone_file));
    snprintf(d->folder, sizeof d->folder, "/tmp/gpstiles_ut_zones_XXXXXX");
    d->dir_fd = -1;
    if (mkdtemp(d->folder) == NULL)
        return -1;
    d->dir_fd = open(d->folder, O_RDONLY | O_DIRECTORY);
    d->timed = timed;
    d->step = step;
    d->epoch = anchor;
    if (timed && !grid) {
        d->epoch = INT64_MAX;
        for (size_t i = 0u; i < points; i++)
            d->epoch = point[i].ts < d->epoch ? point[i].ts : d->epoch;
    }
    static struct pt_rec some[MOST_POINTS];
    for (uint32_t s = 0u; s < slots; s++) {
        char path[128];
        size_t n = 0u;
        const int64_t length = (int64_t)step * 65536;
        for (size_t i = 0u; i < points; i++) {
            if (!grid || (point[i].ts - anchor) / length == (int64_t)s)
                some[n++] = point[i];
        }
        snprintf(d->name[s], sizeof d->name[s], "part%u.gpt2", s);
        snprintf(path, sizeof path, "%s/%s", d->folder, d->name[s]);
        if ((timed ? build_epoch_gpt2_file(path, some, n, grid, anchor, step, 0, 0, 4096u) : build_plain_file(path, some, n, 2)) != 0 ||
            tilefile_open(path, &d->tf[s]) != TILEFILE_OK)
            return -1;
        d->file[s] = (struct zones_file){.name = d->name[s], .tf = &d->tf[s]};
        d->n++;
        if (tilefile_header_fingerprint(&d->tf[s], &d->file[s].fp1, &d->file[s].fp2) != 0)
            return -1;
    }
    for (size_t i = 0u; i < points; i++)
        in_zones[i] = zones_with(point[i].code);
    return 0;
}

/* The tables of n files from file `from` on, under their names. 0 if all is well. */
static int make_and_place(struct data *d, const struct zones *z, const char *set, size_t from, size_t n, uint64_t mem, char err[256])
{
    struct text made = {0};
    const int whole = zones_make(z, set, d->dir_fd, d->file + from, n, mem, &made, &d->sum, err, 256u) == n &&
                      zones_place(d->dir_fd, &made, err, 256u) == 0;
    zones_end(d->dir_fd, &made, whole);
    return !whole;
}

static int make_tables(struct data *d, uint64_t mem, char err[256])
{
    const char *why = NULL;
    struct zones *z = zones_read(d->zone_file, d->zone_size = encode(d->zone_file), UINT64_MAX, &why);
    if (z == NULL) {
        snprintf(err, 256u, "%s", why);
        return -1;
    }
    const int status = make_and_place(d, z, "areas", 0u, d->n, mem, err);
    zones_free(z);
    if (status == 0)
        d->set = zones_open_set(d->dir_fd, "areas", 1, d->file, d->n, &d->http, err, 256u);
    return d->set != NULL ? 0 : -1;
}

/* Counts all once more and compares with the tables that are there: 1 if they are the same. */
static int same_again(const struct data *d, char err[256])
{
    const char *why = NULL;
    struct zones *z = zones_read(d->zone_file, d->zone_size, UINT64_MAX, &why);
    int same = z != NULL;
    for (size_t i = 0u; same && i < d->n; i++) {
        struct zones_result r;
        same = zones_count(z, &d->file[i], ZONES_OR_MORE, NULL, d->set->table[i]->fd, &r, err, 256u) == 0;
    }
    zones_free(z);
    return same;
}

/* ---- The answer as it must be ---- */

static void say(struct text *t, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void say(struct text *t, const char *format, ...)
{
    char line[256];
    va_list args;
    va_start(args, format);
    const int n = vsnprintf(line, sizeof line, format, args);
    va_end(args);
    text_put(t, line, (size_t)n);
}

static void say_quoted(struct text *t, const char *s, int csv)
{
    say(t, "\"");
    for (; *s != '\0'; s++) {
        if (*s == '"')
            say(t, csv ? "\"" : "\\");
        else if (*s == '\\' && !csv)
            say(t, "\\");
        text_put(t, s, 1u);
    }
    say(t, "\"");
}

static wide rounded_down(wide a, int64_t b)
{
    return a >= 0 ? a / b : -((-a + b - 1) / b);
}

/* The numbers of the points of column c (all, in any zone, in several, zone 0, ...) in each bin: of those whose steps begin in the window, or
 * that are in it by their own seconds. */
static void count_column(const struct data *d, const struct zonal_ask *ask, uint32_t c, const int64_t *step_of, wide lo, wide hi, wide length, uint64_t *bins)
{
    for (size_t i = 0u; i < points; i++) {
        const uint64_t mask = in_zones[i];
        const int in_steps = step_of[i] >= lo && step_of[i] <= hi;
        if (d->timed && !(ask->seconds && ask->has_time ? point[i].ts >= ask->t0 && point[i].ts <= ask->t1 : in_steps))
            continue;
        if (c == 0u || (c == 1u && mask != 0u) || (c == 2u && (mask & (mask - 1u)) != 0u) || (c > 2u && (mask >> (c - 3u) & 1u) != 0u))
            bins[d->timed && in_steps ? (step_of[i] - lo) / length : 0]++;
    }
}

/* Points that know their seconds, and a table that counts whole steps: a window that begins or ends within one is refused, unless none of the points
 * is there on the other side. With bins it has to begin with a step in any case, like the first of them. */
static int parts_a_step(const struct data *d, const struct zonal_ask *ask)
{
    const wide from = (wide)ask->t0 - d->epoch, to = (wide)ask->t1 + 1 - d->epoch;
    const int none_before = ask->every == 0u && (ask->t0 > ask->last || ask->t0 <= ask->first), none_after = ask->t1 >= ask->last || ask->t1 < ask->first;
    return d->timed && ask->has_time && ask->seconds && ((from % d->step != 0 && !none_before) || (to % d->step != 0 && !none_after));
}

static int the_right_answer(const struct data *d, const struct zonal_ask *ask, struct text *out)
{
    static int64_t step_of[MOST_POINTS];
    int64_t first = INT64_MAX, last = INT64_MIN;
    wide lo = 0, hi = 0;
    for (size_t i = 0u; d->timed && i < points; i++) {
        step_of[i] = (point[i].ts - d->epoch) / d->step;
        first = step_of[i] < first ? step_of[i] : first;
        last = step_of[i] > last ? step_of[i] : last;
    }
    if (d->timed) {
        lo = !ask->has_time ? first : -rounded_down((wide)d->epoch - ask->t0, d->step); /* the steps that begin in the window */
        hi = !ask->has_time ? last : rounded_down((wide)ask->t1 - d->epoch, d->step);
        if (ask->has_time && ask->seconds && ask->t0 <= ask->first && lo > first)
            lo = first; /* it begins within the first point's step, but before that point */
        if (ask->has_time && ask->seconds && ask->t1 < ask->first && hi >= first)
            hi = first - 1; /* it ends there */
    }
    const wide length = ask->every != 0u ? (wide)(ask->every / d->step) : (wide)1 << 100;
    const size_t bins = hi < lo ? 1u : (size_t)((hi - lo) / length) + 1u;
    const wide start = hi < lo ? ask->t0 : d->epoch + product(lo, d->step); /* a window without a step begins where it was asked for */
    uint64_t *n = malloc(bins * sizeof *n);
    if (n == NULL)
        return -1;
    if (ask->csv) {
        say(out, "zone,name,start,points\n");
    } else {
        uint64_t fp1, fp2;
        gpt2_fingerprint(d->zone_file, 64u, &fp1, &fp2);
        say(out, "{\"id\":\"data\",\"zones\":\"areas\",\"zv\":\"%016" PRIx64 "%016" PRIx64 "\",\"bins\":%zu", fp1, fp2, bins);
        const wide all = hi < lo ? 0 : product(hi - lo + 1, d->step); /* seconds: up to 2^64, or a little more */
        if (d->timed)
            say(out, ",\"start\":%" PRId64 ",\"every\":%" PRIu64, (int64_t)start,
                ask->every != 0u ? ask->every : all > (wide)UINT64_MAX ? UINT64_MAX : (uint64_t)all);
    }
    static const char *const title[] = {"points", "in_any_zone", "in_several_zones"};
    int listed = 0;
    for (uint32_t c = ask->csv ? 3u : 0u; c < 3u + zones; c++) {
        const char *id = c >= 3u ? id_of(c - 3u) : "";
        if (c >= 3u && ask->zone != NULL && strcmp(ask->zone, id) != 0)
            continue;
        memset(n, 0, bins * sizeof *n);
        count_column(d, ask, c, step_of, lo, hi, length, n);
        for (size_t i = 0u; ask->csv && i < bins; i++) {
            char time[40] = "";
            if (d->timed)
                text_utc((int64_t)(start + (ask->every != 0u ? product((wide)i, (wide)ask->every) : 0)), time, sizeof time);
            say_quoted(out, id, 1);
            say(out, ",");
            say_quoted(out, name_of(c - 3u), 1);
            say(out, ",%s,%" PRIu64 "\n", time, n[i]);
        }
        if (ask->csv)
            continue;
        if (c < 3u) {
            say(out, ",\"%s\":[", title[c]);
        } else {
            say(out, listed++ == 0 ? ",\"counts\":[{\"id\":" : ",{\"id\":");
            say_quoted(out, id, 0);
            say(out, ",\"name\":");
            say_quoted(out, name_of(c - 3u), 0);
            say(out, ",\"points\":[");
        }
        for (size_t i = 0u; i < bins; i++)
            say(out, i == 0u ? "%" PRIu64 : ",%" PRIu64, n[i]);
        say(out, c < 3u ? "]" : "]}");
    }
    if (!ask->csv)
        say(out, "]}\n");
    free(n);
    return out->failed ? -1 : 0;
}

static enum zonal_status answer(const struct data *d, const struct zonal_ask *ask, struct text *out)
{
    return zonal_answer((const struct ztable *const *)d->set->table, d->set->n, "data", "areas", ask, out);
}

static unsigned seconds_refused, seconds_answered; /* questions by the points' seconds: refused, and answered */

/* 1 if the program gives the right answer. */
static int right(const struct data *d, const struct zonal_ask *ask)
{
    struct text want = {0}, got = {0};
    if (parts_a_step(d, ask)) {
        seconds_refused++;
        return answer(d, ask, &got) == ZONAL_CUTS_STEP && got.length == 0u;
    }
    seconds_answered += ask->has_time && ask->seconds;
    const int same = the_right_answer(d, ask, &want) == 0 && answer(d, ask, &got) == ZONAL_OK && want.length == got.length &&
                     memcmp(want.data, got.data, want.length) == 0;
    if (!same) {
        size_t at = 0u;
        while (at < want.length && at < got.length && want.data[at] == got.data[at])
            at++;
        const size_t from = at > 60u ? at - 60u : 0u;
        printf("  t0 %" PRId64 " t1 %" PRId64 " every %" PRIu64 " zone %s: at byte %zu\n  want %.100s\n  got  %.100s\n", ask->t0, ask->t1, ask->every,
               ask->zone != NULL ? ask->zone : "all", at, want.length > from ? want.data + from : "", got.length > from ? got.data + from : "");
    }
    free(want.data);
    free(got.data);
    return same;
}

/* The first second of the step that t is in; t itself at the end of all numbers. */
static int64_t step_start(const struct data *d, int64_t t)
{
    const wide start = d->epoch + rounded_down((wide)t - d->epoch, d->step) * d->step;
    return start <= INT64_MIN ? t : (int64_t)start;
}

/* Some window, some bins, all zones or one, JSON or CSV; not more than the limit of numbers. */
static struct zonal_ask some_question(const struct data *d)
{
    static char id[16];
    struct zonal_ask ask = {.csv = check_rand() % 4u == 0u};
    if (check_rand() % 3u == 0u) {
        snprintf(id, sizeof id, "%s", id_of((uint32_t)(check_rand() % zones)));
        ask.zone = id;
    }
    if (!d->timed)
        return ask;
    const int64_t span = (int64_t)d->n * 65536 * d->step;
    if (check_rand() % 4u != 0u) {
        ask.has_time = 1;
        ask.t0 = d->epoch + (int64_t)(check_rand() % (uint64_t)(span + 200 * (int64_t)d->step)) - 100 * (int64_t)d->step;
        ask.t1 = ask.t0 + (int64_t)(check_rand() % (UINT64_C(1) << (check_rand() % 30u)));
        if (check_rand() % 2u == 0u) /* just before, at, or after the first or last second of a step */
            ask.t0 = (int64_t)(d->epoch + rounded_down(ask.t0 - d->epoch, d->step) * d->step + (int64_t)(check_rand() % 3u) - 1);
        if (check_rand() % 2u == 0u)
            ask.t1 = (int64_t)(d->epoch + rounded_down(ask.t1 - d->epoch, d->step) * d->step + (int64_t)(check_rand() % 3u) - 1);
        if (check_rand() % 6u == 0u) /* from before all times to far after them */
            ask.t0 = check_rand() % 3u == 0u ? INT64_MIN + (int64_t)(check_rand() % 2000u) : (int64_t)(check_rand() | UINT64_C(1) << 63);
        if (check_rand() % 6u == 0u)
            ask.t1 = check_rand() % 3u == 0u ? INT64_MAX - (int64_t)(check_rand() % 2000u) : (int64_t)(check_rand() >> 1);
        if (check_rand() % 2u == 0u) { /* the points' seconds are known: windows of whole steps, and around the first and the last point */
            ask = (struct zonal_ask){.csv = ask.csv, .zone = ask.zone, .has_time = 1, .t0 = ask.t0, .t1 = ask.t1, .seconds = 1, .first = INT64_MAX, .last = INT64_MIN};
            for (size_t i = 0u; i < points; i++) {
                ask.first = point[i].ts < ask.first ? point[i].ts : ask.first;
                ask.last = point[i].ts > ask.last ? point[i].ts : ask.last;
            }
            const int64_t end = check_rand() % 5u == 0u ? ask.first : ask.last, begin = check_rand() % 5u == 0u ? ask.last : ask.first;
            const uint64_t a = check_rand() % 4u, b = check_rand() % 4u;
            if (a < 3u)
                ask.t0 = a == 0u ? begin + (int64_t)(check_rand() % 3u) - 1 : step_start(d, ask.t0);
            if (b < 3u)
                ask.t1 = b == 0u ? end + (int64_t)(check_rand() % 3u) - 1 : step_start(d, ask.t1) - 1;
        }
        if (ask.t1 < ask.t0)
            ask.t1 = ask.t0;
    }
    if (check_rand() % 3u != 0u) {
        const uint64_t steps = (ask.has_time ? (uint64_t)ask.t1 - (uint64_t)ask.t0 : (uint64_t)span) / d->step + 2u;
        const uint64_t least = steps / 200000u * zones + zones;
        ask.every = d->step * (least + check_rand() % (UINT64_C(1) << (check_rand() % 12u)));
    }
    return ask;
}

/* ---- The tests ---- */

static uint32_t near(uint32_t v, uint32_t origin, uint64_t side)
{
    const uint64_t moved = (uint64_t)v + check_rand() % 3u - 1u;
    return moved < origin || moved > origin + side - 1u ? v : (uint32_t)moved;
}

/* Rings of random corners in a square world: they cross themselves and each other, lie on each other, have holes and islands. */
static void make_shapes(uint32_t ox, uint32_t oy, uint64_t side)
{
    corners = 0u;
    zones = 1u + (uint32_t)(check_rand() % 12u);
    for (uint32_t z = 0u; z < zones; z++) {
        const uint32_t polygons = (uint32_t)(check_rand() % 4u);
        for (uint32_t p = 0u; p < polygons; p++) {
            const uint32_t rings = 1u + (uint32_t)(check_rand() % 3u);
            for (uint32_t r = 0u; r < rings; r++) {
                const size_t n = 3u + check_rand() % 7u, kind = check_rand() % 4u;
                uint32_t x = ox + (uint32_t)(check_rand() % side), y = oy + (uint32_t)(check_rand() % side);
                if (kind == 0u) { /* a box, often one with the world's edge */
                    const uint32_t x1 = check_rand() % 2u ? ox + (uint32_t)(side - 1u) : ox + (uint32_t)(check_rand() % side);
                    add_box(z, p, r, check_rand() % 2u ? ox : x, check_rand() % 2u ? oy : y, x1, oy + (uint32_t)(check_rand() % side));
                    continue;
                }
                for (size_t i = 0u; i < n; i++) {
                    add(z, p, r, x, y);
                    if (kind == 1u && i % 2u == 0u) /* along rows and columns */
                        x = ox + (uint32_t)(check_rand() % side);
                    else if (kind == 1u)
                        y = oy + (uint32_t)(check_rand() % side);
                    else if (kind == 2u && corners > 12u && check_rand() % 2u == 0u) { /* a corner that is there already */
                        const struct corner *c = &corner[check_rand() % corners];
                        x = c->x;
                        y = c->y;
                    } else {
                        x = ox + (uint32_t)(check_rand() % side);
                        y = oy + (uint32_t)(check_rand() % side);
                    }
                }
            }
        }
    }
}

/* Points on every place of a small world, so many that squares are divided down to single places; else around corners and edges. */
static void make_points(uint32_t ox, uint32_t oy, uint64_t side, int64_t first, int64_t seconds)
{
    points = side <= 16u ? (size_t)(side * side) * (side == 16u ? 20u : 90u) : 4000u + check_rand() % 3000u;
    for (size_t i = 0u; i < points; i++) {
        uint32_t x = ox + (uint32_t)(check_rand() % side), y = oy + (uint32_t)(check_rand() % side);
        if (side <= 16u) {
            x = ox + (uint32_t)(i % side);
            y = oy + (uint32_t)(i / side % side);
        } else if (corners > 1u && i % 4u != 0u) {
            const size_t k = check_rand() % (corners - 1u);
            const struct corner *a = &corner[k], *b = &corner[k + 1u];
            const uint64_t part = check_rand() % 65537u; /* somewhere between them, as near as whole numbers get */
            x = i % 4u == 1u ? a->x : (uint32_t)(((uint64_t)a->x * (65536u - part) + (uint64_t)b->x * part) >> 16);
            y = i % 4u == 1u ? a->y : (uint32_t)(((uint64_t)a->y * (65536u - part) + (uint64_t)b->y * part) >> 16);
            if (i % 3u != 0u) {
                x = near(x, ox, side);
                y = near(y, oy, side);
            }
        }
        /* some times have many points, and some many times none */
        uint64_t late = check_rand() % (uint64_t)seconds;
        if (i % 3u == 0u)
            late = late % 50u * ((uint64_t)seconds / 50u);
        if (i < 2u)
            late = i == 0u ? 0u : (uint64_t)seconds - 1u;
        point[i] = (struct pt_rec){geo_code(x, y), first + (int64_t)late};
    }
}

static void counts_like_a_look_at_every_edge(void)
{
    static const uint64_t sides[] = {8u, 16u, 64u, 1u << 20, UINT64_C(1) << 32};
    static struct data d;
    uint64_t inside = 0u, several = 0u, levels = 0u, within = 0u;
    for (unsigned round = 0u; round < 60u; round++) {
        const uint64_t side = sides[round % 5u];
        const uint32_t end = (uint32_t)((UINT64_C(1) << 32) - side), corner_of_world = (uint32_t)(check_rand() % 6u);
        const uint32_t ox = side >> 32 ? 0u : corner_of_world < 2u ? 0u : corner_of_world < 4u ? end : (uint32_t)check_rand() % end;
        const uint32_t oy = side >> 32 ? 0u : corner_of_world % 2u == 0u ? 0u : corner_of_world < 5u ? end : (uint32_t)check_rand() % end;
        const int timed = round % 4u != 3u, grid = round % 4u == 1u;
        const uint32_t step = round % 3u == 0u ? 1u : 1800u, slots = grid ? 1u + round / 12u % 3u : 1u;
        const uint32_t steps = round % 7u < 3u ? 65536u : 1u + (uint32_t)(check_rand() % (grid ? 20u : 1000u)); /* few of a slot: they begin far from it */
        const int64_t anchor = (int64_t)(check_rand() % 4000000000u) - 2000000000, whole = (int64_t)step * 65536 * slots;
        make_shapes(ox, oy, side);
        const int64_t late = grid ? (int64_t)(check_rand() % step) : 0; /* a grid's steps don't begin with its first point */
        make_points(ox, oy, side, (grid && steps < 65536u && slots == 1u ? anchor + 100 * (int64_t)step : anchor) + late,
                    (grid && (steps == 65536u || slots > 1u) ? whole : (int64_t)step * steps) - late);
        for (uint32_t s = 0u; slots > 1u && s < slots; s++) /* each slot has a file */
            point[2u + s].ts = anchor + ((int64_t)s * 65536 + 300) * step;
        char err[256] = "";
        const int made = make_data(&d, timed, step, grid, anchor, slots) == 0 && make_tables(&d, UINT64_C(1) << 30, err) == 0;
        if (!made)
            printf("  round %u: %s\n", round, err);
        int wrong = made && !same_again(&d, err);
        for (unsigned q = 0u; made && !wrong && q < 25u; q++) {
            const struct zonal_ask ask = q == 0u ? (struct zonal_ask){0} : some_question(&d);
            wrong = !right(&d, &ask);
        }
        for (uint32_t s = 0u; made && !wrong && timed && s < slots; s++) { /* a window ends with a file's first step, or begins with its last one */
            int64_t first = INT64_MAX, last = INT64_MIN;
            for (size_t i = 0u; i < points; i++) {
                if (grid && (point[i].ts - anchor) / ((int64_t)step * 65536) != (int64_t)s)
                    continue;
                first = point[i].ts < first ? point[i].ts : first;
                last = point[i].ts > last ? point[i].ts : last;
            }
            first -= (first - d.epoch) % step;
            last -= (last - d.epoch) % step;
            const struct zonal_ask edge[] = {{.has_time = 1, .t0 = INT64_MIN, .t1 = first}, {.has_time = 1, .t0 = first, .t1 = first},
                                             {.has_time = 1, .t0 = last, .t1 = INT64_MAX}, {.has_time = 1, .t0 = last, .t1 = last}};
            for (size_t k = 0u; !wrong && k < sizeof edge / sizeof edge[0]; k++)
                wrong = !right(&d, &edge[k]);
        }
        for (unsigned k = 0u; made && !wrong && timed && step > 1u && k < 9u; k++) { /* the seconds are known, and a window begins or ends in the first point's step, before that point */
            struct zonal_ask ask = {.has_time = 1, .t0 = INT64_MIN, .t1 = INT64_MAX, .seconds = 1, .first = INT64_MAX, .last = INT64_MIN};
            for (size_t i = 0u; i < points; i++) {
                ask.first = point[i].ts < ask.first ? point[i].ts : ask.first;
                ask.last = point[i].ts > ask.last ? point[i].ts : ask.last;
            }
            const int64_t begin = step_start(&d, ask.first), there = k % 3u == 0u ? begin : k % 3u == 1u ? ask.first - 1 : begin + (ask.first - begin) / 2;
            if (k < 3u)
                ask.t0 = there;
            else
                ask.t1 = there;
            if (k >= 6u) { /* three bins without a point */
                ask.t0 = begin - 3 * (int64_t)step;
                ask.every = step;
            }
            if (ask.t1 >= ask.t0)
                wrong = !right(&d, &ask);
            within += ask.first > begin + 1;
        }
        uint64_t in_any = 0u, in_several = 0u;
        for (size_t i = 0u; i < points; i++) {
            in_any += in_zones[i] != 0u;
            in_several += (in_zones[i] & (in_zones[i] - 1u)) != 0u;
        }
        const struct zones_result sum = d.sum;
        close_data(&d);
        CHECK(made && !wrong);
        CHECK_EQ_U64(points, sum.points);
        CHECK_EQ_U64(in_any, sum.in_any);
        CHECK_EQ_U64(in_several, sum.in_several);
        inside += in_any;
        several += in_several;
        levels |= UINT64_C(1) << (round % 5u);
    }
    CHECK(inside > 50000u && several > 20000u && levels == 31u); /* the shapes weren't all empty */
    CHECK(seconds_refused > 50u && seconds_answered > 100u && within > 50u);
}

/* A comb of 512 teeth over 600,000 points: every second point is in it, so that a job has more pieces than fit into one batch. */
static void large_files_are_counted_in_parts(void)
{
    static struct data d;
    corners = 0u;
    zones = 4u;
    for (uint32_t k = 0u; k < 512u; k++) { /* columns x = 8k: teeth from 8k - 1 to 8k + 1 at y >= 9 on one back */
        const uint32_t x = 1000u + 8u * k;
        add(0u, 0u, 0u, x - 1u, 9u);
        add(0u, 0u, 0u, x - 1u, 900000u);
        add(0u, 0u, 0u, x + 1u, 900000u);
        add(0u, 0u, 0u, x + 1u, 9u);
    }
    add_box(1u, 0u, 0u, 1000u, 1000u, 3000u, 2500u);
    add_box(2u, 0u, 0u, 0u, 0u, 900u, 900u);
    add_box(3u, 0u, 0u, 0u, 0u, UINT32_MAX, UINT32_MAX); /* the last job's last piece ends with the file */
    points = 600000u;
    for (size_t i = 0u; i < points; i++) {
        const uint32_t x = 1000u + 4u * (uint32_t)(i % 1024u), y = 1000u + 4u * (uint32_t)(i / 1024u);
        point[i] = (struct pt_rec){geo_code(x, y), (int64_t)(check_rand() % 700000u)};
    }
    char err[256] = "";
    const int made = make_data(&d, 1, 60u, 0, 0, 1u) == 0 && make_tables(&d, UINT64_C(1) << 30, err) == 0;
    const struct zonal_ask all = {0}, hours = {.every = 3600u}, one = {.has_time = 1, .t0 = 5000, .t1 = 600000, .every = 60u, .zone = "1"};
    const int good = made && right(&d, &all) && right(&d, &hours) && right(&d, &one) && same_again(&d, err);
    /* with little memory it says how much it needs, and that is enough */
    const char *why = NULL;
    struct zones *z = zones_read(d.zone_file, d.zone_size, UINT64_MAX, &why);
    uint64_t need = 0u;
    const int refused = z != NULL && make_and_place(&d, z, "little", 0u, 1u, 5u << 20, err) != 0;
    const char *number = strstr(err, "--mem ");
    if (number != NULL)
        need = strtoull(number + 6, NULL, 10);
    const int enough = need > 5u && make_and_place(&d, z, "little", 0u, 1u, need << 20, err) == 0;
    const int less = need > 5u && make_and_place(&d, z, "less", 0u, 1u, (need - 2u) << 20, err) == 0;
    struct text sets = {0};
    const int two = zones_sets(d.dir_fd, d.name[0], &sets) == 0 && sets.length == 2u * (ZONES_MOST_SET + 1u) &&
                    strcmp(sets.data, "areas") == 0 && strcmp(sets.data + ZONES_MOST_SET + 1u, "little") == 0;
    free(sets.data);
    zones_free(z);
    close_data(&d);
    CHECK(good);
    CHECK(refused && enough && !less);
    CHECK(two); /* what failed left nothing behind */
}

/* 2,048 zones, box after box, that most points are in at once: the lists of zones for a batch's pieces are longer than there is room for. And at 65,536
 * times they are as many numbers as a table may have. */
static void points_in_very_many_zones(void)
{
    enum { ZONES = 2048, WIDTH = 5000, SIDE = 8192 };
    static struct corner box[4 * ZONES];
    static unsigned char file[MOST_FILE];
    static struct data d;
    static uint64_t before[SIDE + 1]; /* points with a smaller x */
    corners = 0u;
    zones = 1u;
    add_box(0u, 0u, 0u, 0u, 0u, 1u, 1u); /* for make_data() */
    memset(before, 0, sizeof before);
    points = 60000u;
    for (size_t i = 0u; i < points; i++) {
        const uint32_t x = (uint32_t)(check_rand() % SIDE);
        point[i] = (struct pt_rec){geo_code(x, (uint32_t)(check_rand() % SIDE)), (int64_t)(i % 7u)};
        before[x + 1u]++;
    }
    for (uint32_t x = 0u; x < SIDE; x++)
        before[x + 1u] += before[x];
    for (uint32_t z = 0u; z < ZONES; z++) {
        const uint32_t x[4] = {z, z + WIDTH - 1u, z + WIDTH - 1u, z}, y[4] = {0u, 0u, SIDE, SIDE};
        for (uint32_t k = 0u; k < 4u; k++)
            box[4u * z + k] = (struct corner){z, 0u, 0u, x[k], y[k]};
    }
    const char *why = "";
    char err[256] = "";
    struct zones *z = zones_read(file, zone_bytes(box, sizeof box / sizeof box[0], ZONES, id_of, name_of, file), UINT64_MAX, &why);
    struct text t = {0};
    int made = z != NULL && make_data(&d, 1, 1u, 0, 0, 1u) == 0 && make_and_place(&d, z, "areas", 0u, 1u, ZONES_OR_MORE, err) == 0;
    if (made)
        d.set = zones_open_set(d.dir_fd, "areas", 1, d.file, 1u, &d.http, err, sizeof err);
    made = d.set != NULL && answer(&d, &(struct zonal_ask){.csv = 1}, &t) == ZONAL_OK;
    text_put(&t, "", 1u);
    const char *line = made ? strchr(t.data, '\n') : NULL;
    uint32_t right_ones = 0u;
    for (uint32_t k = 0u; line != NULL && k < ZONES; k++) {
        const char *end = strchr(line + 1, '\n'), *number = end;
        while (number != NULL && number[-1] != ',')
            number--;
        right_ones += number != NULL && strtoull(number, NULL, 10) == before[k + WIDTH] - before[k];
        line = end;
    }
    const struct zones_result sum = d.sum;
    free(t.data);
    /* A wrong byte at the end of the zones, or of the numbers: only counting again finds it, however long these parts are. */
    char path[128];
    snprintf(path, sizeof path, "%s/part0.gpt2.areas.gpzt", d.folder);
    const int fd = made ? open(path, O_RDWR) : -1;
    unsigned char head[ZTABLE_HEADER] = {0};
    int found = fd >= 0 && pread(fd, head, sizeof head, 0) == (ssize_t)sizeof head &&
                zones_count(z, &d.file[0], ZONES_OR_MORE, NULL, fd, NULL, err, sizeof err) == 0;
    for (size_t part = 72u; found && part <= 96u; part += 24u) { /* where the sections' records say where they begin, and how long they are */
        const off_t last = (off_t)get32(head + part) + (off_t)get32(head + part + 8u) - 1;
        unsigned char byte = 0u;
        found = get32(head + part + 8u) > 8192u && pread(fd, &byte, 1u, last) == 1;
        byte ^= 2u;
        found = found && pwrite(fd, &byte, 1u, last) == 1 && zones_count(z, &d.file[0], ZONES_OR_MORE, NULL, fd, NULL, err, sizeof err) != 0 &&
                strcmp(err, "the table isn't what counting the points again gives") == 0;
        byte ^= 2u;
        found = found && pwrite(fd, &byte, 1u, last) == 1;
    }
    if (fd >= 0)
        close(fd);
    zones_free(z);
    close_data(&d);
    if (!made || !found)
        printf("  %s%s\n", why, err);
    CHECK(made);
    CHECK(found);
    points = 2u;
    point[0] = (struct pt_rec){geo_code(1u, 1u), 0};
    point[1] = (struct pt_rec){geo_code(2u, 2u), 65535};
    for (uint32_t more = 0u; more < 2u; more++) { /* one zone more is too many; else it is only a matter of memory */
        z = zones_read(file, zone_bytes(box, sizeof box / sizeof box[0], ZONES + more, id_of, name_of, file), UINT64_MAX, &why);
        const int refused = z != NULL && make_data(&d, 1, 1u, 0, 0, 1u) == 0 && make_and_place(&d, z, "areas", 0u, 1u, UINT64_C(1) << 20, err) != 0;
        zones_free(z);
        close_data(&d);
        if (!refused || strstr(err, more != 0u ? "2049 zones at 65536 times are too many numbers" : "that needs more memory") == NULL)
            printf("  %u zones: %s\n", ZONES + more, err);
        CHECK(refused && strstr(err, more != 0u ? "2049 zones at 65536 times are too many numbers" : "that needs more memory") != NULL);
    }
    CHECK_EQ_U64(ZONES, right_ones);
    CHECK_EQ_U64(before[ZONES + WIDTH - 1], sum.in_any);
    CHECK(sum.in_several > 40000u);
}

/* Windows as far away and as long as numbers go. */
static void windows_of_any_distance(void)
{
    static struct data d;
    static const struct {
        int64_t epoch;
        uint32_t step;
    } data[] = {{0, 1u}, {-7, 1u}, {1700000040, 60u}, {-1999999999, 1800u}, {-62135596800, 86400u}, {1230768006, 7u}}; /* (the last one's first step ends after -2^63) */
    static const int64_t far = INT64_C(1) << 61;
    corners = 0u;
    zones = 2u;
    add_box(0u, 0u, 0u, 10u, 10u, 600u, 600u);
    add_box(1u, 0u, 0u, 300u, 0u, 900u, 400u);
    points = 1000u;
    for (size_t k = 0u; k < sizeof data / sizeof data[0]; k++) {
        const int64_t step = data[k].step, epoch = data[k].epoch;
        for (size_t i = 0u; i < points; i++)
            point[i] = (struct pt_rec){geo_code((uint32_t)i, (uint32_t)(i / 2u)), epoch + step * (int64_t)(i % 100u)};
        const int64_t starts[] = {INT64_MIN, INT64_MIN + 1, INT64_MIN + step, -INT64_C(2999999998300000000), -far - 1, -1, 0, epoch - 1, epoch, epoch + 1,
                                  epoch + 50 * step, epoch + 99 * step, epoch + 99 * step + 1, far + 1, INT64_MAX - step, INT64_MAX - 1, INT64_MAX};
        char err[256] = "";
        int good = make_data(&d, 1, data[k].step, 0, 0, 1u) == 0 && make_tables(&d, ZONES_OR_MORE, err) == 0;
        for (size_t a = 0u; good && a < sizeof starts / sizeof starts[0]; a++) {
            for (size_t b = 0u; good && b < 2u * sizeof starts / sizeof starts[0]; b++) {
                struct zonal_ask ask = {.has_time = 1, .t0 = starts[a], .t1 = starts[b / 2u], .zone = b % 3u == 0u ? "2" : NULL, .csv = a % 2u != 0u};
                if (b % 2u != 0u && ask.t1 < INT64_MAX - 2 * step) /* also a little longer */
                    ask.t1 += check_rand() % 2u != 0u ? 1 : (int64_t)(check_rand() % (2u * (uint64_t)step));
                if (ask.t1 < ask.t0)
                    continue;
                good = right(&d, &ask);
                const uint64_t steps = ((uint64_t)ask.t1 - (uint64_t)ask.t0) / (uint64_t)step;
                ask.every = (uint64_t)step * (steps / (1u + check_rand() % 9u) + 1u); /* 1 to 10 bins */
                good = good && (ask.every < (uint64_t)step || right(&d, &ask)); /* (that would be 2^64) */
            }
        }
        close_data(&d);
        if (!good)
            printf("  epoch %" PRId64 ", step %" PRId64 " %s\n", epoch, step, err);
        CHECK(good);
    }
}

static void questions_that_cannot_be_answered(void)
{
    static struct data d;
    corners = 0u;
    zones = 5u;
    add_box(0u, 0u, 0u, 10u, 10u, 200u, 200u);
    points = 1000u;
    for (size_t i = 0u; i < points; i++)
        point[i] = (struct pt_rec){geo_code((uint32_t)i, (uint32_t)i), 1000 + 60 * (int64_t)(i % 65u) * 1000};
    char err[256] = "";
    enum zonal_status got[11];
    const struct zonal_ask asks[11] = {{.zone = "6"}, {.zone = ""}, {.zone = "1 "}, {.every = 90u}, {.every = 1u}, {.every = UINT64_MAX / 60u * 60u},
                                       {.every = 60u}, {.every = 120u}, {.has_time = 1, .t0 = INT64_MIN, .t1 = INT64_MAX, .every = 60u},
                                       {.has_time = 1, .t0 = INT64_MIN, .t1 = INT64_MAX}, {.every = 60u, .zone = "1"}};
    int made = make_data(&d, 1, 60u, 0, 0, 1u) == 0 && make_tables(&d, UINT64_C(1) << 30, err) == 0;
    for (size_t i = 0u; made && i < 11u; i++) {
        struct text t = {0};
        got[i] = answer(&d, &asks[i], &t);
        made = got[i] == ZONAL_OK || t.length == 0u;
        free(t.data);
    }
    const int one_bin = made && right(&d, &asks[5]);
    close_data(&d);
    CHECK(made);
    CHECK(got[0] == ZONAL_NO_ZONE && got[1] == ZONAL_NO_ZONE && got[2] == ZONAL_NO_ZONE);
    CHECK(got[3] == ZONAL_BAD_EVERY && got[4] == ZONAL_BAD_EVERY);
    CHECK(got[5] == ZONAL_OK && one_bin); /* longer than all times together */
    CHECK(got[6] == ZONAL_TOO_MANY); /* 64,001 steps of five zones: 320,005 numbers */
    CHECK(got[7] == ZONAL_OK && got[8] == ZONAL_TOO_MANY && got[9] == ZONAL_OK);
    CHECK(got[10] == ZONAL_OK); /* one zone's 64,001 */

    static struct data plain;
    enum zonal_status has = ZONAL_OK, every = ZONAL_OK;
    made = make_data(&plain, 0, 0u, 0, 0, 1u) == 0 && make_tables(&plain, UINT64_C(1) << 30, err) == 0;
    if (made) {
        struct text t = {0};
        has = answer(&plain, &(struct zonal_ask){.has_time = 1, .t1 = 5}, &t);
        every = answer(&plain, &(struct zonal_ask){.every = 60u}, &t);
        free(t.data);
    }
    close_data(&plain);
    CHECK(made && has == ZONAL_NO_TIME && every == ZONAL_NO_TIME);
}

/* ---- Files that are wrong ---- */

static int readable(const unsigned char *f, size_t size)
{
    const char *why = NULL;
    struct zones *z = zones_read(f, size, UINT64_MAX, &why);
    zones_free(z);
    return z != NULL;
}

static void two_zones(void)
{
    corners = 0u;
    zones = 3u;
    add_box(0u, 0u, 0u, 10u, 10u, 200u, 200u);
    add_box(0u, 0u, 1u, 50u, 50u, 100u, 100u);
    add_box(1u, 0u, 0u, 0u, 0u, UINT32_MAX, 30u);
    add_box(1u, 1u, 0u, 300u, 300u, 400u, 400u);
}

static void broken_zones_are_refused(void)
{
    static unsigned char good[MOST_FILE], bad[MOST_FILE];
    two_zones();
    const size_t size = encode(good);
    CHECK(readable(good, size));
    for (size_t bit = 0u; bit < 8u * size; bit++) {
        memcpy(bad, good, size);
        bad[bit / 8u] ^= (unsigned char)(1u << (bit % 8u));
        CHECK(!readable(bad, size));
    }
    for (size_t cut = 0u; cut < size; cut++)
        CHECK(!readable(good, cut));

    /* The same with right checksums. Zones 1, 2 and 3 have the names "", "Bronx" and "\"Zo\\ne\", 7"; behind them the shapes begin. */
    const size_t names = get32(good + 28), shapes = 64u + names;
    const struct {
        size_t at;
        unsigned char is, becomes;
    } changes[] = {
        {0u, 'G', 'g'}, {7u, '1', '2'}, {8u, 1u, 2u}, {9u, 0u, 1u}, {44u, 0u, 1u}, {59u, 0u, 1u}, /* magic, version, bytes that are 0 */
        {12u, 3u, 2u}, {12u, 3u, 4u}, {12u, 3u, 0u}, {13u, 0u, 16u},                              /* zones: 2, 4, 0, 4,099 */
        {16u, 3u, 2u}, {16u, 3u, 4u}, {20u, 4u, 3u}, {20u, 4u, 5u}, {24u, 16u, 15u}, {24u, 16u, 17u}, /* polygons, rings, corners */
        {28u, 0u, 0u}, {32u, 0u, 0u},                                                             /* sizes: one more, see below */
        {64u, 1u, 0u}, {64u, 1u, 2u}, {65u, '1', 0x1fu}, {65u, '1', 0x7fu}, {65u, '1', 0x80u}, {65u, '1', 0xffu}, /* an id */
        {shapes, 1u, 0u}, {shapes, 1u, 2u}, {shapes + 1u, 2u, 1u}, {shapes + 1u, 2u, 3u}, {shapes + 2u, 4u, 3u}, {shapes + 2u, 4u, 5u},
    };
    for (size_t i = 0u; i < sizeof changes / sizeof changes[0]; i++) {
        memcpy(bad, good, size);
        if (changes[i].at == 28u || changes[i].at == 32u) {
            put_le(bad + changes[i].at, get32(bad + changes[i].at) + 1u, 4u);
            put_le(bad + 60, crc32(0u, bad, 60u), 4u);
        } else {
            CHECK_EQ_U64(changes[i].is, bad[changes[i].at]);
            bad[changes[i].at] = changes[i].becomes;
            if (changes[i].at < 60u)
                put_le(bad + 60, crc32(0u, bad, 60u), 4u);
            else
                seal_zones(bad, size);
        }
        if (readable(bad, size))
            printf("  change %zu at byte %zu\n", i, changes[i].at);
        CHECK(!readable(bad, size));
    }
    /* More bytes behind the last number, and between the names and the shapes. */
    memcpy(bad, good, size);
    bad[size] = 0u;
    put_le(bad + 32, get32(bad + 32) + 1u, 4u);
    seal_zones(bad, size + 1u);
    CHECK(!readable(bad, size + 1u));
    memcpy(bad, good, shapes);
    bad[shapes] = 0u;
    memcpy(bad + shapes + 1u, good + shapes, size - shapes);
    put_le(bad + 28, names + 1u, 4u);
    seal_zones(bad, size + 1u);
    CHECK(!readable(bad, size + 1u));

    /* A ring of two corners, and places beyond the world's edges. */
    for (unsigned kind = 0u; kind < 4u; kind++) {
        corners = 0u;
        zones = 1u;
        add(0u, 0u, 0u, kind == 1u ? UINT32_MAX : 5u, kind == 2u ? UINT32_MAX : 5u);
        add(0u, 0u, 0u, 9u, 9u);
        if (kind > 0u)
            add(0u, 0u, 0u, 9u, 20u);
        const size_t n = encode(bad);
        CHECK(readable(bad, n) == (kind > 0u));
        if (kind == 0u)
            continue;
        const size_t first = 64u + get32(bad + 28) + 3u;
        size_t at = first; /* the first corner's x, and y if kind is 2 */
        if (kind == 2u)
            at++;
        if (kind == 3u) { /* below 0: 5 is 10, -5 is 9 */
            CHECK_EQ_U64(10u, bad[at]);
            bad[at] = 9u;
        } else { /* 2^32 - 1 is fe ff ff ff 1f; one more is 80 80 80 80 20 */
            CHECK(bad[at] == 0xfeu && bad[at + 4u] == 0x1fu);
            memcpy(bad + at, "\x80\x80\x80\x80\x20", 5u);
        }
        seal_zones(bad, n);
        CHECK(!readable(bad, n));
    }
}

/* A file with these bytes, that is open and has no name any more. */
static int file_of(const unsigned char *bytes, size_t size)
{
    char path[] = "/tmp/gpstiles_ut_ztable_XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0)
        return -1;
    unlink(path);
    return pwrite(fd, bytes, size, 0) == (ssize_t)size ? fd : -1;
}

/* What a table with these bytes says to a question: its text's CRC-32 in *crc; 0, or 1 if it is refused, or 2 if it can't be opened. */
static int ask_bytes(const unsigned char *bytes, size_t size, const struct zonal_ask *ask, uint32_t *crc)
{
    struct ztable *t = NULL;
    const int fd = file_of(bytes, size);
    const enum ztable_status status = ztable_open(fd, size, 1, &t);
    if (status != ZTABLE_OK) {
        close(fd);
        return status == ZTABLE_NOT_ONE ? 2 : 3;
    }
    struct text out = {0};
    const enum zonal_status said = zonal_answer((const struct ztable *const *)&t, 1u, "data", "areas", ask, &out);
    *crc = said == ZONAL_OK ? (uint32_t)crc32(0u, (const unsigned char *)out.data, (uInt)out.length) : 0u;
    free(out.data);
    ztable_close(t);
    return said == ZONAL_OK ? 0 : said == ZONAL_CORRUPT ? 1 : 3;
}

/* A row's last 4 bytes are the CRC-32 of the data's fingerprint, the zones' header's CRC-32 and the row. */
static void seal_row(const unsigned char *f, unsigned char *row, size_t row_size)
{
    put_le(row + row_size - 4u, crc32(crc32(crc32(0u, f + 16, 16u), f + 572, 4u), row, (uInt)(row_size - 4u)), 4u);
}

/* One of zone 1's points is in zone 0 instead, in the last row and under right checksums: numbers that points could have. */
static void lie(unsigned char *f, size_t size, size_t row_size, uint32_t blocks)
{
    unsigned char *last = f + size - row_size;
    const size_t rows = size - (blocks + 1u) * row_size;
    put_le(last + 16u + 8u * 3u, get32(last + 16u + 8u * 3u) + 1u, 4u);
    put_le(last + 16u + 8u * 4u, get32(last + 16u + 8u * 4u) - 1u, 4u);
    seal_row(f, last, row_size);
    put_le(f + 116, crc32(0u, f + rows, (uInt)(size - rows)), 4u);
    put_le(f + 508, crc32(0u, f, 508u), 4u);
}

static void damaged_tables_give_no_wrong_numbers(void)
{
    static struct data d;
    two_zones();
    points = 3000u;
    for (size_t i = 0u; i < points; i++)
        point[i] = (struct pt_rec){geo_code((uint32_t)(check_rand() % 450u), (uint32_t)(check_rand() % 450u)), 7 + (int64_t)(check_rand() % 200u)};
    char err[256] = "", path[128];
    static unsigned char good[MOST_FILE], bad[MOST_FILE];
    size_t size = 0u;
    const int made = make_data(&d, 1, 1u, 0, 0, 1u) == 0 && make_tables(&d, UINT64_C(1) << 30, err) == 0;
    snprintf(path, sizeof path, "%s/part0.gpt2.areas.gpzt", d.folder);
    FILE *f = fopen(path, "rb");
    if (f != NULL) {
        size = fread(good, 1u, sizeof good, f);
        fclose(f);
    }
    const size_t zone_size = d.zone_size, names = get32(d.zone_file + 28);
    struct text shapes_out = {0};
    const int same_shapes = made && ztable_zones(d.set->table[0], &shapes_out) == ZONAL_OK && shapes_out.length == zone_size &&
                            memcmp(shapes_out.data, d.zone_file, zone_size) == 0;
    free(shapes_out.data);
    char found[256] = "";
    int lied = 0, noticed = 0;
    if (made && size > 1500u) {
        const struct zonal_ask all = {0};
        memcpy(bad, good, size);
        lie(bad, size, 24u + 8u * 6u, 4u);
        ztable_close(d.set->table[0]);
        d.set->table[0] = NULL;
        const int fd = file_of(bad, size);
        if (ztable_open(fd, size, 1, &d.set->table[0]) == ZTABLE_OK) {
            struct text t = {0};
            lied = answer(&d, &all, &t) == ZONAL_OK; /* nothing in the file shows it, */
            free(t.data);
            noticed = !same_again(&d, found); /* only the points do */
        } else {
            close(fd);
        }
    }
    close_data(&d);
    CHECK(same_shapes && lied && noticed);
    CHECK(strcmp(found, "the table isn't what counting the points again gives") == 0);
    if (!made || size < 1500u || size > 8000u)
        printf("  %s: %zu bytes\n", err, size);
    CHECK(made && size >= 1500u && size <= 8000u);

    const struct zonal_ask each = {.every = 1u};
    uint32_t right_crc = 0u, crc = 0u;
    CHECK(ask_bytes(good, size, &each, &right_crc) == 0);
    const size_t shapes = 512u + 64u + names, blocks = 512u + zone_size, row_size = 24u + 8u * 6u, rows = size - 5u * row_size;
    for (size_t i = 0u; i < size; i++) {
        memcpy(bad, good, size);
        bad[i] ^= (unsigned char)(1u << (check_rand() % 8u));
        const int said = ask_bytes(bad, size, &each, &crc);
        const int unread = i >= shapes && i < blocks; /* the zones' corners aren't needed for an answer */
        if (said != (unread ? 0 : i < shapes ? 2 : 1) || (unread && crc != right_crc))
            printf("  byte %zu: %d\n", i, said);
        CHECK(said == (unread ? 0 : i < shapes ? 2 : 1));
        CHECK(!unread || crc == right_crc);
    }
    for (size_t cut = 0u; cut < size; cut += 1u + cut / 40u)
        CHECK(ask_bytes(good, cut, &each, &crc) == 2);
    memcpy(bad, good, size);
    CHECK(ask_bytes(bad, size + 1u, &each, &crc) == 2); /* a byte more */

    /* Headers that say something impossible, under right checksums. The steps are 0 to 199. */
    static const struct {
        size_t at, bytes;
        uint64_t value;
    } headers[] = {
        {172u, 4u, 200u}, {176u, 4u, 65536u}, {176u, 4u, 256u}, {176u, 4u, 100u}, /* first after last; last too large; a row more or fewer */
        {180u, 4u, 2u}, {180u, 4u, 4u}, {180u, 4u, 5000u},                        /* zones */
        {80u, 8u, 63u}, {80u, 8u, UINT32_MAX}, {104u, 8u, UINT64_MAX - 2000u},    /* the sections' sizes */
        {168u, 4u, 0u},                                                           /* no times */
        {12u, 4u, 0u}, {60u, 4u, 1u}, {188u, 4u, 1u}, {504u, 4u, 1u}, {8u, 4u, 2u}, {56u, 4u, 4u}, {136u, 4u, 1u},
    };
    for (size_t i = 0u; i < sizeof headers / sizeof headers[0]; i++) {
        memcpy(bad, good, size);
        put_le(bad + headers[i].at, headers[i].value, headers[i].bytes);
        put_le(bad + 508, crc32(0u, bad, 508u), 4u);
        CHECK(ask_bytes(bad, size, &each, &crc) == 2);
    }

    /* Rows and blocks. */
    const size_t second = rows + row_size;
    const uint32_t block_size = get32(good + second + 8u);
    const size_t block = get32(good + second);
    CHECK(block > blocks && block + block_size < rows && block_size > 100u);
    static const struct {
        size_t at, bytes;
        int64_t add;
    } wrong_rows[] = {{0u, 8u, 1}, {0u, 8u, -100000}, {0u, 8u, 100000}, {0u, 8u, INT64_MAX}, {8u, 4u, 1}, {8u, 4u, -1}, {8u, 4u, INT32_MAX}, {12u, 4u, 1}, {64u, 4u, 1}};
    for (size_t i = 0u; i < sizeof wrong_rows / sizeof wrong_rows[0]; i++) {
        memcpy(bad, good, size);
        unsigned char *p = bad + second + wrong_rows[i].at;
        uint64_t v = 0u;
        for (size_t k = 0u; k < wrong_rows[i].bytes; k++)
            v |= (uint64_t)p[k] << (8u * k);
        put_le(p, v + (uint64_t)wrong_rows[i].add, wrong_rows[i].bytes);
        seal_row(bad, bad + second, row_size);
        CHECK(ask_bytes(bad, size, &each, &crc) == 1);
    }
    /* Other rows in the place of the second: its number says so. */
    memcpy(bad, good, size);
    memcpy(bad + second, good + second + row_size, row_size);
    CHECK(ask_bytes(bad, size, &each, &crc) == 1);
    /* Totals that no points can give, under right checksums, seen by a window that reads nothing else: two rows, or one, or a block's beginning.
     * Zones 1 and 2 overlap, there is nothing in zone 3, and there are 3,000 points: that is the last row's first total. */
    static const struct {
        unsigned row, column, as_row, as_column; /* this total becomes that one, */
        int add;                                 /* and so much more */
        int from, to;                            /* the window's steps */
        const char *zone;
    } impossible[] = {
        {1u, 0u, 4u, 0u, 1, 0, 63, NULL},   /* more points than there are, */
        {0u, 0u, 4u, 0u, 0, 0, 31, NULL},   /* also behind a step inside a block */
        {2u, 0u, 1u, 0u, -1, 64, 127, NULL}, /* fewer than before */
        {1u, 3u, 1u, 1u, 1, 0, 63, "1"},    /* in one zone more than in any */
        {1u, 2u, 1u, 1u, 1, 0, 63, "1"},    /* in several more than in any */
        {1u, 1u, 1u, 1u, 1, 0, 63, NULL},   /* one is in a zone, but in none of them */
        {1u, 2u, 1u, 2u, -1, 0, 63, NULL},  /* one is in two zones, but not in several */
    };
    const int64_t begin = 7;
    for (size_t i = 0u; i < sizeof impossible / sizeof impossible[0]; i++) {
        const struct zonal_ask ask = {.has_time = 1, .t0 = begin + impossible[i].from, .t1 = begin + impossible[i].to, .zone = impossible[i].zone};
        const unsigned char *as = good + rows + impossible[i].as_row * row_size + 16u + 8u * impossible[i].as_column;
        memcpy(bad, good, size);
        CHECK(ask_bytes(bad, size, &ask, &crc) == 0);
        unsigned char *row = bad + rows + impossible[i].row * row_size;
        put_le(row + 16u + 8u * impossible[i].column, get32(as) + (uint32_t)impossible[i].add, 4u);
        seal_row(bad, row, row_size);
        const int said = ask_bytes(bad, size, &ask, &crc);
        if (said != 1)
            printf("  impossible totals %zu: %d\n", i, said);
        CHECK(said == 1);
    }
    /* A window in which no step begins reads nothing. */
    memcpy(bad, good, size);
    memset(bad + rows, 0xa5, size - rows);
    const struct zonal_ask none = {.has_time = 1, .t0 = begin + 50, .t1 = begin + 49}, one = {.has_time = 1, .t0 = begin + 50, .t1 = begin + 50};
    CHECK(ask_bytes(bad, size, &none, &crc) == 0 && ask_bytes(bad, size, &one, &crc) == 1);

    /* Blocks with a wrong number of numbers, or with numbers that mean nothing. */
    for (unsigned kind = 0u; kind < 5u; kind++) {
        memcpy(bad, good, size);
        unsigned char *b = bad + block;
        uint32_t n = block_size;
        if (kind == 0u)
            n--; /* the last number is missing */
        else if (kind == 1u)
            put_le(bad + second + 8u, ++n, 4u); /* one more, that is the next block's first */
        else if (kind == 2u)
            b[0] = 0u; /* a count of 0 */
        else if (kind == 3u)
            b[0] = 1u; /* no zeros */
        else
            memcpy(b, "\x81\x80\x04", 3u); /* 32,768 zeros */
        put_le(bad + second + 8u, n, 4u);
        put_le(bad + second + 12u, crc32(0u, b, n), 4u);
        seal_row(bad, bad + second, row_size);
        CHECK(ask_bytes(bad, size, &each, &crc) == 1);
    }
}

static int open_files(void)
{
    int n = 0;
    for (int fd = 0; fd < 256; fd++)
        n += fcntl(fd, F_GETFD) >= 0;
    return n;
}

static void tables_of_other_data_are_refused(void)
{
    static struct data d;
    char err[256] = "", from[160], to[160];
    two_zones();
    points = 400u;
    for (size_t i = 0u; i < points; i++)
        point[i] = (struct pt_rec){geo_code((uint32_t)i, (uint32_t)i), (int64_t)(i % 2u) * 65536 + (int64_t)i};
    const char *reason[4] = {"", "", "", ""};
    static char said[4][256];
    int made = make_data(&d, 1, 1u, 1, 0, 2u) == 0 && make_tables(&d, UINT64_C(1) << 30, err) == 0;
    const struct zonal_ask all = {0};
    made = made && right(&d, &all);
    const int before = open_files();
    int after = before;
    /* the first file's table in the place of the second's; then one of other zones; then none; then a folder */
    for (unsigned k = 0u; made && k < 4u; k++) {
        const char *why = NULL;
        snprintf(from, sizeof from, "%s/part0.gpt2.areas.gpzt", d.folder);
        snprintf(to, sizeof to, "%s/part1.gpt2.areas.gpzt", d.folder);
        (void)unlink(to);
        if (k == 0u) {
            made = link(from, to) == 0;
        } else if (k == 1u) {
            corners -= 4u;
            unsigned char *other = malloc(MOST_FILE);
            const size_t size = other != NULL ? encode(other) : 0u;
            struct zones *z = other != NULL ? zones_read(other, size, UINT64_MAX, &why) : NULL;
            made = z != NULL && make_and_place(&d, z, "areas", 1u, 1u, UINT64_C(1) << 30, err) == 0;
            zones_free(z);
            free(other);
        } else if (k == 3u) {
            made = mkdir(to, 0700) == 0;
        }
        struct zones_set *s = zones_open_set(d.dir_fd, "areas", 1, d.file, 2u, &d.http, said[k], sizeof said[k]);
        reason[k] = s != NULL ? "taken" : d.http != 404 ? "a server's fault" : said[k];
        zones_close_set(s);
        if (k == 3u)
            (void)rmdir(to);
        after = open_files() > after ? open_files() : after;
    }
    close_data(&d);
    CHECK(made);
    CHECK(after == before);
    CHECK(strcmp(reason[0], "part1.gpt2.areas.gpzt was made from other data: gpstiles zones makes it again") == 0);
    CHECK(strcmp(reason[1], "part1.gpt2.areas.gpzt was made from other zones than the first: gpstiles zones makes them again") == 0);
    CHECK(strcmp(reason[2], "part1.gpt2.areas.gpzt isn't there: gpstiles zones makes it") == 0);
    CHECK(strcmp(reason[3], "part1.gpt2.areas.gpzt isn't a table that this program can read") == 0);
}

/* A file whose header says, under a right checksum, that its first point is `later` seconds after the real one can't be opened. zones_count() relies on it:
 * it has no room for points at times that the file says it doesn't have. */
static void points_before_the_files_first_time(void)
{
    static struct data d;
    enum tilefile_status opened[3] = {TILEFILE_OPEN_ERROR, TILEFILE_OPEN_ERROR, TILEFILE_OPEN_ERROR};
    two_zones();
    points = 2000u;
    for (size_t i = 0u; i < points; i++)
        point[i] = (struct pt_rec){geo_code((uint32_t)(i % 400u), (uint32_t)(i % 400u)), 1000 + (int64_t)(i / 4u)};
    int made = make_data(&d, 1, 1u, 1, 0, 1u) == 0;
    char path[128];
    snprintf(path, sizeof path, "%s/%s", d.folder, d.name[0]);
    const int fd = open(path, O_RDWR);
    unsigned char h[512];
    made = made && fd >= 0 && pread(fd, h, sizeof h, 0) == (ssize_t)sizeof h;
    for (unsigned k = 0u; made && k < 3u; k++) { /* as it is; a second later, and there are points then, too; 149 seconds after that */
        struct tilefile tf;
        put_le(h + 396, get32(h + 396) + (k == 0u ? 0u : k == 1u ? 1u : 149u), 8u);
        put_le(h + 16, 0u, 4u);
        put_le(h + 16, crc32(0u, h, (uInt)sizeof h), 4u);
        made = pwrite(fd, h, sizeof h, 0) == (ssize_t)sizeof h;
        opened[k] = tilefile_open(path, &tf);
        if (opened[k] == TILEFILE_OK)
            tilefile_close(&tf);
    }
    if (fd >= 0)
        close(fd);
    close_data(&d);
    CHECK(made);
    CHECK(opened[0] == TILEFILE_OK && opened[1] == TILEFILE_CORRUPT && opened[2] == TILEFILE_CORRUPT);
}

static void only_plain_text_is_text(void)
{
    static const char *const good[] = {"", "a b~", "\xc2\xa0", "\xdf\xbf", "\xe0\xa0\x80", "\xed\x9f\xbf", "\xee\x80\x80", "\xef\xbf\xbf", "\xf0\x90\x80\x80", "\xf4\x8f\xbf\xbf"};
    static const char *const bad[] = {"\x01", "a\n", "\x7f", "\xc2\x80", "\xc2\x9f", "\x80", "\xbf", "\xc0\xaf", "\xc1\xbf", "\xc3", "\xc3(", "\xe0\x9f\xbf", "\xe2\x82", "\xe2(\xa1", "\xc3\xc3", "\xe2\x82\xc2",
                                      "\xe2\x82(", "\xed\xa0\x80", "\xf0\x8f\xbf\xbf", "\xf0\x9f\x97", "\xf4\x90\x80\x80", "\xf5\x80\x80\x80", "\xff"};
    for (size_t i = 0u; i < sizeof good / sizeof good[0]; i++) {
        CHECK(text_is_plain(good[i], strlen(good[i])));
        for (size_t n = 1u; i >= 2u && n < strlen(good[i]); n++) /* the text ends within a character, though that goes on behind it */
            CHECK(!text_is_plain(good[i], n));
    }
    for (size_t i = 0u; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(!text_is_plain(bad[i], strlen(bad[i])));
    CHECK(!text_is_plain("a\0b", 3u));
}

/* A single zone that is a zigzag line of so many corners that the file has 16 MiB; with a name longer by a letter it has a byte more. */
static void the_largest_file_of_zones(void)
{
    const size_t many = (ZONES_MOST_BYTES - 74u) / 2u;
    unsigned char *f = calloc(1u, ZONES_MOST_BYTES + 1u);
    CHECK(f != NULL);
    for (size_t more = 0u; more < 2u; more++) {
        size_t at = 64u;
        at += put_name(f + at, "1");
        at += put_name(f + at, more != 0u ? "ab" : "a");
        const size_t named = at - 64u;
        at += put_leb(f + at, 1u);
        at += put_leb(f + at, 1u);
        at += put_leb(f + at, many);
        for (size_t i = 0u; i < many; i++) { /* x goes to and fro by 1, y always on by 1 */
            f[at++] = (unsigned char)(2u - i % 2u * (i > 1u));
            f[at++] = (unsigned char)(i == 0u ? 0u : 2u);
        }
        CHECK_EQ_U64(at, ZONES_MOST_BYTES + more);
        memcpy(f, "GPSZONE1\1\0\0", 12u);
        const size_t head[] = {1u, 1u, 1u, many, named, at - 64u - named};
        for (size_t i = 0u; i < sizeof head / sizeof head[0]; i++)
            put_le(f + 12u + 4u * i, head[i], 4u);
        seal_zones(f, at);
        const char *why = NULL;
        struct zones *z = zones_read(f, at, UINT64_MAX, &why);
        CHECK((z != NULL) == (more == 0u));
        CHECK(more == 0u || strcmp(why, "not a zones file (.gpzone) that this program can read") == 0);
        zones_free(z);
    }
    free(f);
}

const struct check_case zones_cases[] = {
    {"counts_like_a_look_at_every_edge",
     "a point beside, on or at the end of a zone's edge counted wrongly, a hole or an island ignored, a point counted twice because two polygons of a zone lie on each other, a zone at the world's corner turned inside out, or a number in the wrong step, bin or zone (step 48)",
     counts_like_a_look_at_every_edge},
    {"large_files_are_counted_in_parts",
     "points lost or counted twice where two jobs or two batches meet, too much memory taken in silence, or a wrong --mem recommended (step 48)",
     large_files_are_counted_in_parts},
    {"points_in_very_many_zones",
     "a write beyond a list's end, or points lost, where many zones lie on each other (step 48)",
     points_in_very_many_zones},
    {"windows_of_any_distance",
     "a window far from the data that lacks bins or gets those of another time, because a number of steps was cut short or a sum went over 2^63 (step 48)",
     windows_of_any_distance},
    {"questions_that_cannot_be_answered",
     "numbers for a zone that isn't there, for bins that don't fit the data's steps, for times that the data don't have, or an answer of any size (step 48)",
     questions_that_cannot_be_answered},
    {"broken_zones_are_refused",
     "a damaged or badly written .gpzone read anyway: other areas than those that were drawn, or a read beyond its end (step 48)",
     broken_zones_are_refused},
    {"the_largest_file_of_zones",
     "a file that zones.py could still write is refused, or one is taken that is too large for the browser reader (step 48)",
     the_largest_file_of_zones},
    {"damaged_tables_give_no_wrong_numbers",
     "a changed bit in a .gpzt that turns into a wrong number of points, or a crash on a table that lies about itself (step 48)",
     damaged_tables_give_no_wrong_numbers},
    {"tables_of_other_data_are_refused",
     "the numbers of yesterday's data, or of other zones, shown for today's (step 48)",
     tables_of_other_data_are_refused},
    {"points_before_the_files_first_time",
     "a file taken whose points are at times that it says it doesn't have: its zones would be counted anywhere in memory (step 48)",
     points_before_the_files_first_time},
    {"only_plain_text_is_text",
     "a name with control characters or broken UTF-8 that ends up in JSON, CSV or a terminal (step 48)",
     only_plain_text_is_text},
};
const size_t zones_cases_count = sizeof zones_cases / sizeof zones_cases[0];
