/* test_ahead.c: what a question says that it will read (src/ahead.h) against what it reads then. The test decides which reads had to
 * wait for the disk, so nothing here depends on how fast this machine is. */
#define _POSIX_C_SOURCE 200809L /* mkstemp with -std=c11 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ahead.h"
#include "area.h"
#include "cache.h"
#include "geo.h"
#include "gpt2.h"
#include "suites.h"
#include "threadctx.h"
#include "tilefile.h"
#include "unit_files.h"
#include "wm.h"

enum { N = 600000, BUCKETS = 4000, BITS = 12, STEP = 600, FIRST = 1200000000 };

enum { UNKNOWN, SAID, HERE };

static struct {
    unsigned char *known; /* of each byte of the file */
    uint64_t size, levels; /* the time index's levels begin here */
    int slow;              /* what a read is said to be: 1 had to wait, 0 not, 2 only the first */
    uint64_t reads, words, said, first_reads, surprises, level_surprises, neighbors, rounds, unread, unread_points, outside, again;
    uint64_t end;  /* of the last word */
    int under_way; /* something was said, and nothing of it has been waited for */
} w;

static int seen(int said, uint64_t off, uint64_t n)
{
    if (n == 0u || off >= w.size || n > w.size - off) {
        w.outside++;
        return 0;
    }
    unsigned char *k = w.known + off;
    if (said) {
        w.again += off != w.end && k[0] == HERE; /* a longer piece is said in parts, which may begin anywhere */
        w.end = off + n;
        w.words++;
        w.under_way = 1;
        for (uint64_t i = 0u; i < n; i++) {
            w.said += k[i] == UNKNOWN;
            k[i] = k[i] == UNKNOWN ? SAID : k[i];
        }
        return 0;
    }
    /* If a border lies exactly between two blocks, the second one is read, too: its first key is checked (gpt2_lower_bound). */
    const int neighbor = off > 0u && off < w.levels && k[-1] == HERE;
    int unknown = 0, coming = 0;
    for (uint64_t i = 0u; i < n; i++) {
        unknown |= k[i] == UNKNOWN;
        coming |= k[i] == SAID;
        k[i] = HERE;
    }
    w.reads++;
    if (unknown) {
        w.neighbors += neighbor != 0;
        w.first_reads += !neighbor && w.words == 0u;
        w.surprises += !neighbor && w.words != 0u;
        w.level_surprises += w.words != 0u && off >= w.levels;
        w.rounds++;
    } else if (coming && w.under_way) { /* what was said at once comes at once */
        w.rounds++;
        w.under_way = 0;
    }
    return w.slow == 1 || (w.slow == 2 && w.reads == 1u);
}

/* The next question. `slow` as above. */
static void listen(int slow)
{
    unsigned char *known = w.known;
    const uint64_t size = w.size, levels = w.levels;
    memset(known, UNKNOWN, (size_t)size);
    memset(&w, 0, sizeof w);
    w.known = known, w.size = size, w.levels = levels, w.slow = slow, w.end = UINT64_MAX;
    (void)ahead_due(); /* whatever was read before */
    ahead_watch_for_test(seen);
}

static void stop_listening(void)
{
    ahead_watch_for_test(NULL);
    for (uint64_t i = 0u; i < w.size; i++) {
        w.unread += w.known[i] == SAID;
        w.unread_points += w.known[i] == SAID && i < w.levels;
    }
}

struct place {
    struct pt_rec *p;
    char path[64];
    struct tilefile tf;
};

