/* test_timeorder.c: a .gpt2 that has its points once more, in the order of their times (src/gpt2.c), against counts made here
 * from the points themselves. */
#define _POSIX_C_SOURCE 200809L /* fseeko, ftello, mkstemp with -std=c11 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>

#include "area.h"
#include "build.h"
#include "for64.h"
#include "geo.h"
#include "gpt2.h"
#include "import.h"
#include "suites.h"
#include "threadctx.h"
#include "tilefile.h"
#include "unit_files.h"
#include "verify.h"
#include "wm.h"

enum { MOST = 20000, PIXELS = GPT2_TILE_PIXELS };

struct set {
    struct pt_rec p[MOST];
    size_t n;
    uint32_t step, buckets; /* the last bucket is buckets - 1 */
    int64_t first;          /* the first time: buckets are counted from it */
    int slot;               /* a slot of a grid begins there, and the first point comes later */
    int seconds;            /* the file is to know the points' seconds, too */
};

static FILE *open_tmp(void *ctx)
{
    (void)ctx;
    return tmpfile();
}

/* A file of the points in `s`, with little memory if `chunk` (codes) is small. Returns its bytes and their number, or NULL. */
static unsigned char *make(const struct set *s, int by_time, size_t chunk, size_t *size, struct tilefile *tf)
{
    FILE *in = tmpfile(), *runs = tmpfile(), *out = tmpfile();
    struct build *b = build_start(chunk, runs);
    unsigned char head[IMPORT_TIMED_HEADER_SIZE], rec[16], *bytes = NULL;
    int ok = in != NULL && runs != NULL && out != NULL && b != NULL;
    import_encode_timed_header(head, s->n);
    ok = ok && fwrite(head, 1u, sizeof head, in) == sizeof head;
    for (size_t i = 0u; ok && i < s->n; i++) {
        for (unsigned k = 0u; k < 8u; k++) {
            rec[k] = (unsigned char)(s->p[i].code >> (8u * k));
            rec[8u + k] = (unsigned char)((uint64_t)s->p[i].ts >> (8u * k));
        }
        ok = fwrite(rec, 1u, sizeof rec, in) == sizeof rec;
    }
    struct build_finish_opts opts = {.format = BUILD_FORMAT_V2, .pyr_thresh = 4096u, .time_step = s->step, .open_tmp = open_tmp, .by_time = by_time,
                                     .seconds = s->seconds, .has_grid = s->slot, .grid_anchor = s->slot ? s->first : 0};
    struct build_header h;
    size_t used = 0u;
    ok = ok && fseeko(in, 0, SEEK_SET) == 0 && build_add_mode(b, in, 2) == BUILD_OK && build_finish_opts(b, out, &opts, &h, &used) == BUILD_OK;
    build_free(b);
    if (ok && fseeko(out, 0, SEEK_END) == 0) {
        *size = (size_t)ftello(out);
        bytes = malloc(*size);
        ok = bytes != NULL && fseeko(out, 0, SEEK_SET) == 0 && fread(bytes, 1u, *size, out) == *size;
        ok = ok && (tf == NULL || tilefile_check(bytes, *size, tf) == TILEFILE_OK);
    }
    if (in != NULL)
        fclose(in);
    if (runs != NULL)
        fclose(runs);
    if (out != NULL)
        fclose(out);
    if (ok)
        return bytes;
    free(bytes);
    return NULL;
}

static uint32_t bucket_of(const struct set *s, size_t i)
{
    return (uint32_t)((uint64_t)(s->p[i].ts - s->first) / s->step);
}

/* A point's time as the file knows it. */
static int64_t time_of(const struct set *s, size_t i)
{
    return s->seconds ? s->p[i].ts : s->first + (int64_t)bucket_of(s, i) * s->step;
}

/* Points of many kinds: a few, or thousands of one bucket, exactly full blocks, all in one place, in towns, at the world's corners. */
static void make_set(struct set *s, unsigned kind)
{
    static const uint32_t buckets[] = {1u, 3u, 40u, 700u, 65536u};
    s->step = kind % 3u == 0u ? 1u : 3600u;
    s->seconds = kind / 3u % 2u != 0u;
    s->buckets = buckets[check_rand() % 5u];
    s->first = -5000000 + (int64_t)(check_rand() % 9000000u);
    s->n = kind % 7u == 0u ? 1u + check_rand() % 70u : kind % 7u == 1u ? 12305u : 1u + check_rand() % MOST;
    if (kind % 7u == 2u) { /* so many whole blocks per bucket */
        s->buckets = 4u;
        s->n = 4u * FOR64_SUPER;
    }
    if (kind % 7u == 3u) { /* one place: with few buckets, a bucket has several blocks that begin with the same key */
        s->buckets = buckets[kind / 7u % 5u];
        s->n = MOST - check_rand() % 2000u;
    }
    uint64_t town[5];
    for (unsigned t = 0u; t < 5u; t++)
        town[t] = check_rand();
    for (size_t i = 0u; i < s->n; i++) {
        uint64_t code = check_rand(), k = check_rand() % s->buckets;
        if (kind % 7u == 3u)
            code = town[0];
        else if (kind % 2u == 0u && i % 50u != 0u)
            code = town[i % 5u] ^ (code & ((UINT64_C(1) << (i % 5u * 9u + 4u)) - 1u));
        else if (i % 1000u < 2u)
            code = i % 2u == 0u ? 0u : UINT64_MAX;
        if (kind % 7u == 1u && i % 9u != 0u) /* most of them in one bucket: it has several blocks */
            k = s->buckets / 2u;
        if (kind % 7u == 2u)
            k = i / FOR64_SUPER;
        if (i == 0u || i == 1u)
            k = i == 0u ? 0u : s->buckets - 1u;
        s->p[i] = (struct pt_rec){code, s->first + (int64_t)k * s->step + (int64_t)(i > 0u ? check_rand() % s->step : 0u)};
    }
    if (s->n == 1u)
        s->buckets = 1u;
}

