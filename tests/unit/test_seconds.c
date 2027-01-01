/* Unit and random tests of the points' seconds within their time steps (src/wm.c, section SECS of a .gpt2, docs/FORMAT.md §4.9): windows, rows and
 * seconds of a bucket against plain loops over the points. The section is written here, from the format's words, and the program's own one
 * (src/seconds.c) must be the same. */
#define _POSIX_C_SOURCE 200809L /* fileno */

#include "suites.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>

#include "cache.h"
#include "seconds.h"
#include "wm.h"

#define EPOCH INT64_C(1700000123)

struct points {
    size_t n;
    uint32_t step, last_bucket;
    int64_t first_time, last_time; /* as the index's user is told: the first one may be later than its first bucket */
    uint16_t *bucket, *second; /* of each point, in the order of places */
    unsigned char *file;       /* the seconds, then the time index */
    size_t size, index_at;
    uint32_t seconds_crc;
    struct wm_index *wm;
};

static FILE *temporary(void *ctx)
{
    (void)ctx;
    return tmpfile();
}

static void put32(unsigned char *p, uint32_t v)
{
    for (unsigned i = 0u; i < 4u; i++)
        p[i] = (unsigned char)(v >> (8u * i));
}

static uint32_t crc(uint32_t so_far, const void *data, size_t size)
{
    return (uint32_t)crc32(so_far, data, (uInt)size);
}

static unsigned width(uint32_t v)
{
    unsigned w = 0u;
    for (; v != 0u; v >>= 1)
        w++;
    return w;
}

/* Makes the checksums of the chunks from file[0..chunks * 4096) fit what they hold, as a writer would who wrote these seconds. */
static void seal(struct points *p, size_t chunks)
{
    uint32_t all = 0u;
    for (size_t i = 0u; i < chunks; i++) {
        unsigned char one[4];
        put32(one, crc(0u, p->file + i * 4096u, 4092u));
        all = crc(all, one, 4u);
    }
    p->seconds_crc = all;
    for (size_t i = 0u; i < chunks; i++) {
        unsigned char of[8];
        put32(of, all);
        put32(of + 4, (uint32_t)i);
        put32(p->file + i * 4096u + 4092u, crc(crc(0u, p->file + i * 4096u, 4092u), of, sizeof of));
    }
}

static size_t chunks_of(const struct points *p)
{
    const unsigned r = width(p->step - 1u);
    const size_t each = r == 0u ? 1u : 4092u * 8u / r;
    return r == 0u ? 0u : (p->n + each - 1u) / each;
}