/* Points in towns and anywhere, their times all over the file, which has them once more in the order of times. 0 or -1. */
static int make_place(struct place *m)
{
    uint64_t town[12];
    m->p = malloc(N * sizeof *m->p);
    snprintf(m->path, sizeof m->path, "/tmp/gpstiles_ut_ahead_XXXXXX");
    const int fd = mkstemp(m->path);
    if (m->p == NULL || fd < 0)
        return -1;
    close(fd);
    for (unsigned t = 0u; t < 12u; t++)
        town[t] = check_rand();
    for (size_t i = 0u; i < N; i++) {
        const uint64_t r = check_rand();
        const uint64_t code = i % 4u == 0u ? r : town[r % 12u] ^ (check_rand() >> (16u + i % 3u * 6u));
        const uint64_t bucket = i == 0u ? 0u : i == 1u ? BUCKETS - 1u : check_rand() % BUCKETS;
        m->p[i] = (struct pt_rec){code, FIRST + (int64_t)bucket * STEP};
    }
    if (build_by_time_file(m->path, m->p, N, STEP) != 0 || tilefile_open(m->path, &m->tf) != TILEFILE_OK)
        return -1;
    FILE *f = fopen(m->path, "rb");
    unsigned char head[512];
    if (f == NULL || fread(head, 1u, sizeof head, f) != sizeof head || fseek(f, 0, SEEK_END) != 0)
        return -1;
    w.size = (uint64_t)ftell(f);
    fclose(f);
    w.levels = 0u;
    for (unsigned i = 0u; i < 8u; i++)
        w.levels |= (uint64_t)head[344u + i] << (8u * i);
    w.known = malloc((size_t)w.size);
    return w.known != NULL ? 0 : -1;
}

static void end_place(struct place *m)
{
    tilefile_close(&m->tf);
    unlink(m->path);
    free(m->p);
    free(w.known);
    memset(&w, 0, sizeof w);
}

/* Some land around one of the points, and hours or months. */
static void make_question(const struct place *m, struct area_box *box, int64_t *t0, int64_t *t1)
{
    uint32_t x, y;
    const uint32_t half = UINT32_C(1) << (22u + check_rand() % 10u);
    geo_split(m->p[check_rand() % N].code, &x, &y);
    *box = (struct area_box){.x0 = x > half ? x - half : 0u, .y0 = y > half ? y - half : 0u,
                             .x1 = x < UINT32_MAX - half ? x + half : UINT32_MAX, .y1 = y < UINT32_MAX - half ? y + half : UINT32_MAX};
    const uint64_t lo = check_rand() % BUCKETS, many = check_rand() % 2u == 0u ? 6u : BUCKETS;
    *t0 = FIRST + (int64_t)lo * STEP;
    *t1 = *t0 + (int64_t)(check_rand() % many) * STEP;
}

static uint64_t count_points(const struct place *m, const struct area_box *box, int64_t t0, int64_t t1)
{
    uint64_t n = 0u;
    for (size_t i = 0u; i < N; i++) {
        uint32_t x, y;
        geo_split(m->p[i].code, &x, &y);
        n += x >= box->x0 && x <= box->x1 && y >= box->y0 && y <= box->y1 && m->p[i].ts >= t0 && m->p[i].ts <= t1;
    }
    return n;
}

static void all_reads_but_the_first_are_said_before(void)
{
    struct place m;
    uint64_t said = 0u, unread = 0u, words = 0u, reads = 0u, neighbors = 0u;
    CHECK(make_place(&m) == 0);
    for (unsigned ask = 0u; ask < 24u; ask++) {
        struct area_box box;
        int64_t t0, t1;
        make_question(&m, &box, &t0, &t1);
        const uint64_t in_time = count_points(&m, &box, t0, t1), ever = count_points(&m, &box, INT64_MIN, INT64_MAX);
        for (unsigned way = 0u; way < 8u; way++) { /* by time, by place, without a time, a histogram; each with a cache and without */
            struct blkcache *cache = way < 4u ? blkcache_new(16u) : NULL;
            uint64_t n = 0u;
            struct area_histogram h;
            tilefile_set_cache(&m.tf, cache);
            gpt2_set_way_for_test(way % 4u == 0u ? 2 : 1);
            listen(1);
            const int rc = way % 4u < 2u   ? area_count_checked_time(&m.tf, &box, t0, t1, &n, NULL)
                           : way % 4u == 2u ? area_count_checked(&m.tf, &box, &n, NULL)
                                            : area_histogram_checked(&m.tf, &box, 128u, &h, NULL);
            stop_listening();
            gpt2_set_way_for_test(0);
            tilefile_set_cache(&m.tf, NULL);
            blkcache_free(cache);
            CHECK(rc == AREA_OK);
            CHECK_EQ_U64(way % 4u < 2u ? in_time : ever, way % 4u == 3u ? h.total : n);
            CHECK(w.first_reads <= 1u && w.surprises == 0u);
            CHECK(w.outside == 0u);
#if !defined WM_TELL_MOST && !defined TIME_COUNT_BATCH_CAP /* builds with tiny batches: each batch goes down the levels by itself */
            CHECK(w.rounds <= w.neighbors + (way % 2u == 0u ? 2u : 2u + BITS)); /* the first read, the points, each level of the times */
#endif
            words += w.words, said += w.said, unread += w.unread, reads += w.reads, neighbors += w.neighbors;
        }
    }
    CHECK(words > 1000u && unread * 5u < said); /* what is said is mostly read, and not everything is said at once */
    CHECK(neighbors * 50u < reads);
    end_place(&m);
}