/* A box: the world, one place, or some land around a point or beside it; and some buckets, now and then none that has points. */
static void make_question(const struct set *s, struct area_box *q, uint32_t *lo, uint32_t *hi)
{
    uint32_t px, py;
    const uint32_t half = (uint32_t)(check_rand() >> (32u + check_rand() % 32u));
    geo_split(s->p[check_rand() % s->n].code, &px, &py);
    const uint32_t x = px + ((uint32_t)check_rand() & half), y = py + ((uint32_t)check_rand() & half);
    *q = (struct area_box){.x0 = x > half ? x - half : 0u, .y0 = y > half ? y - half : 0u,
                           .x1 = x < UINT32_MAX - half ? x + half : UINT32_MAX, .y1 = y < UINT32_MAX - half ? y + half : UINT32_MAX};
    if (check_rand() % 8u == 0u)
        *q = (struct area_box){.x1 = UINT32_MAX, .y1 = UINT32_MAX};
    const uint64_t corners = check_rand() % 12u; /* 0 to 2: one of them, or both, exactly on the point */
    if (corners == 0u || corners == 2u)
        *q = (struct area_box){.x0 = px, .y0 = py, .x1 = q->x1 >= px ? q->x1 : px, .y1 = q->y1 >= py ? q->y1 : py};
    if (corners == 1u || corners == 2u)
        *q = (struct area_box){.x0 = q->x0 <= px ? q->x0 : px, .y0 = q->y0 <= py ? q->y0 : py, .x1 = px, .y1 = py};
    *lo = (uint32_t)(check_rand() % s->buckets);
    *hi = check_rand() % 2u == 0u ? *lo : *lo + (uint32_t)(check_rand() % (s->buckets - *lo));
    if (check_rand() % 10u == 0u) /* up to the end, and past it */
        *hi = s->buckets - 1u + (uint32_t)(check_rand() % 3u) * 1000u;
}

/* A window for these steps. Returns 1 if each step is in it as a whole or not at all. */
static int make_window(const struct set *s, uint32_t lo, uint32_t hi, int64_t *t0, int64_t *t1)
{
    const int whole = !s->seconds || check_rand() % 3u == 0u;
    *t0 = s->first + (int64_t)lo * s->step + (whole ? 0 : (int64_t)(check_rand() % s->step));
    *t1 = s->first + (int64_t)hi * s->step + (!s->seconds ? 0 : whole ? (int64_t)s->step - 1 : (int64_t)(check_rand() % s->step));
    if (*t0 > *t1)
        *t1 = *t0;
    return whole || s->step == 1u;
}

static uint64_t blocks_by_time(const struct set *s)
{
    uint64_t *in = calloc(s->buckets, sizeof *in), blocks = 0u;
    if (in == NULL)
        return 0u;
    for (size_t i = 0u; i < s->n; i++)
        in[bucket_of(s, i)]++;
    for (uint32_t k = 0u; k < s->buckets; k++)
        blocks += (in[k] + FOR64_SUPER - 1u) / FOR64_SUPER;
    free(in);
    return blocks;
}

