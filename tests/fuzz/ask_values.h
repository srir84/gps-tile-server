/* ask_values.h: random questions about the values that a .gpt2's points have (step 50) and about its tracks (step 51), answered by src/measure.c and by plain loops over all
 * points. Part of fuzz_gpt2.c.
 * catches: a sum, a least or a largest value of other points than the ones that count; a name that is counted twice or not at all; a point in another group, pixel or span of
 * time; a condition that lets the wrong ones through; a track that lacks a point, or has them in another order; answers that depend on the order in which the points are read;
 * and whatever a damaged list, page or block makes these questions do. */
#ifndef ASK_VALUES_H
#define ASK_VALUES_H

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "columns.h"
#include "geo.h"
#include "gpt2.h"
#include "measure.h"
#include "tilefile.h"
#include "values.h"
#include "wm.h"

#define ASK_POINTS 16384u /* files with more points aren't compared */

/* All points of a file, in its order: where they are, when, as the file knows it, and their values, all columns of a point in one number. */
struct all_points {
    uint64_t n;
    const uint64_t *codes, *values; /* values: NULL in a damaged file, of which nothing is known */
    const int64_t *times;
    int64_t first, last;
    const struct columns *columns;
    const struct column *who; /* the category that the tracks are ordered by, or NULL: the file has none */
};

static uint64_t ask_state;

static uint64_t ask_below(uint64_t n)
{
    ask_state = ask_state * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
    return (ask_state >> 20) % n;
}

/* A condition: a column's numbers from lo to hi, or of a category only these two, or any; and with `none` the points without a value, too. */
struct condition {
    const struct column *column;
    int none, any;
    uint32_t lo, hi; /* 0: no number */
};

static int lets_through(const struct condition *c, uint64_t values)
{
    const uint32_t x = column_number(c->column, values);
    if (x == 0u)
        return c->none;
    return c->any || x == c->lo || x == c->hi || (!c->column->category && c->lo != 0u && x > c->lo && x < c->hi);
}

static uint32_t some_number(const struct all_points *all, const struct column *c)
{
    return all->values != NULL ? column_number(c, all->values[ask_below(all->n)]) : (uint32_t)ask_below((uint64_t)column_most(c) + 1u);
}

static size_t add_value(const struct column *c, uint32_t number, char *out)
{
    size_t size, n = 0u;
    if (!c->category)
        return decimal_text(c->lowest + (int64_t)number - 1, c->decimals, out);
    const char *const name = column_text(c, number, &size);
    const uint64_t plain = size == 3u && memcmp(name, "any", 3u) == 0 ? 0u : ask_below(3u); /* that name must be told apart from the word for all of them */
    for (size_t i = 0u; i < size; i++) {
        if (plain != 0u && strchr("%,;", name[i]) == NULL && (plain == 1u || ask_below(2u) != 0u))
            out[n++] = name[i];
        else
            n += (size_t)snprintf(out + n, 4u, "%%%02X", (unsigned)(unsigned char)name[i]);
    }
    return n;
}

#define CONDITION_TEXT (COLUMN_NAME + 2u * 3u * COLUMN_TEXT + 2u * DECIMAL_TEXT + 8u)

/* One that some of the points meet, and what it is called in a question. */
static size_t some_condition(struct condition *c, const struct column *column, const struct all_points *all, char *out)
{
    const uint32_t a = some_number(all, column), b = some_number(all, column);
    const uint64_t kind = ask_below(8u);
    *c = (struct condition){.column = column, .none = a == 0u || b == 0u || kind == 0u, .any = kind == 1u, .lo = a < b ? a : b, .hi = a < b ? b : a};
    c->lo = c->lo == 0u ? c->hi : c->lo;
    size_t n = (size_t)snprintf(out, COLUMN_NAME + 2u, "%s:", column->name);
    if (c->none && (c->any || c->hi != 0u))
        out[n++] = ',';
    if (c->any) {
        memcpy(out + n, "any", 3u);
        return n + 3u;
    }
    if (c->hi == 0u)
        return n;
    const int from_below = !column->category && kind == 2u, to_above = !column->category && kind == 3u;
    c->lo = from_below ? 1u : c->lo;
    c->hi = to_above ? column->most : c->hi;
    n += from_below ? 0u : add_value(column, c->lo, out + n);
    if (column->category)
        out[n++] = ',';
    else
        out[n++] = '.', out[n++] = '.';
    return n + (to_above ? 0u : add_value(column, c->hi, out + n));
}