/* A tile says which times it reads, and its points if there are too few for a pyramid: these exactly, so nothing either of a box that was
 * asked for just before it. */
static void a_tile_says_which_times_it_reads(void)
{
    static uint64_t counts[GPT2_TILE_PIXELS];
    struct place m;
    uint64_t words = 0u;
    CHECK(make_place(&m) == 0);
    gpt2_set_way_for_test(1);
    for (unsigned ask = 0u; ask < 30u; ask++) {
        uint32_t x, y;
        const unsigned zoom = ask % 6u;
        const int64_t t0 = FIRST + (int64_t)(check_rand() % BUCKETS) * STEP, t1 = t0 + (int64_t)(check_rand() % BUCKETS) * STEP;
        geo_split(m.p[check_rand() % N].code, &x, &y);
        x = zoom == 0u ? 0u : x >> (32u - zoom);
        y = zoom == 0u ? 0u : y >> (32u - zoom);
        uint64_t n = 0u, want = 0u;
        for (size_t i = 0u; i < N; i++) {
            uint32_t px, py;
            geo_split(m.p[i].code, &px, &py);
            want += (zoom == 0u || (px >> (32u - zoom) == x && py >> (32u - zoom) == y)) && m.p[i].ts >= t0 && m.p[i].ts <= t1;
        }
        const int cached = ask / 6u % 2u == 0u;
        struct blkcache *cache = cached ? blkcache_new(16u) : NULL;
        struct area_box box;
        int64_t b0, b1;
        uint64_t any = 0u;
        make_question(&m, &box, &b0, &b1);
        listen(0);
        CHECK(area_count_checked_time(&m.tf, &box, b0, b1, &any, NULL) == AREA_OK);
        tilefile_set_cache(&m.tf, cache);
        listen(1);
        const int rc = tilefile_tile_counts_time(&m.tf, zoom, x, y, t0, t1, counts, &n);
        stop_listening();
        tilefile_set_cache(&m.tf, NULL);
        blkcache_free(cache);
        CHECK(rc == 0);
        CHECK_EQ_U64(want, n);
        CHECK(w.level_surprises <= 1u); /* behind a level that is all in the cache */
        CHECK(w.unread_points == 0u && w.outside == 0u && (!cached || w.again == 0u));
#ifndef WM_TELL_MOST
        CHECK(w.rounds <= 6u + 2u * BITS); /* its ends, its pixels, its points; and each level of the times, for all points and for each pixel */
#endif
        words += w.words;
    }
    gpt2_set_way_for_test(0);
    CHECK(words > 100u);
    end_place(&m);
}