static void both_orders_give_the_same_answers(void)
{
    static struct set s;
    static uint64_t want[PIXELS], got[PIXELS];
    uint64_t few = 0u, many = 0u, cut = 0u;
    for (unsigned kind = 0u; kind < 42u; kind++) {
        make_set(&s, kind);
        size_t size = 0u, size2 = 0u;
        struct tilefile tf;
        unsigned char *bytes = make(&s, 1, 65536u, &size, &tf), *little = make(&s, 1, 700u, &size2, NULL);
        CHECK(bytes != NULL && little != NULL);
        CHECK(size == size2 && memcmp(bytes, little, size) == 0); /* written in one piece, or in many */
        struct verify_result r;
        CHECK(tilefile_verify_buf(bytes, size, &r) == VERIFY_OK);
        CHECK_EQ_U64(blocks_by_time(&s), r.time_blocks);
        CHECK(r.has_seconds == s.seconds);
        CHECK(gpt2_time_order_bytes(tf.v2) > r.time_blocks * 20u && gpt2_time_order_bytes(tf.v2) < size);

        for (unsigned ask = 0u; ask < 60u; ask++) {
            struct area_box q;
            uint32_t lo, hi;
            make_question(&s, &q, &lo, &hi);
            int64_t t0, t1;
            const int whole = make_window(&s, lo, hi, &t0, &t1);
            struct wm_time_filter window;
            wm_make_filter(wm_get_params(tilefile_wm(&tf)), t0, t1, &window);
            const uint64_t walks = window.active && !window.empty; /* with all points in the window, or none, there is nothing to walk through */
            uint64_t n = 0u;
            for (size_t i = 0u; i < s.n; i++) {
                uint32_t x, y;
                geo_split(s.p[i].code, &x, &y);
                n += x >= q.x0 && x <= q.x1 && y >= q.y0 && y <= q.y1 && time_of(&s, i) >= t0 && time_of(&s, i) <= t1;
            }
            few += n > 0u && n < 50u;
            many += n > 4096u;
            cut += n > 0u && !whole;
            for (int way = 0; way < 3; way++) {
                uint64_t c = UINT64_MAX;
                struct tilefile_explain ex;
                gpt2_set_way_for_test(way);
                tilefile_explain_reset();
                CHECK(area_count_checked_time(&tf, &q, t0, t1, &c, NULL) == AREA_OK);
                tilefile_explain_get(&ex);
                CHECK_EQ_U64(n, c);
                CHECK(way != 2 || (ex.ranks == 0u && ex.by_time == walks)); /* the time index isn't asked, not even for a part of a step */
            }
        }
        for (unsigned ask = 0u; ask < 20u; ask++) {
            struct area_box q;
            uint32_t lo, hi, x, y;
            make_question(&s, &q, &lo, &hi);
            int64_t t0, t1;
            (void)make_window(&s, lo, hi, &t0, &t1);
            const unsigned zoom = (unsigned)(check_rand() % (GEO_MAX_ZOOM + 1u));
            geo_split(s.p[check_rand() % s.n].code, &x, &y);
            x = zoom == 0u ? 0u : x >> (32u - zoom);
            y = zoom == 0u ? 0u : (y >> (32u - zoom)) ^ (check_rand() % 9u == 0u); /* now and then a neighbor, which may be empty */
            memset(want, 0, sizeof want);
            uint64_t n = 0u;
            for (size_t i = 0u; i < s.n; i++) {
                uint32_t px, py;
                geo_split(s.p[i].code, &px, &py);
                if ((zoom != 0u && (px >> (32u - zoom) != x || py >> (32u - zoom) != y)) || time_of(&s, i) < t0 || time_of(&s, i) > t1)
                    continue;
                want[(py >> (24u - zoom) & 255u) * 256u + (px >> (24u - zoom) & 255u)]++;
                n++;
            }
            for (int way = 0; way < 3; way++) {
                uint64_t c = UINT64_MAX;
                gpt2_set_way_for_test(way);
                CHECK(tilefile_tile_counts_time(&tf, zoom, x, y, t0, t1, got, &c) == 0);
                CHECK_EQ_U64(n, c);
                CHECK(memcmp(want, got, sizeof want) == 0);
            }
        }
        gpt2_set_way_for_test(0);
        tilefile_close(&tf);
        free(bytes);
        free(little);
    }
    CHECK(few > 100u && many > 50u && cut > 100u); /* or the test shows nothing */
}

/* 20,000 points all over the world in two hours, nearly all of them in the first: far more pixels than the seconds of are read at once. */
static void a_part_of_a_long_step(void)
{
    static struct set s;
    static uint64_t want[PIXELS], got[2][PIXELS];
    s = (struct set){.n = MOST, .step = 3600u, .buckets = 2u, .first = 1700000000, .seconds = 1};
    for (size_t i = 0u; i < s.n; i++)
        s.p[i] = (struct pt_rec){check_rand(), s.first + (int64_t)(i == 0u ? 0u : i < 9u ? 3600u + 400u * i : check_rand() % 3600u)};
    size_t size;
    struct tilefile tf;
    unsigned char *bytes = make(&s, 1, 65536u, &size, &tf);
    CHECK(bytes != NULL);
    for (unsigned ask = 0u; ask < 12u; ask++) {
        const int64_t t0 = s.first + (int64_t)(ask % 3u == 0u ? 0u : check_rand() % 1000u), t1 = s.first + (int64_t)(2600u + check_rand() % (ask % 2u == 0u ? 1000u : 4600u));
        uint64_t n = 0u;
        memset(want, 0, sizeof want);
        for (size_t i = 0u; i < s.n; i++) {
            uint32_t x, y;
            geo_split(s.p[i].code, &x, &y);
            if (s.p[i].ts >= t0 && s.p[i].ts <= t1) {
                want[(y >> 24) * 256u + (x >> 24)]++;
                n++;
            }
        }
        threadctx_end(); /* so that the question by time doesn't find the larger room that one by place has left */
        for (int way = 2; way > 0; way--) {
            uint64_t c = 0u;
            gpt2_set_way_for_test(way);
            CHECK(tilefile_tile_counts_time(&tf, 0u, 0u, 0u, t0, t1, got[way - 1], &c) == 0);
            CHECK_EQ_U64(n, c);
            CHECK(n > 8000u && memcmp(want, got[way - 1], sizeof want) == 0);
        }
    }
    gpt2_set_way_for_test(0);
    tilefile_close(&tf);
    free(bytes);
}

static int faster(const struct tilefile *tf, uint32_t lo, uint32_t hi, const struct gpt2_box *q)
{
    const struct wm_time_filter in = {.active = 1, .lo = lo, .hi = hi};
    return gpt2_time_order_faster(tf->v2, &in, q);
}

/* A window from the middle of an hour, asked of a file that doesn't know its points' seconds or isn't to use them: the tile of the corner (x0, y0)
 * says that this can't be, whichever way it takes. */