/* A question, and which points it means. */
struct asked {
    struct measure ask;
    struct condition where[3];
    uint32_t conditions;
    const struct column *of, *by;
    int64_t begin; /* of the first span of time */
    char text[3u * (CONDITION_TEXT + 1u)];
};

static int is_meant(const struct asked *q, const struct all_points *all, uint64_t i)
{
    uint32_t x, y;
    geo_split(all->codes[i], &x, &y);
    int in = !q->ask.has_time || (all->times[i] >= q->ask.t0 && all->times[i] <= q->ask.t1);
    if (q->ask.box != NULL)
        in = in && x >= q->ask.box->x0 && x <= q->ask.box->x1 && y >= q->ask.box->y0 && y <= q->ask.box->y1;
    else
        in = in && (uint64_t)x << q->ask.zoom >> 32 == q->ask.x && (uint64_t)y << q->ask.zoom >> 32 == q->ask.y;
    for (uint32_t k = 0u; in && k < q->conditions; k++)
        in = lets_through(&q->where[k], all->values[i]);
    return in;
}

/* What the points add up to that a question means, group by group. */
static struct {
    uint64_t points[MEASURE_GROUPS], with[MEASURE_GROUPS], sum[MEASURE_GROUPS];
    uint32_t least[MEASURE_GROUPS], most[MEASURE_GROUPS];
} right;
static uint64_t pixels[MEASURE_GROUPS];

static uint32_t group_of(const struct asked *q, const struct all_points *all, uint64_t i)
{
    uint32_t x, y;
    if (q->by != NULL)
        return column_number(q->by, all->values[i]);
    if (q->ask.every != 0u)
        return (uint32_t)((uint64_t)(all->times[i] - q->begin) / q->ask.every);
    if (q->ask.box != NULL)
        return 0u;
    geo_split(all->codes[i], &x, &y);
    return (uint32_t)(((uint64_t)y << q->ask.zoom >> 24 & 255u) * 256u + ((uint64_t)x << q->ask.zoom >> 24 & 255u));
}