/* Nothing is said while no read has to wait; nothing of what is in the cache; and one slow read is good for one look ahead. */
static void nothing_is_said_without_a_reason(void)
{
    struct place m;
    uint64_t reads = 0u, blocks = 0u, second = 0u, words = 0u;
    CHECK(make_place(&m) == 0);
    for (unsigned ask = 0u; ask < 40u; ask++) {
        struct area_box box;
        int64_t t0, t1;
        uint64_t n[4];
        make_question(&m, &box, &t0, &t1);
        gpt2_set_way_for_test(ask % 2u == 0u ? 1 : 2);
        for (unsigned turn = 0u; turn < 4u; turn++) { /* fast; the first read slow; slow; the same once more */
            static struct blkcache *cache;
            if (turn < 3u) {
                tilefile_set_cache(&m.tf, NULL);
                blkcache_free(cache);
                cache = blkcache_new(16u);
                tilefile_set_cache(&m.tf, cache);
            }
            listen(turn == 0u ? 0 : turn == 1u ? 2 : 1);
            CHECK(area_count_checked_time(&m.tf, &box, t0, t1, &n[turn], NULL) == AREA_OK);
            if (turn == 2u) { /* its neighbor to the east reads some of the same */
                const uint32_t wide = box.x1 - box.x0;
                struct area_box next = box;
                next.x0 += wide / 2u;
                next.x1 = box.x1 > UINT32_MAX - wide / 2u ? UINT32_MAX : box.x1 + wide / 2u;
                uint64_t more = 0u;
                const uint64_t before = w.words;
                CHECK(area_count_checked_time(&m.tf, &next, t0, t1, &more, NULL) == AREA_OK);
                CHECK(area_count_checked_time(&m.tf, &box, t0, t1, &more, NULL) == AREA_OK);
                CHECK_EQ_U64(n[turn], more);
                second += w.words > before;
            }
            stop_listening();
            CHECK_EQ_U64(n[0], n[turn]);
            CHECK(w.again == 0u);
            CHECK(turn != 0u || w.words == 0u);
            CHECK(turn != 3u || (w.words == 0u && w.reads == 0u));
            if (turn == 0u)
                reads += w.reads;
            if (turn == 1u && w.words > 0u) {
                blocks++;
                uint64_t levels = 0u;
                for (uint64_t i = w.levels; i < w.size; i++)
                    levels += w.known[i] == SAID;
                CHECK(ask % 2u != 0u || levels == 0u); /* by place: the points only, for nothing had to wait after them */
            }
            words += turn == 2u ? w.words : 0u;
            if (turn == 3u) {
                tilefile_set_cache(&m.tf, NULL);
                blkcache_free(cache);
                cache = NULL;
            }
        }
    }
    gpt2_set_way_for_test(0);
    CHECK(reads > 500u && blocks > 20u && second > 5u && words > 200u);
    end_place(&m);
}

static uint64_t heard;

static int hear(int said, uint64_t off, uint64_t size)
{
    heard += said ? size : 0u;
    return off == 0u;
}

static int no(void *ctx)
{
    return ctx != NULL;
}

static void after_its_end_an_answer_says_nothing_more(void)
{
    struct ahead a = {.fd = -1};
    heard = 0u;
    ahead_watch_for_test(hear);
    ahead_add(&a, 4096u, 4096u);
    threadctx_ask_later(0, no, NULL);
    CHECK(threadctx_ended(1));
    ahead_add(&a, 1u << 20, 4096u);
    ahead_end(&a);
    CHECK_EQ_U64(4096u, heard); /* what was known to be missing before */
    threadctx_ask_later(0, NULL, NULL);
    ahead_add(&a, 1u << 21, 4096u);
    ahead_end(&a);
    CHECK_EQ_U64(8192u, heard);
    ahead_watch_for_test(NULL);
}

const struct check_case ahead_cases[] = {
    {"all_reads_but_the_first_are_said_before",
     "a question that waits for the disk hundreds of times, one read after the other, because the system doesn't hear of some of them before: blocks at the box's edge, a level of the time index, hours that are read by time; or one that has the disk read what it doesn't need, or what lies outside the file (step 47)",
     all_reads_but_the_first_are_said_before},
    {"a_tile_says_which_times_it_reads",
     "a tile with a window of time that waits for each chunk of the time index, or has the blocks of the box before it read once more (step 47)",
     a_tile_says_which_times_it_reads},
    {"nothing_is_said_without_a_reason",
     "warm questions made slower by a system call for each block, or blocks read from the disk again although they are in the cache (step 47)",
     nothing_is_said_without_a_reason},
    {"after_its_end_an_answer_says_nothing_more",
     "an answer that ends because it takes too long, and then has all the blocks read that the cache has, as it says of each that it isn't there (step 52)",
     after_its_end_an_answer_says_nothing_more},
};
const size_t ahead_cases_count = sizeof ahead_cases / sizeof ahead_cases[0];