static int refuses_a_part(const struct tilefile *tf, uint32_t x0, uint32_t y0)
{
    static uint64_t px[PIXELS];
    const struct wm_time_filter part[2] = {{.active = 1, .lo = 500u, .hi = 501u, .from = 5u}, {.active = 1, .lo = 500u, .hi = 501u, .end = 5u}};
    int right = 1;
    for (int way = 0; way < 6; way++) {
        uint64_t n;
        enum gpt2_err_code err = GPT2_OK;
        gpt2_set_way_for_test(way / 2);
        right = right && gpt2_tile_counts_time(tf->v2, 12u, x0 >> 20, y0 >> 20, &part[way % 2], px, &n, &err) == -1 && err == GPT2_E_ARG;
    }
    gpt2_set_way_for_test(0);
    return right;
}

/* 20,000 points of a town in 1,000 hours: an hour is read by time, all but one of them by place; in the file without the points
 * by time everything is. */
static void short_windows_are_read_by_time(void)
{
    static struct set s;
    s = (struct set){.n = MOST, .step = 3600u, .buckets = 1000u, .first = 0};
    for (size_t i = 0u; i < s.n; i++)
        s.p[i] = (struct pt_rec){UINT64_C(0x123) << 48 | (check_rand() & UINT64_C(0xFFFFFFFFFFFF)), i < 2u ? (int64_t)i * 999 * 3600 : (int64_t)(check_rand() % 3600000u)};
    size_t size;
    struct tilefile tf, plain;
    unsigned char *bytes = make(&s, 1, 65536u, &size, &tf), *without = make(&s, 0, 65536u, &size, &plain);
    CHECK(bytes != NULL && without != NULL);
    uint32_t x0, y0;
    geo_split(UINT64_C(0x123) << 48 | UINT64_C(0x300000000000), &x0, &y0); /* the last quarter but a rim */
    const struct gpt2_box q = {geo_code(x0 + 999u, 0u), geo_code(x0 | 0x3FFFFFu, 0u), geo_code(0u, y0 + 999u), geo_code(0u, y0 | 0x3FFFFFu)};
    CHECK(faster(&tf, 500u, 500u, &q) == 1);
    CHECK(faster(&tf, 0u, 998u, &q) == 0);
    CHECK(faster(&tf, 1000u, 1000u, &q) == 0); /* no such bucket */
    CHECK(faster(&plain, 500u, 500u, &q) == 0 && gpt2_time_order_bytes(plain.v2) == 0u);
    uint64_t n;
    for (int hour = 0; hour < 2; hour++) { /* the same for the tile with the town */
        static uint64_t px[PIXELS];
        struct tilefile_explain ex;
        tilefile_explain_reset();
        CHECK(tilefile_tile_counts_time(&tf, 8u, x0 >> 24, y0 >> 24, hour * 500 * 3600, hour ? 500 * 3600 : 998 * 3600, px, &n) == 0 && n > 0u);
        tilefile_explain_get(&ex);
        CHECK_EQ_U64((uint64_t)hour, ex.by_time);
    }
    /* An hour from a file without the order of times, and a part of one from a file that doesn't know its points' seconds. */
    struct gpt2_cursor *c;
    for (int part = 0; part < 2; part++) {
        const struct wm_time_filter hour = {.active = 1, .from = part ? 5u : 0u};
        c = gpt2_cursor_new(part ? tf.v2 : plain.v2);
        CHECK(c != NULL && gpt2_time_order_count(c, &hour, &q, &n) == -1 && gpt2_cursor_error(c)->code == GPT2_E_ARG);
        gpt2_cursor_free(c);
    }
    CHECK(refuses_a_part(&tf, x0, y0));

    /* A window that ends after the last hour is one up to the last hour. */
    c = gpt2_cursor_new(tf.v2);
    CHECK(faster(&tf, 999u, UINT32_MAX, &q) == 1 && faster(&tf, 0u, UINT32_MAX, &q) == 0);
    uint64_t last[2], pixels[2];
    for (int past = 0; past < 2; past++) {
        static uint64_t px[PIXELS];
        const struct wm_time_filter hours = {.active = 1, .lo = 990u, .hi = past ? UINT32_MAX : 999u};
        CHECK(c != NULL && gpt2_time_order_count(c, &hours, &q, &last[past]) == 0);
        CHECK(gpt2_tile_counts_time(tf.v2, 8u, x0 >> 24, y0 >> 24, &hours, px, &pixels[past], NULL) == 0);
    }
    CHECK(last[0] > 0u && last[1] == last[0] && pixels[0] > last[0] && pixels[1] == pixels[0]);
    gpt2_cursor_free(c);
    tilefile_close(&tf);
    tilefile_close(&plain);
    free(bytes);
    free(without);

    /* With the points' seconds, a window from the middle of an hour to the middle of the next one is read by time, too. One that ends after the last
     * hour has all of it, whatever `end` says. */
    s.seconds = 1;
    CHECK((bytes = make(&s, 1, 65536u, &size, &tf)) != NULL);
    for (int tile = 0; tile < 2; tile++) {
        static uint64_t px[PIXELS];
        struct tilefile_explain ex;
        const struct area_box town = {.x0 = x0, .y0 = y0, .x1 = x0 | 0x3FFFFFu, .y1 = y0 | 0x3FFFFFu};
        uint64_t want = 0u; /* about 20 in the tile, and one or two in the box, or none */
        for (size_t i = 0u; i < s.n; i++) {
            uint32_t x, y;
            geo_split(s.p[i].code, &x, &y);
            want += s.p[i].ts >= 500 * 3600 + 1700 && s.p[i].ts <= 501 * 3600 + 1900 && (tile || (x >= town.x0 && x <= town.x1 && y >= town.y0 && y <= town.y1));
        }
        tilefile_explain_reset();
        CHECK(tile ? tilefile_tile_counts_time(&tf, 8u, x0 >> 24, y0 >> 24, 500 * 3600 + 1700, 501 * 3600 + 1900, px, &n) == 0
                   : area_count_checked_time(&tf, &town, 500 * 3600 + 1700, 501 * 3600 + 1900, &n, NULL) == AREA_OK);
        tilefile_explain_get(&ex);
        CHECK(n == want && (!tile || n > 0u) && ex.by_time == 1u);
    }
    c = gpt2_cursor_new(tf.v2);
    for (int past = 0; past < 2; past++) {
        const struct wm_time_filter hours = {.active = 1, .lo = 990u, .hi = past ? UINT32_MAX : 999u, .from = 1u, .end = past ? 1u : 0u};
        CHECK(c != NULL && gpt2_time_order_count(c, &hours, &q, &last[past]) == 0);
    }
    CHECK(last[0] > 0u && last[1] == last[0]);
    gpt2_cursor_free(c);
    gpt2_use_seconds(tf.v2, 0); /* as in a manifest with other files that don't know them */
    c = gpt2_cursor_new(tf.v2);
    const struct wm_time_filter part = {.active = 1, .lo = 500u, .hi = 501u, .from = 5u};
    CHECK(c != NULL && gpt2_time_order_count(c, &part, &q, &n) == -1 && gpt2_cursor_error(c)->code == GPT2_E_ARG);
    gpt2_cursor_free(c);
    CHECK(refuses_a_part(&tf, x0, y0));
    tilefile_close(&tf);
    free(bytes);
}