static int by_number(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* The points in the order of the index's last level: their buckets' bits reversed, and by place within a bucket. */
static int write_seconds(struct points *p, unsigned bits)
{
    const unsigned r = width(p->step - 1u);
    const size_t each = 4092u * 8u / r;
    uint64_t *order = malloc(p->n * sizeof *order);
    if (order == NULL)
        return -1;
    for (size_t i = 0u; i < p->n; i++) {
        order[i] = i;
        for (unsigned b = 0u; b < bits; b++)
            order[i] |= (uint64_t)((unsigned)p->bucket[i] >> b & 1u) << (32u + bits - 1u - b);
    }
    qsort(order, p->n, sizeof *order, by_number);
    for (size_t at = 0u; at < p->n; at++) {
        for (unsigned b = 0u; b < r; b++) {
            const size_t bit = at % each * r + b;
            p->file[at / each * 4096u + bit / 8u] |= (unsigned char)(((unsigned)p->second[(uint32_t)order[at]] >> b & 1u) << (bit % 8u));
        }
    }
    free(order);
    return 0;
}

/* Points at random times; `buckets`: so many different steps at most. Every other index says when its first point is, as a file of a grid does. */
static int points_make(struct points *p, size_t n, uint32_t step, uint32_t buckets)
{
    *p = (struct points){.n = n, .step = step, .first_time = INT64_MAX};
    p->bucket = malloc(n * sizeof *p->bucket);
    p->second = malloc(n * sizeof *p->second);
    FILE *spool = tmpfile(), *out = tmpfile();
    if (p->bucket == NULL || p->second == NULL || spool == NULL || out == NULL)
        return -1;
    for (size_t i = 0u; i < n; i++) {
        p->bucket[i] = (uint16_t)(check_rand() % buckets);
        p->second[i] = (uint16_t)(check_rand() % 4u == 0u ? 0u : check_rand() % step);
        if (p->bucket[i] > p->last_bucket)
            p->last_bucket = p->bucket[i];
        const int64_t time = EPOCH + (int64_t)p->bucket[i] * step + p->second[i];
        p->last_time = i == 0u || time > p->last_time ? time : p->last_time;
        p->first_time = time < p->first_time ? time : p->first_time;
        unsigned char b[2] = {(unsigned char)p->bucket[i], (unsigned char)(p->bucket[i] >> 8)};
        if (fwrite(b, 2u, 1u, spool) != 1u)
            return -1;
    }
    struct wm_params params = {.t_min = EPOCH, .t_max = p->last_time, .t_epoch = EPOCH, .t_step = step,
                               .wm_bits = p->last_bucket == 0u ? 1u : width(p->last_bucket), .max_bucket = p->last_bucket};
    const struct wm_tmp_factory temp = {.open = temporary};
    uint64_t size = 0u;
    uint32_t index_crc = 0u;
    if (wm_write_section(out, spool, n, &params, &temp, UINT64_C(1) << 26, NULL, &size, &index_crc) != BUILD_OK)
        return -1;
    p->index_at = chunks_of(p) * 4096u;
    p->size = p->index_at + (size_t)size;
    p->file = calloc(p->size, 1u);
    if (p->file == NULL || fseeko(out, 0, SEEK_SET) != 0 || fread(p->file + p->index_at, 1u, (size_t)size, out) != size)
        return -1;
    fclose(out);
    fclose(spool);
    if (step > 1u && write_seconds(p, params.wm_bits) != 0)
        return -1;
    seal(p, chunks_of(p));
    /* wm_open() checks the index's checksum against the one of the .gpt2's header */
    const unsigned bits = params.wm_bits;
    if (wm_open(-1, p->file, p->size, n, p->index_at, size, EPOCH, step, bits, index_crc, &p->wm) != TILEFILE_OK)
        return -1;
    wm_set_seconds(p->wm, 0u, p->seconds_crc);
    if (check_rand() % 2u == 0u)
        wm_set_first(p->wm, p->first_time);
    else
        p->first_time = EPOCH;
    return 0;
}

static void points_free(struct points *p)
{
    wm_close(p->wm);
    free(p->file);
    free(p->bucket);
    free(p->second);
}

static int64_t time_of(const struct points *p, size_t i)
{
    return EPOCH + (int64_t)p->bucket[i] * p->step + p->second[i];
}

/* A window: often around one step, or up to just before or after the first or the last time. */
static void some_window(const struct points *p, int64_t *t0, int64_t *t1)
{
    int64_t t[2];
    for (unsigned i = 0u; i < 2u; i++) {
        const int64_t span = p->last_time - EPOCH + 1;
        switch (check_rand() % 6u) {
        case 0u:
            t[i] = (check_rand() % 2u == 0u ? EPOCH : p->first_time) - 2 + (int64_t)(check_rand() % 5u);
            break;
        case 1u:
            t[i] = p->last_time - 2 + (int64_t)(check_rand() % 5u);
            break;
        case 2u:
            t[i] = EPOCH + (int64_t)(check_rand() % (p->last_bucket + 2u)) * p->step - (int64_t)(check_rand() % 2u);
            break;
        case 3u:
            t[i] = i == 1u ? t[0] + (int64_t)(check_rand() % (2u * p->step)) : time_of(p, check_rand() % p->n);
            break;
        default:
            t[i] = EPOCH + (int64_t)(check_rand() % (uint64_t)span);
        }
    }
    *t0 = t[0] < t[1] ? t[0] : t[1];
    *t1 = t[0] < t[1] ? t[1] : t[0];
}

/* k intervals in the order of places, that don't overlap; some are empty, some touch. */
static void some_intervals(size_t n, struct wm_interval *iv, size_t k)
{
    uint64_t at = 0u;
    for (size_t i = 0u; i < k; i++) {
        const uint64_t left = n - at;
        iv[i].a = at + (check_rand() % 3u == 0u ? 0u : check_rand() % (left / (k - i) + 1u));
        iv[i].b = iv[i].a + (check_rand() % 5u == 0u ? 0u : check_rand() % ((n - iv[i].a) / (k - i) + 1u));
        at = iv[i].b;
    }
}

/* The span of `every` seconds in which this time lies, if one begins at `begin`: before it their numbers are negative. */
static int64_t span_at(int64_t time, int64_t begin, int64_t every)
{
    const int64_t apart = time - begin;
    return apart >= 0 ? apart / every : -((-apart + every - 1) / every);
}

/* Spans that lie anyhow, or begin and end with steps of the file, or are much longer than it */
static void some_spans(const struct points *p, int64_t *begin, uint64_t *every)
{
    const uint64_t all = (uint64_t)(p->last_time - EPOCH) + 1u;
    const unsigned kind = (unsigned)(check_rand() % 4u);
    *every = kind == 0u   ? 1u + check_rand() % (2u * (uint64_t)p->step)
             : kind == 1u ? 1u + check_rand() % all
             : kind == 2u ? (uint64_t)p->step << check_rand() % 17u
                          : 1000u * all + check_rand() % 3u;
    *begin = EPOCH + (check_rand() % 2u == 0u ? (int64_t)(check_rand() % (2u * all)) - (int64_t)all : ((int64_t)(check_rand() % 9u) - 4) * (int64_t)*every);
}

#define MANY 300u

/* One window, asked in every way. Returns NULL, or what was wrong. */
static const char *one_window(const struct points *p, struct wm_cursor *c)
{
    int64_t t0, t1;
    some_window(p, &t0, &t1);
    struct wm_time_filter in;
    if (wm_make_filter(wm_get_params(p->wm), t0, t1, &in) != 0)
        return "no filter";
    struct wm_interval iv[MANY];
    const size_t k = 1u + check_rand() % MANY;
    some_intervals(p->n, iv, k);
    uint64_t want[MANY], got[MANY], total = 0u, all = 0u, everywhere = 0u;
    for (size_t i = 0u; i < k; i++) {
        want[i] = 0u;
        for (uint64_t j = iv[i].a; j < iv[i].b; j++)
            want[i] += time_of(p, (size_t)j) >= t0 && time_of(p, (size_t)j) <= t1;
        total += want[i];
    }
    for (size_t j = 0u; j < p->n; j++) {
        const int inside = time_of(p, j) >= t0 && time_of(p, j) <= t1;
        everywhere += (uint64_t)inside;
        if (!in.empty && wm_inside(&in, p->bucket[j], p->second[j]) != inside)
            return "a point is on the wrong side";
    }
    if (in.empty ? everywhere != 0u : (!in.active && everywhere != p->n))
        return "the filter says that all or none count";
    if (t0 <= p->first_time && t1 >= p->last_time && in.active)
        return "a window with all points in it makes work";
    if ((t1 < p->first_time || t0 > p->last_time) != (in.empty != 0))
        return "a window before the first or after the last point isn't empty, or another one is";
    if (!in.empty && (t0 <= p->first_time) != (in.lo == 0u && in.from == 0u))
        return "a start is looked for although no point is before the window, or the other way round";
    if (!in.empty && (in.from >= p->step || in.end >= p->step))
        return "a whole step is looked at second by second";
    if (!in.empty && ((t0 <= p->first_time && in.from != 0u) || (t1 >= p->last_time && in.end != 0u)))
        return "a step that lies in the window up to the first or the last point is looked at second by second";
    if (wm_window_count_many(c, iv, k, &in, got) != 0 || memcmp(got, want, k * sizeof *want) != 0)
        return "counts of intervals";
    if (wm_window_count_total(c, iv, k, &in, &all) != 0 || all != total)
        return "the count of all intervals";
    if (wm_window_count(c, 0u, p->n, &in, &all) != 0 || all != everywhere)
        return "the count of all points";
    uint64_t pts[MANY + 1u];
    for (size_t i = 0u; i < k; i++)
        pts[i] = iv[i].a;
    pts[k] = iv[k - 1u].b;
    if (wm_window_count_partition(c, pts, k, &in, got, &all) != 0)
        return "counts of touching intervals";
    total = 0u;
    for (size_t i = 0u; i < k; i++) {
        uint64_t n = 0u;
        for (uint64_t j = pts[i]; j < pts[i + 1u]; j++)
            n += time_of(p, (size_t)j) >= t0 && time_of(p, (size_t)j) <= t1;
        if (got[i] != n)
            return "a count of touching intervals";
        total += n;
    }
    if (all != total)
        return "the sum of touching intervals";

    /* rows */
    size_t points = 0u, at = 0u;
    for (size_t i = 0u; i < k; i++)
        points += (size_t)(iv[i].b - iv[i].a);
    uint16_t *bucket = malloc((points + 1u) * sizeof *bucket), *second = malloc((points + 1u) * sizeof *second);
    const char *bad = bucket == NULL || second == NULL ? "no memory" : NULL;
    if (bad == NULL && !in.empty && wm_extract_times(c, iv, k, &in, 1, bucket, second) != 0)
        bad = "rows";
    if (bad == NULL && (in.from != 0u || in.end != 0u) &&
        (wm_extract_times(c, iv, k, &in, 1, bucket, NULL) == 0 || wm_cursor_error(c) != WM_E_ARG) && points > 0u)
        bad = "rows of a window that cuts a step, without their seconds";
    for (size_t i = 0u; bad == NULL && !in.empty && i < k; i++) {
        for (uint64_t j = iv[i].a; bad == NULL && j < iv[i].b; j++, at++) {
            const int inside = time_of(p, (size_t)j) >= t0 && time_of(p, (size_t)j) <= t1;
            if (wm_inside(&in, bucket[at], second[at]) != inside || (inside && (bucket[at] != p->bucket[j] || second[at] != p->second[j])))
                bad = "a row's time";
        }
    }
    int64_t begin;
    uint64_t every;
    some_spans(p, &begin, &every);
    if (bad == NULL && !in.empty && wm_extract_spans(c, iv, k, &in, begin, every, bucket, second) != 0)
        bad = "spans of time";
    for (size_t i = at = 0u; bad == NULL && !in.empty && i < k; i++) {
        for (uint64_t j = iv[i].a; bad == NULL && j < iv[i].b; j++, at++) {
            const int64_t right = time_of(p, (size_t)j), told = EPOCH + (int64_t)bucket[at] * p->step + second[at];
            const int inside = right >= t0 && right <= t1;
            if (wm_inside(&in, bucket[at], second[at]) != inside || (inside && span_at(told, begin, (int64_t)every) != span_at(right, begin, (int64_t)every)))
                bad = "the span of time in which a point lies";
        }
    }
    free(bucket);
    free(second);
    static int64_t times[WM_EXTRACT_MAX];
    const uint64_t from = check_rand() % p->n, left = p->n - from, many = 1u + check_rand() % (left < WM_EXTRACT_MAX ? left : WM_EXTRACT_MAX);
    const int exact = check_rand() % 2u == 0u;
    if (bad == NULL && !in.empty && wm_times(c, from, from + many, &in, exact, times) != 0)
        bad = "times";
    for (size_t j = 0u; bad == NULL && !in.empty && j < many; j++) {
        const int64_t right = time_of(p, (size_t)from + j);
        const int inside = right >= t0 && right <= t1;
        if ((times[j] != WM_NEVER) != inside || (inside && exact && times[j] != right))
            bad = exact ? "a point's time" : "whether a point's time is in the window";
    }
    if (bad != NULL)
        return bad;

    /* the seconds of one bucket */
    const uint32_t which = (uint32_t)(check_rand() % (p->last_bucket + 1u));
    uint64_t *each = calloc(p->step, sizeof *each);
    if (each == NULL)
        return "no memory";
    if (p->step > 1u && wm_seconds_count(c, iv, k, which, each) != 0)
        bad = "seconds of a bucket";
    for (size_t i = 0u; bad == NULL && p->step > 1u && i < k; i++) {
        for (uint64_t j = iv[i].a; j < iv[i].b; j++)
            each[p->second[j]] -= p->bucket[j] == which;
    }
    for (uint32_t s = 0u; bad == NULL && s < p->step; s++)
        bad = each[s] != 0u ? "how many points a second has" : NULL;
    free(each);
    return bad;
}

static void windows_to_the_second(void)
{
    static const uint32_t steps[] = {1u, 2u, 3u, 10u, 60u, 300u, 1800u, 4096u, 65536u};
    static const uint32_t buckets[] = {1u, 2u, 3u, 40u, 5000u, 65536u};
    static const size_t sizes[] = {1u, 2u, 77u, 3000u, 20000u};
    for (unsigned round = 0u; round < 40u; round++) {
        struct points p;
        const uint32_t step = steps[check_rand() % (sizeof steps / sizeof *steps)], many = buckets[check_rand() % 6u];
        const size_t n = sizes[check_rand() % 5u];
        CHECK(points_make(&p, n, step, many) == 0);
        struct blkcache *cache = round % 2u == 1u ? blkcache_new(8u) : NULL;
        wm_set_cache(p.wm, cache, 1u);
        struct wm_cursor *c = wm_cursor_new(p.wm);
        CHECK(c != NULL);
        for (unsigned i = 0u; i < 60u; i++) {
            const char *bad = one_window(&p, c);
            if (bad != NULL)
                printf("  %s: %zu points, step %u, %u buckets, window %u (error %d)\n", bad, n, (unsigned)step, (unsigned)many, i, (int)wm_cursor_error(c));
            CHECK(bad == NULL);
        }
        wm_cursor_free(c);
        points_free(&p);
        blkcache_free(cache);
    }
}

/* What is read must be these points' seconds: any wrong bit, another file's chunk, one at another place, and numbers that are no seconds of a step. */
static void wrong_seconds_are_refused(void)
{
    struct points p, q;
    CHECK(points_make(&p, 20000u, 1000u, 3u) == 0); /* 10 bits each: 7 chunks */
    CHECK(chunks_of(&p) == 7u);
    const struct wm_interval all = {0u, p.n};
    static uint64_t each[1000];
    struct wm_cursor *c = wm_cursor_new(p.wm);
    CHECK(c != NULL && wm_seconds_count(c, &all, 1u, 0u, each) == 0);
    static int64_t times[WM_EXTRACT_MAX + 1u];
    const struct wm_time_filter every = {.hi = 2u};
    CHECK(wm_times(c, 0u, WM_EXTRACT_MAX, &every, 1, times) == 0);
    CHECK(wm_times(c, 0u, WM_EXTRACT_MAX + 1u, &every, 1, times) != 0 && wm_cursor_error(c) == WM_E_ARG);
    for (unsigned i = 0u; i < 200u; i++) { /* the three buckets need all chunks */
        const size_t at = check_rand() % (7u * 4096u);
        p.file[at] ^= (unsigned char)(1u << (check_rand() % 8u));
        int refused = 0;
        for (uint32_t b = 0u; b < 3u; b++)
            refused |= wm_seconds_count(c, &all, 1u, b, each) != 0 && wm_cursor_error(c) == WM_E_CORRUPT;
        CHECK(refused);
        /* put it back: the checksum tells which bit it was */
        for (unsigned b = 0u; b < 8u; b++) {
            p.file[at] ^= (unsigned char)(1u << b);
            refused = 0;
            for (uint32_t k = 0u; k < 3u; k++)
                refused |= wm_seconds_count(c, &all, 1u, k, each) != 0;
            if (!refused)
                break;
            p.file[at] ^= (unsigned char)(1u << b);
        }
        CHECK(!refused);
    }

    /* The same points at other seconds: a chunk of that file has a checksum of its own, but not of this one. */
    q = p;
    q.file = malloc(p.size);
    CHECK(q.file != NULL);
    memcpy(q.file, p.file, p.size);
    q.file[6u * 4096u] ^= 1u; /* one second in the last chunk */
    seal(&q, 7u);
    unsigned char keep[4096];
    memcpy(keep, p.file, sizeof keep);
    memcpy(p.file, q.file, sizeof keep); /* the first one, with the same seconds */
    CHECK(wm_seconds_count(c, &all, 1u, 0u, each) != 0 && wm_cursor_error(c) == WM_E_CORRUPT);
    memcpy(p.file, keep, sizeof keep);
    CHECK(wm_seconds_count(c, &all, 1u, 0u, each) == 0);
    memcpy(p.file, p.file + 4096u, 4096u); /* the second one at the first one's place */
    CHECK(wm_seconds_count(c, &all, 1u, 0u, each) != 0);
    memcpy(p.file, keep, sizeof keep);
    free(q.file);
    wm_cursor_free(c);

    /* The last second that the step has, and some that it hasn't got, in files whose checksums are right */
    static const uint32_t seconds[] = {999u, 1000u, 1001u, 1023u};
    size_t which = 0u;
    while (p.bucket[which] != 0u)
        which++; /* the first number is about this point */
    for (unsigned i = 0u; i < 4u; i++) {
        const uint32_t v = seconds[i];
        p.file[0] = (unsigned char)v;
        p.file[1] = (unsigned char)((p.file[1] & 0xfcu) | v >> 8);
        seal(&p, 7u);
        wm_set_seconds(p.wm, 0u, p.seconds_crc);
        c = wm_cursor_new(p.wm);
        CHECK(c != NULL);
        const struct wm_time_filter cut = {.active = 1, .hi = 2u, .from = 5u};
        struct wm_order ask = {.second = 5u};
        uint64_t n = 0u;
        const int rc[] = {wm_seconds_count(c, &all, 1u, 0u, each), wm_times(c, which, which + 1u, &every, 1, times), wm_window_count(c, 0u, p.n, &cut, &n),
                          wm_order_many(c, &all, 1u, &ask, 1u, 0)};
        for (unsigned way = 0u; way < 4u; way++)
            CHECK(rc[way] == (i == 0u ? 0 : -1));
        CHECK(i == 0u ? times[0] == EPOCH + 999 : wm_cursor_error(c) == WM_E_CORRUPT);
        wm_cursor_free(c);
    }
    points_free(&p);
}

/* A wrong bit in any level of the time index is found by every kind of question that goes down to it, with a cache and without. */
static void wrong_bits_in_any_level_are_refused(void)
{
    enum { BITS = 6, WAYS = 8 };
    struct points p;
    CHECK(points_make(&p, 40000u, 100u, 1u << BITS) == 0);
    CHECK(p.last_bucket == (1u << BITS) - 1u); /* so that nothing is read when it is opened */
    static struct wm_interval iv[400];
    static uint64_t pts[401], counts[400], each[100];
    static uint16_t bucket[40000], second[40000];
    for (size_t i = 0u; i <= 400u; i++)
        pts[i] = 100u * i;
    for (size_t i = 0u; i < 400u; i++)
        iv[i] = (struct wm_interval){pts[i], pts[i + 1u] - i % 2u}; /* some touch */
    const size_t lines = p.n / 448u + 1u, chunks = (lines + 63u) / 64u;
    const struct wm_time_filter steps = {.active = 1, .lo = 21u, .hi = 42u}, within = {.active = 1, .lo = 37u, .hi = 37u, .from = 10u, .end = 90u};
    struct blkcache *const cache = blkcache_new(16u);
    CHECK(cache != NULL);
    for (unsigned d = 0u; d <= BITS; d++) { /* the last time all is right again */
        unsigned char *const level = p.file + p.index_at + 192u + d * lines * 64u;
        size_t at[8];
        for (size_t k = 0u; d < BITS && k < chunks; k++) {
            const size_t from = k * 4096u, bytes = (k + 1u == chunks ? lines * 64u : from + 4096u) - from;
            at[k] = from + check_rand() % bytes;
            level[at[k]] ^= 0x10u;
        }
        for (unsigned way = 0u; way < 2u * WAYS; way++) {
            blkcache_clear(cache);
            wm_set_cache(p.wm, way < WAYS ? NULL : cache, 1u);
            struct wm_cursor *const c = wm_cursor_new(p.wm);
            CHECK(c != NULL);
            uint64_t n = 0u;
            struct wm_order ask = {.bucket = 21u, .second = 5u};
            const int rc = way % WAYS == 0u   ? wm_window_count_many(c, iv, 400u, &steps, counts)
                           : way % WAYS == 1u ? wm_window_count_total(c, iv, 400u, &steps, &n)
                           : way % WAYS == 2u ? wm_window_count_partition(c, pts, 400u, &steps, counts, &n)
                           : way % WAYS == 3u ? wm_window_count_total(c, iv, 400u, &within, &n)
                           : way % WAYS == 4u ? wm_seconds_count(c, iv, 400u, 37u, each)
                           : way % WAYS == 5u ? wm_extract_times(c, iv, 400u, &steps, 1, bucket, second)
                           : way % WAYS == 6u ? wm_order_many(c, iv, 400u, &ask, 1u, 0)
                                              : wm_histogram_window(c, iv, 400u, BITS, 0u, 64u, counts);
            if (rc != (d < BITS ? -1 : 0) || (rc != 0 && wm_cursor_error(c) != WM_E_CORRUPT))
                printf("  level %u, way %u: %d, error %d\n", d, way, rc, (int)wm_cursor_error(c));
            CHECK(rc == (d < BITS ? -1 : 0) && (rc == 0 || wm_cursor_error(c) == WM_E_CORRUPT));
            wm_cursor_free(c);
        }
        for (size_t k = 0u; d < BITS && k < chunks; k++)
            level[at[k]] ^= 0x10u;
    }
    points_free(&p);
    blkcache_free(cache);
}

#define ASK 3000u

/* How many points are earlier than each of many moments, asked in one go: many of them in the same step, some of them twice. */
static const char *some_moments(const struct points *p, struct wm_cursor *c)
{
    static struct wm_order ask[ASK];
    static uint64_t when[ASK];
    struct wm_interval iv[MANY];
    const size_t k = 1u + check_rand() % MANY, m = check_rand() % 3u == 0u ? ASK : 1u + check_rand() % 50u;
    some_intervals(p->n, iv, k);
    const uint64_t all = (uint64_t)p->step << wm_get_params(p->wm)->wm_bits; /* the first moment that no bucket number has */
    const uint64_t near = check_rand() % all, within = check_rand() % 3u == 0u ? all : 1u + check_rand() % (3u * (uint64_t)p->step);
    for (size_t i = 0u; i < m; i++) {
        when[i] = near + check_rand() % within;
        when[i] -= check_rand() % 4u == 0u ? when[i] % p->step : 0u;
        when[i] = when[i] < all ? when[i] : all;
    }
    qsort(when, m, sizeof *when, by_number);
    for (size_t i = 0u; i < m; i++)
        ask[i] = (struct wm_order){.rank = 77u, .bucket = (uint32_t)(when[i] / p->step), .second = (uint32_t)(when[i] % p->step)};
    if (wm_order_many(c, iv, k, ask, m, 0) != 0)
        return "many moments";
    size_t points = 0u, at = 0u;
    uint64_t *time = malloc(p->n * sizeof *time);
    if (time == NULL)
        return "no memory";
    for (size_t i = 0u; i < k; i++) {
        for (uint64_t j = iv[i].a; j < iv[i].b; j++)
            time[points++] = (uint64_t)p->bucket[j] * p->step + p->second[j];
    }
    qsort(time, points, sizeof *time, by_number);
    const char *bad = NULL;
    for (size_t i = 0u; i < m; i++) {
        while (at < points && time[at] < when[i])
            at++;
        if (ask[i].rank != at || ask[i].bucket != when[i] / p->step || ask[i].second != when[i] % p->step)
            bad = "how many points are earlier than a moment";
    }
    free(time);
    return bad;
}

static void many_moments_in_one_go(void)
{
    static const uint32_t steps[] = {2u, 3u, 60u, 1800u, 4096u, 65536u};
    static const uint32_t buckets[] = {1u, 2u, 3u, 40u, 5000u, 65536u};
    static const size_t sizes[] = {1u, 77u, 3000u, 20000u};
    for (unsigned round = 0u; round < 32u; round++) {
        struct points p;
        const uint32_t step = steps[check_rand() % 6u], many = buckets[check_rand() % 6u];
        const size_t n = round % 16u == 15u ? 300000u : sizes[check_rand() % 4u]; /* more than are asked about at once */
        CHECK(points_make(&p, n, step, many) == 0);
        struct wm_cursor *c = wm_cursor_new(p.wm);
        CHECK(c != NULL);
        for (unsigned i = 0u; i < 20u; i++) {
            const char *bad = some_moments(&p, c);
            if (bad != NULL)
                printf("  %s: %zu points, step %u, %u buckets, question %u (error %d)\n", bad, n, (unsigned)step, (unsigned)many, i, (int)wm_cursor_error(c));
            CHECK(bad == NULL);
        }

        /* No second is as large as the step, moments ascend, and none lies behind the last bucket number's end. */
        const struct wm_interval all = {0u, n};
        const uint32_t end = UINT32_C(1) << wm_get_params(p.wm)->wm_bits;
        struct wm_order ask[2] = {{.bucket = end - 1u, .second = step - 1u}, {.bucket = end}};
        CHECK(wm_order_many(c, &all, 1u, ask, 2u, 0) == 0 && ask[1].rank == n);
        const struct wm_order wrong[][2] = {{{.second = step}, {.bucket = end}}, {{.second = 1u}, {.second = 0u}}, {{.bucket = 0u}, {.bucket = end, .second = 1u}}};
        for (unsigned i = 0u; i < 3u; i++) {
            memcpy(ask, wrong[i], sizeof ask);
            CHECK(wm_order_many(c, &all, 1u, ask, 2u, 0) == -1 && wm_cursor_error(c) == WM_E_ARG);
        }
        ask[0] = (struct wm_order){.rank = n - 1u, .bucket = 5u, .second = 6u};
        CHECK(wm_order_many(c, &all, 1u, ask, 1u, 1) == 0 && ask[0].bucket == p.last_bucket && ask[0].second == 0u);
        wm_cursor_free(c);

        /* An index that doesn't know the seconds has only the steps' starts. */
        wm_use_seconds(p.wm, 0);
        c = wm_cursor_new(p.wm);
        ask[0] = (struct wm_order){.bucket = end - 1u};
        CHECK(c != NULL && wm_order_many(c, &all, 1u, ask, 1u, 0) == 0);
        ask[0].second = 1u;
        CHECK(wm_order_many(c, &all, 1u, ask, 1u, 0) == -1 && wm_cursor_error(c) == WM_E_ARG);
        wm_cursor_free(c);
        points_free(&p);
    }
}

/* Only a window's first and last step are looked at second by second, and only if it cuts them. So all other chunks of seconds may be damaged: a
 * question that has no business there gets its right answer, and one that wants every point's second notices. */
static void whole_steps_need_no_seconds(void)
{
    enum { N = 100000, STEP = 1800, BUCKETS = 64, CHUNKS = 34, EACH = 4092 * 8 / 11 };
    static uint16_t bucket[N], second[N];
    static int64_t times[WM_EXTRACT_MAX];
    struct points p;
    CHECK(points_make(&p, N, STEP, BUCKETS) == 0);
    CHECK(chunks_of(&p) == CHUNKS && p.last_bucket == BUCKETS - 1u);
    size_t place[BUCKETS + 1] = {0u}; /* where the seconds of the k-th bucket in the index's order begin */
    for (size_t i = 0u; i < N; i++) {
        unsigned turned = 0u;
        for (unsigned b = 0u; b < 6u; b++)
            turned |= ((unsigned)p.bucket[i] >> b & 1u) << (5u - b);
        place[turned + 1u]++;
    }
    for (size_t i = 0u; i < BUCKETS; i++)
        place[i + 1u] += place[i];
    unsigned noticed = 0u, cut_none = 0u;
    for (unsigned round = 0u; round < 60u; round++) {
        const uint32_t lo = (uint32_t)(check_rand() % BUCKETS), hi = lo + (uint32_t)(check_rand() % (BUCKETS - lo));
        const uint32_t from = round % 3u == 0u ? 0u : (uint32_t)(check_rand() % STEP), to = round % 3u < 2u ? STEP - 1u : (uint32_t)(check_rand() % STEP);
        const int64_t t0 = EPOCH + (int64_t)lo * STEP + from, t1 = EPOCH + (int64_t)hi * STEP + (lo == hi && to < from ? STEP - 1u : to);
        struct wm_time_filter in;
        CHECK(wm_make_filter(wm_get_params(p.wm), t0, t1, &in) == 0 && !in.empty);
        cut_none += in.from == 0u && in.end == 0u;
        int need[CHUNKS] = {0}, exact[CHUNKS] = {0}, damaged = 0;
        for (uint32_t b = in.lo; b <= in.hi; b++) {
            unsigned turned = 0u;
            for (unsigned k = 0u; k < 6u; k++)
                turned |= (b >> k & 1u) << (5u - k);
            for (size_t i = place[turned]; i < place[turned + 1u]; i++) {
                exact[i / EACH] = 1;
                need[i / EACH] |= (b == in.lo && in.from != 0u) || (b == in.hi && in.end != 0u);
            }
        }
        for (size_t i = 0u; i < CHUNKS; i++) {
            p.file[i * 4096u + 100u] ^= !need[i];
            damaged |= exact[i] && !need[i];
        }
        struct wm_cursor *c = wm_cursor_new(p.wm);
        CHECK(c != NULL);
        const struct wm_interval all = {0u, N};
        const uint64_t a = check_rand() % (N - WM_EXTRACT_MAX);
        uint64_t n = 0u, want = 0u;
        CHECK(wm_window_count(c, 0u, N, &in, &n) == 0);
        CHECK(wm_extract_times(c, &all, 1u, &in, 0, bucket, second) == 0);
        CHECK(wm_times(c, a, a + WM_EXTRACT_MAX, &in, 0, times) == 0);
        for (size_t i = 0u; i < N; i++) {
            const int inside = time_of(&p, i) >= t0 && time_of(&p, i) <= t1;
            want += (uint64_t)inside;
            CHECK(wm_inside(&in, bucket[i], second[i]) == inside);
            CHECK(i < a || i >= a + WM_EXTRACT_MAX || (times[i - a] != WM_NEVER) == inside);
        }
        CHECK_EQ_U64(n, want);
        CHECK(wm_extract_times(c, &all, 1u, &in, 1, bucket, second) == (damaged ? -1 : 0) && (!damaged || wm_cursor_error(c) == WM_E_CORRUPT));
        noticed += (unsigned)damaged;
        wm_cursor_free(c);
        for (size_t i = 0u; i < CHUNKS; i++)
            p.file[i * 4096u + 100u] ^= !need[i];
    }
    CHECK(noticed > 40u && cut_none > 10u); /* or the test shows little */
    points_free(&p);
}

/* A file without seconds has none to ask for, and its windows go by its steps' starts. */
static void steps_only(void)
{
    struct points p;
    CHECK(points_make(&p, 3000u, 60u, 100u) == 0);
    const struct wm_params *params = wm_get_params(p.wm);
    struct wm_params plain = *params;
    plain.seconds = 0;
    for (unsigned i = 0u; i < 2000u; i++) {
        int64_t t0, t1;
        some_window(&p, &t0, &t1);
        struct wm_time_filter in;
        CHECK(wm_make_filter(&plain, t0, t1, &in) == 0);
        CHECK(in.from == 0u && in.end == 0u);
        const uint32_t first = (uint32_t)((p.first_time - EPOCH) / p.step);
        for (uint32_t b = first; b <= p.last_bucket; b++) {
            const int64_t start = EPOCH + (int64_t)b * p.step;
            CHECK((!in.empty && b >= in.lo && b <= in.hi) == (start >= t0 && start <= t1));
        }
        const int all = t0 <= EPOCH + (int64_t)first * p.step && t1 >= EPOCH + (int64_t)p.last_bucket * p.step;
        CHECK(in.active == !all && (in.empty || (in.lo == 0u) == (t0 <= EPOCH + (int64_t)first * p.step)));
    }
    wm_use_seconds(p.wm, 0);
    struct wm_cursor *c = wm_cursor_new(p.wm);
    uint64_t n = 0u;
    CHECK(c != NULL && wm_window_count(c, 0u, p.n, &(struct wm_time_filter){.lo = 1u, .hi = 5u}, &n) == 0 && n > 0u);
    for (int end = 0; end < 2; end++) { /* refused also among no points, where none's second would be needed */
        const struct wm_time_filter part = {.active = 1, .lo = 1u, .hi = 5u, .from = end ? 0u : 7u, .end = end ? 7u : 0u};
        const struct wm_interval some = {0u, 64u};
        uint16_t bucket[64], second[64];
        int64_t time[64];
        CHECK(wm_window_count(c, 0u, p.n, &part, &n) != 0 && wm_cursor_error(c) == WM_E_ARG);
        CHECK(wm_window_count(c, 9u, 9u, &part, &n) != 0 && wm_cursor_error(c) == WM_E_ARG);
        CHECK(wm_extract_times(c, &some, 1u, &part, 1, bucket, second) != 0 && wm_cursor_error(c) == WM_E_ARG);
        CHECK(wm_times(c, 0u, 64u, &part, 1, time) != 0 && wm_cursor_error(c) == WM_E_ARG);
    }
    static uint64_t each[60];
    CHECK(wm_seconds_count(c, &(struct wm_interval){0u, p.n}, 1u, 3u, each) != 0 && wm_cursor_error(c) == WM_E_ARG);
    uint64_t sum = 0u;
    struct wm_run *const run = wm_runs(c, 1u);
    CHECK(run != NULL);
    run[0] = (struct wm_run){.pos = 1000u, .n = 100u};
    CHECK(wm_runs_count(c, 1u, 0u, 59u, NULL, &sum) != 0 && wm_cursor_error(c) == WM_E_ARG);
    wm_cursor_free(c);
    points_free(&p);
}

static int nobody(uint64_t pos, uint16_t bucket, void *ctx)
{
    *(uint64_t *)ctx += pos + bucket < UINT64_MAX;
    return 0;
}

/* Every question starts anew: whoever looks at the cursor's error after a right answer doesn't find the one of a question before. */
static void a_question_forgets_the_error_before(void)
{
    enum { WAYS = 19, K = 40, MANY_TIMES = WM_EXTRACT_MAX + 1 };
    struct points p;
    CHECK(points_make(&p, 5000u, 60u, 100u) == 0);
    struct wm_cursor *c = wm_cursor_new(p.wm);
    CHECK(c != NULL);
    static uint64_t counts[65536], pts[K + 1];
    static uint16_t bucket[5000], second[5000];
    static int64_t times[MANY_TIMES];
    struct wm_interval iv[K];
    for (size_t i = 0u; i <= K; i++)
        pts[i] = 125u * i;
    for (size_t i = 0u; i < K; i++)
        iv[i] = (struct wm_interval){pts[i], pts[i + 1u]};
    const struct wm_time_filter in = {.active = 1, .lo = 10u, .hi = 50u, .from = 7u, .end = 9u};
    for (unsigned way = 0u; way < WAYS; way++) {
        CHECK(wm_times(c, 0u, MANY_TIMES, &in, 1, times) != 0 && wm_cursor_error(c) == WM_E_ARG); /* too many */
        struct wm_order ask = {.bucket = 21u, .second = 5u};
        struct wm_run *run = way == 9u ? wm_runs(c, 1u) : NULL;
        uint64_t n = 0u;
        int found = 0, rc = -1;
        switch (way) {
        case 0u: rc = wm_range_count(c, 0u, p.n, 10u, 50u, &n); break;
        case 1u: rc = wm_range_count_many(c, iv, K, 10u, 50u, counts); break;
        case 2u: rc = wm_range_count_total(c, iv, K, 10u, 50u, &n); break;
        case 3u: rc = wm_range_count_partition(c, pts, K, 10u, 50u, counts, &n); break;
        case 4u: rc = wm_window_count(c, 0u, p.n, &in, &n); break;
        case 5u: rc = wm_window_count_many(c, iv, K, &in, counts); break;
        case 6u: rc = wm_window_count_total(c, iv, K, &in, &n); break;
        case 7u: rc = wm_window_count_partition(c, pts, K, &in, counts, &n); break;
        case 8u: rc = wm_seconds_count(c, iv, K, 21u, counts); break;
        case 9u:
            CHECK(run != NULL);
            run[0] = (struct wm_run){.pos = 1000u, .n = 100u};
            rc = wm_runs_count(c, 1u, 0u, 59u, NULL, &n);
            CHECK_EQ_U64(100u, n);
            break;
        case 10u: rc = wm_histogram_window(c, iv, K, 7u, 0u, 128u, counts); break;
        case 11u: rc = wm_order_many(c, iv, K, &ask, 1u, 0); break;
        case 12u: rc = wm_access(c, 77u, &bucket[0]); break;
        case 13u: rc = wm_select(c, 21u, 0u, &found, &n); break;
        case 14u: rc = wm_extract(c, 0u, 1000u, bucket); break;
        case 15u: rc = wm_extract_many(c, iv, K, 10u, 50u, 1, bucket); break;
        case 16u: rc = wm_extract_times(c, iv, K, &in, 1, bucket, second); break;
        case 17u: rc = wm_times(c, 0u, 1000u, &in, 1, times); break;
        default: rc = wm_range_positions(c, 0u, p.n, 10u, 50u, nobody, &n);
        }
        if (rc != 0 || wm_cursor_error(c) != WM_OK)
            printf("  question %u: %d, error %d\n", way, rc, (int)wm_cursor_error(c));
        CHECK(rc == 0 && wm_cursor_error(c) == WM_OK);
    }
    wm_cursor_free(c);
    points_free(&p);
}

/* A header may name any number of points: the size of their seconds must not go around and look like a small one. */
static void no_size_goes_around(void)
{
    const uint64_t most = UINT64_C(2046) << 32; /* with 16 bits each, 2,046 lie in a chunk, and a chunk's number has 32 bits */
    CHECK_EQ_U64(UINT64_C(4096) << 32, wm_seconds_bytes(most, 65536u));
    CHECK_EQ_U64(UINT64_MAX, wm_seconds_bytes(most + 1u, 65536u));
    CHECK_EQ_U64(UINT64_MAX, wm_seconds_bytes(UINT64_C(2046) << 52, 65536u)); /* 2^52 chunks of 2^12 bytes */
    CHECK_EQ_U64(UINT64_MAX, wm_seconds_bytes((UINT64_C(2046) << 52) + 1u, 65536u));
    CHECK_EQ_U64(UINT64_MAX, wm_seconds_bytes(UINT64_MAX, 2u));
    CHECK_EQ_U64(0u, wm_seconds_bytes(UINT64_MAX, 1u));
}

/* The program's writer, with much memory and with little, puts the same bytes into the file as the plain loops of write_seconds() and seal(). */
static void the_section_as_the_format_says(void)
{
    static const uint32_t steps[] = {2u, 3u, 10u, 60u, 300u, 1800u, 4096u, 65536u};
    static const uint32_t buckets[] = {1u, 2u, 3u, 40u, 5000u, 65536u};
    static const size_t sizes[] = {1u, 77u, 3000u, 100000u};
    unsigned too_large = 0u;
    for (unsigned round = 0u; round < 60u; round++) {
        struct points p;
        const uint32_t step = steps[check_rand() % 8u];
        const size_t full = 4092u * 8u / width(step - 1u); /* so many seconds has a chunk */
        const size_t n = round % 5u == 4u ? full * (1u + check_rand() % 2u) : sizes[check_rand() % 4u];
        CHECK(points_make(&p, n, step, buckets[check_rand() % 6u]) == 0);
        FILE *spool[2] = {tmpfile(), tmpfile()}, *out = tmpfile();
        uint64_t *each = calloc((size_t)p.last_bucket + 1u, sizeof *each), sum = 0u;
        CHECK(spool[0] != NULL && spool[1] != NULL && out != NULL && each != NULL);
        for (size_t i = 0u; i < p.n; i++) {
            const uint16_t v[2] = {p.bucket[i], p.second[i]};
            for (unsigned k = 0u; k < 2u; k++) {
                const unsigned char b[2] = {(unsigned char)v[k], (unsigned char)(v[k] >> 8)};
                CHECK(fwrite(b, 2u, 1u, spool[k]) == 1u);
            }
            each[p.bucket[i]]++;
            sum += p.second[i];
        }
        const char before[] = "what is in the file already";
        CHECK(fwrite(before, 1u, sizeof before, out) == sizeof before);
        const struct wm_params *time = wm_get_params(p.wm);
        struct seconds_in in = {.buckets = spool[0], .seconds = spool[1], .points = p.n, .sum = sum, .each = each, .time = time};
        uint32_t section = 0u;
        CHECK(seconds_write(out, sizeof before, &in, round % 3u == 0u ? 0u : check_rand() % 2000000u, &section) == BUILD_OK);
        CHECK(section == p.seconds_crc);
        CHECK(ftello(out) == (off_t)(sizeof before + p.index_at)); /* where the next part of the file goes */
        unsigned char *got = malloc(p.index_at);
        CHECK(got != NULL && fseeko(out, sizeof before, SEEK_SET) == 0 && fread(got, 1u, p.index_at, out) == p.index_at);
        CHECK(memcmp(got, p.file, p.index_at) == 0);
        CHECK(wm_seconds_bytes(p.n, p.step) == p.index_at);

        /* The temporary files don't say what they were told: a second, a bucket, a bucket that the file hasn't got, or a cut end */
        const size_t at = check_rand() % p.n;
        const unsigned which = round % 4u;
        FILE *bad = spool[which == 0u];
        unsigned char b[2];
        CHECK(fseeko(bad, (off_t)(2u * at), SEEK_SET) == 0 && fread(b, 2u, 1u, bad) == 1u);
        if (which == 3u) {
            CHECK(fflush(bad) == 0 && ftruncate(fileno(bad), (off_t)(2u * at)) == 0);
        } else {
            b[which == 2u] ^= (unsigned char)(which == 2u ? 0x80u : 1u);
            CHECK(fseeko(bad, (off_t)(2u * at), SEEK_SET) == 0 && fwrite(b, 2u, 1u, bad) == 1u);
        }
        CHECK(seconds_write(out, sizeof before, &in, check_rand() % 2000000u, &section) == BUILD_TEMP_ERROR);

        /* Or one is as large as the step, and another one is so much smaller that the sum is right */
        size_t one = 0u, two = 1u;
        while (two < p.n && p.second[one] + p.second[two] < p.step) { /* the largest one so far, and the next */
            one = p.second[two] > p.second[one] ? two : one;
            two++;
        }
        if (step < 65536u && two < p.n && which != 3u) { /* (a file that ends too early doesn't get so far) */
            const uint16_t v[2] = {(uint16_t)p.step, (uint16_t)(p.second[one] + p.second[two] - p.step)};
            const size_t place[2] = {one, two};
            b[which == 2u] ^= (unsigned char)(which == 2u ? 0x80u : 1u); /* as it was */
            CHECK(fseeko(bad, (off_t)(2u * at), SEEK_SET) == 0 && fwrite(b, 2u, 1u, bad) == 1u && fflush(bad) == 0);
            for (unsigned k = 0u; k < 2u; k++) {
                const unsigned char put[2] = {(unsigned char)v[k], (unsigned char)(v[k] >> 8)};
                CHECK(fseeko(spool[1], (off_t)(2u * place[k]), SEEK_SET) == 0 && fwrite(put, 2u, 1u, spool[1]) == 1u);
            }
            CHECK(seconds_write(out, sizeof before, &in, 2000000u, &section) == BUILD_TEMP_ERROR);
            too_large++;
        }
        free(got);
        free(each);
        fclose(out);
        fclose(spool[0]);
        fclose(spool[1]);
        points_free(&p);
    }
    CHECK(too_large > 10u);
}

const struct check_case seconds_cases[] = {
    {"the_section_as_the_format_says", "seconds in another order than the index's points, or packed wrongly, when they don't fit into the memory at once", the_section_as_the_format_says},
    {"windows_to_the_second", "a point beside a window's first or last second counted, or one on it not; rows with another second", windows_to_the_second},
    {"wrong_seconds_are_refused", "damaged seconds, or those of another file, taken for this one's", wrong_seconds_are_refused},
    {"wrong_bits_in_any_level_are_refused", "counts, rows or bins made of a damaged time index", wrong_bits_in_any_level_are_refused},
    {"many_moments_in_one_go", "a point in the wrong one of two bins that meet within a step, or in both", many_moments_in_one_go},
    {"whole_steps_need_no_seconds", "seconds read (or damage reported) where the time index alone has the answer", whole_steps_need_no_seconds},
    {"steps_only", "windows of files without seconds answered in another way than before; one that cuts a step not refused where no point lies", steps_only},
    {"a_question_forgets_the_error_before", "a right answer taken for a failure, because the cursor still has the error of the question before", a_question_forgets_the_error_before},
    {"no_size_goes_around", "a header with 2^63 points whose seconds seem to take a few bytes, because the size went around", no_size_goes_around},
};
const size_t seconds_cases_count = sizeof seconds_cases / sizeof *seconds_cases;