static int by_size(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

/* For a column of names `sum` is how many different ones there are. */
static uint64_t add_up(const struct asked *q, const struct all_points *all, uint32_t groups)
{
    static uint64_t names[ASK_POINTS]; /* a group and a name in it, for each point */
    uint64_t meant = 0u;
    size_t n = 0u;
    memset(right.points, 0, groups * sizeof right.points[0]);
    memset(right.with, 0, groups * sizeof right.with[0]);
    memset(right.sum, 0, groups * sizeof right.sum[0]);
    memset(right.least, 0xFF, groups * sizeof right.least[0]);
    memset(right.most, 0, groups * sizeof right.most[0]);
    for (uint64_t i = 0u; i < all->n; i++) {
        if (!is_meant(q, all, i))
            continue;
        const uint32_t g = group_of(q, all, i), number = q->of != NULL ? column_number(q->of, all->values[i]) : 0u;
        if (g >= groups)
            abort();
        meant++;
        right.points[g]++;
        if (number != 0u) {
            right.with[g]++;
            if (q->of->category)
                names[n++] = (uint64_t)g << 32 | number;
            else
                right.sum[g] += number;
            right.least[g] = number < right.least[g] ? number : right.least[g];
            right.most[g] = number > right.most[g] ? number : right.most[g];
        }
    }
    qsort(names, n, sizeof *names, by_size);
    for (size_t i = 0u; i < n; i++)
        right.sum[names[i] >> 32] += i == 0u || names[i] != names[i - 1u];
    return meant;
}

struct rows_seen {
    const struct asked *q;
    const struct all_points *all;
    uint64_t next;
};

/* The rows are the points that the question means, each one in the file's order. */
static int see_row(const struct area_row *row, void *ctx)
{
    struct rows_seen *const s = ctx;
    if (s->all->values == NULL)
        return 0;
    while (s->next < s->all->n && !is_meant(s->q, s->all, s->next))
        s->next++;
    if (s->next == s->all->n || geo_code(row->x, row->y) != s->all->codes[s->next] || row->time != s->all->times[s->next] || row->values != s->all->values[s->next])
        abort();
    s->next++;
    return 0;
}

/* All points name by name, and each name's in the order of their times. */
static uint32_t tracked[ASK_POINTS];
static const struct all_points *track_of;

static int by_track(const void *a, const void *b)
{
    const uint32_t i = *(const uint32_t *)a, j = *(const uint32_t *)b, x = column_number(track_of->who, track_of->values[i]), y = column_number(track_of->who, track_of->values[j]);
    if (x != y)
        return x < y ? -1 : 1;
    if (track_of->times[i] != track_of->times[j])
        return track_of->times[i] < track_of->times[j] ? -1 : 1;
    return i < j ? -1 : i > j;
}

struct tracks_seen {
    const struct asked *q;
    const struct all_points *all;
    uint64_t every; /* only the first point of a name in so many seconds */
    int64_t begin, span;
    uint64_t next, rows;
    uint32_t name;
};

/* The next point that comes, or UINT64_MAX. */
static uint64_t next_in_track(struct tracks_seen *s)
{
    while (s->next < s->all->n) {
        const uint32_t i = tracked[s->next++], name = column_number(s->all->who, s->all->values[i]);
        if (!is_meant(s->q, s->all, i))
            continue;
        if (s->every != 0u) {
            const int64_t past = s->all->times[i] - s->begin, every = (int64_t)s->every, span = past / every - (past % every < 0);
            if (s->rows != 0u && name == s->name && span == s->span)
                continue;
            s->span = span;
            s->name = name;
        }
        s->rows++;
        return i;
    }
    return UINT64_MAX;
}

static int see_in_track(const struct area_row *row, void *ctx)
{
    struct tracks_seen *const s = ctx;
    if (s->all->values == NULL)
        return 0;
    const uint64_t i = next_in_track(s);
    if (i == UINT64_MAX || geo_code(row->x, row->y) != s->all->codes[i] || row->time != s->all->times[i] || row->values != s->all->values[i])
        abort();
    return 0;
}

/* Asks one question in all the ways there are. In a damaged file it must only come to an end, and nobody may say that the question makes no sense. */
static void ask_one_question(const struct tilefile *tf, const struct all_points *all, struct asked *q)
{
    char why[200];
    const int known = all->values != NULL, is_tile = q->ask.box == NULL;
    const int64_t last = q->ask.has_time && q->ask.t1 < all->last ? q->ask.t1 : all->last;
    uint32_t groups = is_tile ? MEASURE_GROUPS : q->by != NULL ? q->by->names + 1u : 1u;
    if (q->ask.every != 0u) {
        const int64_t every = (int64_t)q->ask.every;
        q->begin = q->ask.has_time ? q->ask.t0 : all->first - (all->first % every + every) % every; /* like days, which begin at midnight */
        groups = last >= q->begin ? (uint32_t)((last - q->begin) / every) + 1u : 1u;
    }
    const uint64_t meant = known ? add_up(q, all, groups) : 0u;
    const int names = q->of != NULL && q->of->category;
    for (int way = 0; way < (all->who != NULL ? 4 : 3); way++) {
        struct measured got;
        uint64_t points = 0u, rows = 0u;
        gpt2_set_way_for_test(way);
        int st = is_tile ? measure_tile(tf, NULL, &q->ask, pixels, &points, &got, why, sizeof why) : measure(tf, NULL, &q->ask, &got, why, sizeof why);
        if (st == MEASURE_WRONG || (known && st != AREA_OK))
            abort();
        if (st == AREA_OK && !is_tile && (got.groups != groups || (q->ask.every != 0u && got.begin != q->begin)))
            abort();
        if (known && is_tile) { /* with `of` only the points that have a value there, whose sum begins with the lowest one, or how many different names they have */
            uint64_t all_in = 0u;
            for (uint32_t g = 0u; g < groups; g++) {
                const uint64_t want = q->of != NULL ? right.with[g] : right.points[g];
                all_in += want;
                if (pixels[g] != want || (q->of != NULL && got.sums.sum[g] != right.sum[g] - (names ? 0u : right.with[g])))
                    abort();
            }
            if (points != all_in)
                abort();
        } else if (known) {
            if (memcmp(got.sums.points, right.points, groups * sizeof right.points[0]) != 0)
                abort();
            if (q->of != NULL && (memcmp(got.sums.with, right.with, groups * sizeof right.with[0]) != 0 || memcmp(got.sums.sum, right.sum, groups * sizeof right.sum[0]) != 0))
                abort();
            if (q->of != NULL && !names &&
                (memcmp(got.sums.least, right.least, groups * sizeof right.least[0]) != 0 || memcmp(got.sums.most, right.most, groups * sizeof right.most[0]) != 0))
                abort();
        }
        if (st == AREA_OK || is_tile)
            measured_free(&got);
        if (is_tile)
            continue;
        struct measure plain = q->ask; /* the same points as rows */
        plain.of = plain.by = NULL;
        plain.every = 0u;
        st = measure_points(tf, NULL, &plain, &points, why, sizeof why);
        if (st == MEASURE_WRONG || (known && (st != AREA_OK || points != meant)))
            abort();
        struct rows_seen seen = {.q = q, .all = all};
        const struct measure_list list = {.times = 1, .values = 1, .limit = all->n + 1u, .row = see_row, .ctx = &seen};
        st = measure_rows(tf, NULL, &plain, &list, &rows, why, sizeof why);
        if (st == MEASURE_WRONG || (known && (st != AREA_OK || rows != meant)))
            abort();
        if (all->who == NULL)
            continue;
        struct tracks_seen came = {.q = q, .all = all, .every = ask_below(2u) != 0u ? 0u : 1u + ask_below(1u + ((uint64_t)(all->last - all->first) >> ask_below(8u))),
                                   .begin = q->ask.has_time ? q->ask.t0 : 0};
        const struct measure_list by_name = {.times = 1, .values = 1, .tracks = 1, .every = came.every, .limit = all->n + 1u, .row = see_in_track, .ctx = &came};
        st = measure_rows(tf, NULL, &plain, &by_name, &rows, why, sizeof why);
        if (st == MEASURE_WRONG || (known && (st != AREA_OK || next_in_track(&came) != UINT64_MAX || rows != came.rows)))
            abort();
    }
    gpt2_set_way_for_test(0);
}

/* A few questions about one box and one map tile, in a window of time or for all of it. */
static void ask_about_values(const struct tilefile *tf, const struct all_points *all, const struct area_box *box, uint32_t zoom, uint32_t x, uint32_t y, int64_t t0, int64_t t1, uint64_t seed)
{
    static struct asked q;
    const struct columns *const cs = all->columns;
    const struct area_box world = {.x1 = UINT32_MAX, .y1 = UINT32_MAX};
    const struct wm_params *const p = wm_get_params(tilefile_wm(tf));
    if (all->who != NULL && all->values != NULL) {
        for (uint32_t i = 0u; i < all->n; i++)
            tracked[i] = i;
        track_of = all;
        qsort(tracked, (size_t)all->n, sizeof *tracked, by_track);
    }
    ask_state = seed;
    if (ask_below(2u) != 0u) { /* whole steps of the file: only such a window is read from the points by time */
        const int64_t step = p->t_step;
        t0 -= t0 > p->t_epoch ? (t0 - p->t_epoch) % step : 0;
        t1 += t1 > p->t_epoch ? step - 1 - (t1 - p->t_epoch) % step : 0;
    }
    for (unsigned turn = 0u; turn < 4u; turn++) {
        const int is_tile = turn == 3u;
        q = (struct asked){.ask = {.box = is_tile ? NULL : turn == 0u ? &world : box, .has_time = ask_below(3u) != 0u, .t0 = t0, .t1 = t1}};
        if (is_tile) {
            q.ask.zoom = zoom;
            q.ask.x = x;
            q.ask.y = y;
        }
        const uint32_t at = (uint32_t)ask_below(cs->n);
        size_t size = 0u;
        q.conditions = (uint32_t)ask_below(cs->n < 3u ? cs->n + 1u : 4u);
        for (uint32_t k = 0u; k < q.conditions; k++) {
            if (k != 0u)
                q.text[size++] = ';';
            size += some_condition(&q.where[k], &cs->c[(at + k) % cs->n], all, q.text + size);
        }
        q.text[size] = '\0';
        q.ask.where = q.conditions != 0u ? q.text : NULL;
        const struct column *const of = &cs->c[ask_below(cs->n)], *const by = &cs->c[ask_below(cs->n)];
        if (ask_below(4u) != 0u) {
            q.of = of;
            q.ask.of = of->name;
        }
        const uint64_t groups = is_tile ? 0u : ask_below(3u);
        if (groups == 1u && by->category) {
            q.by = by;
            q.ask.by = by->name;
        } else if (groups == 2u) {
            const uint64_t span = (uint64_t)(all->last - (all->first < t0 ? all->first : t0));
            q.ask.every = 1u + span / (1u + ask_below(300u)) + ask_below(3u);
        }
        ask_one_question(tf, all, &q);
    }
}

#endif