/* A segment of a manifest whose points begin after 16,000 minutes of its slot and go on for 31,000 (its time index begins with the slot then). A window from
 * long before them up to their first minute has one minute to be read, not the empty ones before it. */
static void a_window_from_before_the_first_point(void)
{
    enum { BEFORE = 16000, MINUTES = 31000 };
    static struct set s;
    s = (struct set){.n = MOST, .step = 60u, .first = 0, .slot = 1};
    for (size_t i = 0u; i < s.n; i++)
        s.p[i] = (struct pt_rec){check_rand() << 32 | check_rand(), (BEFORE + (int64_t)(i < 2u ? i * (MINUTES - 1u) : check_rand() % (i % 10u == 0u ? 10u : MINUTES))) * 60};
    size_t size;
    struct tilefile tf;
    unsigned char *bytes = make(&s, 1, 65536u, &size, &tf);
    CHECK(bytes != NULL);
    const struct area_box half = {.x1 = UINT32_MAX / 2u, .y1 = UINT32_MAX};
    const struct gpt2_box q = {0u, geo_code(half.x1, 0u), 0u, geo_code(0u, half.y1)};
    CHECK_EQ_U64(BEFORE, wm_bucket_of(wm_get_params(tilefile_wm(&tf)), BEFORE * 60));
    CHECK(faster(&tf, 0u, BEFORE, &q) == 1 && faster(&tf, BEFORE, BEFORE, &q) == 1 && faster(&tf, 0u, BEFORE + MINUTES - 2u, &q) == 0);
    CHECK(faster(&tf, 0u, BEFORE - 2u, &q) == 0); /* the empty ones only: no minute lies outside of the file */
    /* What it takes to find each minute's points by place is estimated without the empty ones, too: about the same with the first minute as without. */
    struct wm_time_filter ten, nine;
    CHECK(wm_make_filter(wm_get_params(tilefile_wm(&tf)), 0, (BEFORE + 9) * 60 + 59, &ten) == 0 && ten.active && ten.lo == 0u && ten.hi == BEFORE + 9u);
    CHECK(wm_make_filter(wm_get_params(tilefile_wm(&tf)), (BEFORE + 1) * 60, (BEFORE + 9) * 60 + 59, &nine) == 0 && nine.active && nine.lo == BEFORE + 1u && nine.hi == BEFORE + 9u);
    CHECK(fabs(ten.share * (double)MINUTES - 10.0) < 0.001 && fabs(nine.share * (double)MINUTES - 9.0) < 0.001);
    const uint64_t with = wm_walk_ns(tilefile_wm(&tf), &ten, 0, 60u, 2000u, 5u, MOST, 0), without = wm_walk_ns(tilefile_wm(&tf), &nine, 0, 60u, 2000u, 5u, MOST, 0);
    CHECK(without < with + with / 4u && with < without + without / 4u);
    struct gpt2_cursor *c = gpt2_cursor_new(tf.v2);
    CHECK(c != NULL);
    for (uint32_t last = BEFORE - 1u; last < BEFORE + 5u; last++) { /* the first of these windows has no points */
        const struct wm_time_filter in = {.active = 1, .hi = last};
        struct tilefile_explain ex;
        uint64_t want = 0u, n = 1u;
        for (size_t i = 0u; i < s.n; i++) {
            uint32_t x, y;
            geo_split(s.p[i].code, &x, &y);
            want += s.p[i].ts <= (int64_t)last * 60 && x <= half.x1;
        }
        CHECK(gpt2_time_order_count(c, &in, &q, &n) == 0);
        CHECK_EQ_U64(want, n);
        CHECK((want == 0u) == (last < BEFORE));
        tilefile_explain_reset();
        CHECK(area_count_checked_time(&tf, &half, INT64_MIN, (int64_t)last * 60 + 59, &n, NULL) == AREA_OK);
        tilefile_explain_get(&ex);
        CHECK_EQ_U64(want, n);
        CHECK_EQ_U64(last >= BEFORE, ex.by_time);
    }
    gpt2_cursor_free(c);
    tilefile_close(&tf);
    free(bytes);
}

/* 16 days with points in 8 hours of each and none in the 16 before. The window begins with such 16, and what it takes is estimated
 * from 16 of its hours: if they were the first ones, or all at the same time of day, reading 128 hours one by one would look like
 * nothing to do. */
static void a_long_window_is_not_judged_by_one_time_of_day(void)
{
    static struct set s;
    s = (struct set){.n = MOST, .step = 3600u, .buckets = 385u, .first = 0};
    for (size_t i = 0u; i < s.n; i++)
        s.p[i] = (struct pt_rec){check_rand() << 32 | check_rand(), i == 0u ? 0 : (int64_t)(i % 16u * 24u + 17u + i / 16u % 8u) * 3600};
    size_t size;
    struct tilefile tf;
    unsigned char *bytes = make(&s, 1, 65536u, &size, &tf);
    CHECK(bytes != NULL);
    const struct gpt2_box q = {geo_code(1000u, 0u), geo_code(UINT32_MAX - 1000u, 0u), geo_code(0u, 1000u), geo_code(0u, UINT32_MAX - 1000u)};
    CHECK(faster(&tf, 1u, 384u, &q) == 0 && faster(&tf, 1u, 16u, &q) == 1 && faster(&tf, 17u, 17u, &q) == 1);
    tilefile_close(&tf);
    free(bytes);
}

static int by_time_and_place(const void *a, const void *b)
{
    const struct pt_rec *const x = a, *const y = b;
    return x->ts != y->ts ? (x->ts < y->ts ? -1 : 1) : x->code != y->code ? (x->code < y->code ? -1 : 1) : 0;
}

static int by_place(const void *a, const void *b)
{
    const struct pt_rec *const x = a, *const y = b;
    return x->code != y->code ? (x->code < y->code ? -1 : 1) : 0;
}

/* What a window takes is judged from 16 of its steps: those of 8 blocks, and 8 that are chosen by the clock. If all of them were chosen by the clock, one wrong date would be enough to see only
 * empty ones; and if by points, those of the rush hours, while each of the others takes nearly as long. (With 1,000 seeds 0.87 to 1.023 times what all steps take one by one; if the steps are chosen
 * by their points and weighed by their blocks, 1.05 to 1.10 times in the third kind.) */
static void a_window_costs_what_its_steps_cost(void)
{
    enum { STEPS = 2000, LATE = 40 };
    static struct set s;
    uint64_t empty = 0u;
    for (unsigned kind = 0u; kind < 3u; kind++) { /* one point long before all others; points at any time; and half of them in two hours of each day */
        s = (struct set){.n = MOST, .step = 3600u, .buckets = STEPS, .first = 0};
        for (size_t i = 0u; i < s.n; i++) {
            const uint64_t any = check_rand() % STEPS, k = i < 2u ? i * (STEPS - 1u) : kind == 0u ? STEPS - LATE + any % LATE : kind == 2u && i % 2u != 0u ? any / 24u * 24u + 8u + any % 2u : any;
            s.p[i] = (struct pt_rec){check_rand(), (int64_t)(k < STEPS ? k : STEPS - 1u) * 3600};
        }
        size_t size;
        struct tilefile tf;
        unsigned char *bytes = make(&s, 1, 65536u, &size, &tf);
        CHECK(bytes != NULL);
        const struct gpt2_box most = {geo_code(1000u, 0u), geo_code(UINT32_MAX - 1000u, 0u), geo_code(0u, 1000u), geo_code(0u, UINT32_MAX - 1000u)};
        const struct gpt2_where where = {.box = &most};
        struct wm_time_filter in = {.active = 1, .lo = 0u, .hi = STEPS - 1u};
        uint64_t points, find, sum = 0u, steps = 0u;
        const uint64_t whole = gpt2_time_order_cost(tf.v2, &in, &where, &points, &find);
        for (uint32_t k = 0u; k < STEPS; k++) {
            in.lo = in.hi = k;
            const uint64_t its = gpt2_time_order_cost(tf.v2, &in, &where, &points, &find);
            empty = kind == 0u && k == 1u ? its : empty;
            sum += its;
        }
        CHECK(empty > 0u && whole > STEPS * empty && sum > STEPS * empty);
        const double of_all = (double)(whole - STEPS * empty) / (double)(sum - STEPS * empty);
        CHECK(of_all > 0.85 && of_all < 1.035);

        /* The groups of 64 in which 16 points lie that are spread evenly over all of them, and how many steps have nearly all points. */
        struct wm_interval group[GPT2_CHOSEN];
        struct gpt2_cursor *const c = gpt2_cursor_new(tf.v2);
        CHECK(c != NULL);
        qsort(s.p, s.n, sizeof *s.p, by_time_and_place);
        for (unsigned part = 0u; part < 2u; part++) { /* of the whole time, and of its last step */
            in.lo = part == 0u ? 0u : STEPS - 1u;
            in.hi = STEPS - 1u;
            size_t from = 0u;
            while (bucket_of(&s, from) < in.lo)
                from++;
            CHECK_EQ_U64(s.n - from, gpt2_chosen_points(tf.v2, &in, group, &steps));
            CHECK(part == 1u ? steps == 1u : kind == 0u ? steps > LATE / 2u && steps <= LATE + LATE / 8u : steps > STEPS / 5u * 4u && steps < STEPS / 8u * 9u);
            unsigned quarters[4] = {0u};
            for (unsigned i = 0u; i < GPT2_CHOSEN; i++) {
                uint64_t codes[64], block = 0u;
                size_t first = 0u, next = 0u; /* the step's points; each step with points has a block of its own */
                for (uint32_t k = 0u; k < STEPS; k++) {
                    for (first = next; next < s.n && bucket_of(&s, next) == k;)
                        next++;
                    if (next > first && block++ == group[i].a / FOR64_SUPER)
                        break;
                }
                const size_t at = first + (size_t)(group[i].a % FOR64_SUPER), n = (size_t)(group[i].b - group[i].a);
                CHECK(group[i].a % 64u == 0u && n > 0u && at + n <= next && (n == 64u || at + n == next) && at >= from);
                CHECK(gpt2_read_codes(c, 1, group[i].a, codes) == 0);
                for (size_t k = 0u; k < n; k++)
                    CHECK(codes[k] == s.p[at + k].code);
                quarters[(at - from) * 4u / (s.n - from)]++;
            }
            CHECK(s.n - from < 256u || (quarters[0] > 1u && quarters[1] > 1u && quarters[2] > 1u && quarters[3] > 1u));
        }
        in.lo = 100u;
        in.hi = 200u;
        CHECK(kind != 0u || gpt2_chosen_points(tf.v2, &in, group, &steps) == 0u);

        uint64_t codes[64]; /* by place */
        qsort(s.p, s.n, sizeof *s.p, by_place);
        for (size_t from = 0u; from < s.n; from += 64u) {
            CHECK(gpt2_read_codes(c, 0, from, codes) == 0);
            for (size_t k = 0u; k < 64u && from + k < s.n; k++)
                CHECK(codes[k] == s.p[from + k].code);
        }
        gpt2_cursor_free(c);
        tilefile_close(&tf);
        free(bytes);
    }
}

/* A golden file whose minutes 6 and 7 have each other's point in the order of times, under right checksums. `verify` refuses it. A
 * question can't see that, but for one thing: a tile's number of points is known from the points by place. */
static void points_of_another_bucket_are_noticed(void)
{
    static uint64_t px[PIXELS];
    struct tilefile tf;
    uint32_t x, y;
    uint64_t n = 0u;
    CHECK(tilefile_open("tests/golden/format/gpt2_by_time_other_points.gpt2", &tf) == TILEFILE_OK);
    geo_split(UINT64_C(0x38451FEC85A462B0), &x, &y); /* minute 7's */
    const int64_t minute = 1700000000 + 7 * 60;
    gpt2_set_way_for_test(1);
    CHECK(tilefile_tile_counts_time(&tf, 10u, x >> 22, y >> 22, minute, minute, px, &n) == 0 && n == 1u);
    gpt2_set_way_for_test(2);
    CHECK(tilefile_tile_counts_time(&tf, 10u, x >> 22, y >> 22, minute, minute, px, &n) != 0);
    gpt2_set_way_for_test(0);
    tilefile_close(&tf);
}

static uint64_t le64(const unsigned char *p)
{
    uint64_t v = 0u;
    for (unsigned k = 8u; k-- > 0u;)
        v = v << 8 | p[k];
    return v;
}

static void set_le(unsigned char *p, uint64_t v, unsigned bytes)
{
    for (unsigned k = 0u; k < bytes; k++)
        p[k] = (unsigned char)(v >> (8u * k));
}

/* Every bit of the tables counts, and a block with a wrong bit gives an error or isn't needed, but never a wrong number. */
static void damage_is_noticed(void)
{
    static struct set s;
    s = (struct set){.n = 15000u, .step = 60u, .buckets = 9u, .first = 1700000000};
    size_t size;
    struct tilefile tf;
    unsigned char *bytes = NULL;
    uint64_t off, len, wm, pidx_end;
    const uint64_t tables = 9u * 20u + 8u + 9u * 8u;
    do { /* until there are zeros to damage before the section, and behind it: at each place one file in eight has none */
        free(bytes);
        for (size_t i = 0u; i < s.n; i++)
            s.p[i] = (struct pt_rec){check_rand() >> 20 << 20, s.first + (int64_t)(i < 9u ? i : check_rand() % 9u) * 60};
        bytes = make(&s, 1, 65536u, &size, NULL);
        CHECK(bytes != NULL && memcmp(bytes + 408, "TORD", 4u) == 0);
        off = le64(bytes + 416), len = le64(bytes + 424), wm = le64(bytes + 344);
        pidx_end = le64(bytes + 320) + 32u * le64(bytes + 288);
    } while (off == pidx_end || wm == off + len);
    uint64_t right[9], errors = 0u;
    for (uint32_t k = 0u; k < 9u; k++) {
        right[k] = 0u;
        for (size_t i = 0u; i < s.n; i++)
            right[k] += bucket_of(&s, i) == k && s.p[i].code >> 63 == 0u;
    }
    const struct area_box north = {.x1 = UINT32_MAX, .y1 = UINT32_MAX / 2u};
    gpt2_set_way_for_test(2);
    for (unsigned t = 0u; t < 1500u; t++) {
        const uint64_t at = t < 600u ? off + len - tables + check_rand() % tables : t < 700u ? pidx_end + check_rand() % (off - pidx_end)
                          : t < 800u ? off + len + check_rand() % (wm - off - len) : off + check_rand() % (len - tables);
        const unsigned char bit = (unsigned char)(1u << (check_rand() % 8u));
        bytes[at] ^= bit;
        struct verify_result r;
        CHECK(tilefile_verify_buf(bytes, size, &r) == VERIFY_CORRUPT);
        const enum tilefile_status st = tilefile_check(bytes, size, &tf);
        CHECK(st == (t < 800u ? TILEFILE_CORRUPT : TILEFILE_OK));
        if (st == TILEFILE_OK) {
            for (uint32_t k = 0u; k < 9u; k++) {
                uint64_t n = 0u;
                const int rc = area_count_checked_time(&tf, &north, s.first + 60 * (int64_t)k, s.first + 60 * (int64_t)k, &n, NULL);
                CHECK(rc == AREA_DATA_ERROR || (rc == AREA_OK && n == right[k]));
                errors += rc != AREA_OK;
            }
            tilefile_close(&tf);
        }
        bytes[at] ^= bit;
    }
    gpt2_set_way_for_test(0);
    CHECK_EQ_U64(700u, errors); /* each bucket has one block, and the box needs all of them */
    free(bytes);

    /* A block's end 33,000 bytes later, under right checksums: no block is that long, and nobody may read it into his buffer. */
    for (size_t i = 0u; i < MOST; i++)
        s.p[i] = (struct pt_rec){check_rand(), s.first};
    s.n = MOST;
    s.buckets = 1u;
    CHECK((bytes = make(&s, 1, 65536u, &size, NULL)) != NULL);
    unsigned char *dir = bytes + le64(bytes + 416) + le64(bytes + 424) - (5u * 20u + 8u + 8u), *second = dir + 5u * 8u + 8u;
    CHECK(le64(second) - le64(second - 8) < 33000u && le64(bytes + 24) == MOST);
    set_le(second, le64(second) + 33000u, 8u);
    set_le(bytes + 412, crc32(0u, dir, 5u * 20u + 8u + 8u), 4u);
    set_le(bytes + 16, 0u, 4u);
    set_le(bytes + 16, crc32(0u, bytes, 512u), 4u);
    struct verify_result r;
    CHECK(tilefile_verify_buf(bytes, size, &r) == VERIFY_CORRUPT && strncmp(r.message, "superblock 0 by time", 20u) == 0);
    CHECK(tilefile_check(bytes, size, &tf) == TILEFILE_CORRUPT);
    free(bytes);
}

const struct check_case timeorder_cases[] = {
    {"both_orders_give_the_same_answers",
     "a count or a tile of a short window that is wrong because it was read from the points in the order of their times: a bucket's first or last block left out, points of the next bucket counted, a block that the box's edge cuts taken for one inside, a pixel at the tile's edge; or, if the window has only a part of a step, the seconds of other points looked at; or a file that depends on --mem (steps 47 and 49)",
     both_orders_give_the_same_answers},
    {"a_part_of_a_long_step",
     "a tile whose pixels get the points of others, or a write behind the room for them, when a step has more points than the seconds of are read at once (step 49)",
     a_part_of_a_long_step},
    {"short_windows_are_read_by_time",
     "an hour of a year still read by place, or a whole year bucket by bucket; a file without the points by time taken for one with them (step 47); or a window that begins in the middle of an hour answered the slow way (step 49)",
     short_windows_are_read_by_time},
    {"a_window_from_before_the_first_point",
     "the last minutes of a window answered the slow way in the segment where it ends, or that segment's empty minutes read one by one, because the window begins before its points (step 49)",
     a_window_from_before_the_first_point},
    {"a_long_window_is_not_judged_by_one_time_of_day",
     "weeks read hour by hour because the hours that the estimate looks at are all at night (step 47)",
     a_long_window_is_not_judged_by_one_time_of_day},
    {"a_window_costs_what_its_steps_cost",
     "a window of a month that seems to be empty because one point of the file has a date of 1980, or 16 looks that all go to the same few points (step 51)",
     a_window_costs_what_its_steps_cost},
    {"damage_is_noticed",
     "a wrong number, or no complaint from gpstiles verify, when a bit has changed in the points in the order of their times, in their directory or between the parts of the file (step 47)",
     damage_is_noticed},
    {"points_of_another_bucket_are_noticed",
     "a tile drawn from points by time although their number isn't the one that the points by place give; every checksum is right (step 47)",
     points_of_another_bucket_are_noticed},
};
const size_t timeorder_cases_count = sizeof timeorder_cases / sizeof timeorder_cases[0];
