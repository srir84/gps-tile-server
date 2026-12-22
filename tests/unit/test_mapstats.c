/* test_mapstats.c: the statistics of several files seen as one (src/mapstats.c) and the notes that keep them exact when files
 * come and go, against counts made here from the points themselves. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "geo.h"
#include "mapstats.h"
#include "radix.h"
#include "suites.h"
#include "tilefile.h"

enum { FILES = 12, MAX_N = 3000, PLACES = 2 * MAPSTATS_PEAKS };

struct points {
    uint64_t *code;
    size_t n;
    unsigned char *bytes; /* the same as a .gpt2 file */
    struct tilefile tf;
};

static int by_value(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static int make_file(struct points *p)
{
    FILE *in = tmpfile(), *runs = tmpfile(), *out = tmpfile();
    int rc = -1;
    if (in != NULL && runs != NULL && out != NULL) {
        for (size_t i = 0u; i < p->n; i++) {
            unsigned char b[8];
            for (unsigned k = 0u; k < 8u; k++)
                b[k] = (unsigned char)(p->code[i] >> (8u * k));
            if (fwrite(b, 1, 8, in) != 8u)
                abort();
        }
        rewind(in);
        struct build *b = build_start(p->n * 16u + 65536u, runs);
        struct build_header h;
        size_t used = 0u;
        long size = 0;
        if (b != NULL && build_add(b, in) == BUILD_OK && build_finish_format(b, out, BUILD_FORMAT_V2, 4096u, &h, &used) == BUILD_OK &&
            fseek(out, 0, SEEK_END) == 0 && (size = ftell(out)) > 0 && fseek(out, 0, SEEK_SET) == 0) {
            p->bytes = malloc((size_t)size);
            if (p->bytes != NULL && fread(p->bytes, 1, (size_t)size, out) == (size_t)size)
                rc = tilefile_check(p->bytes, (size_t)size, &p->tf) == TILEFILE_OK ? 0 : -1;
        }
        build_free(b);
    }
    if (in != NULL)
        fclose(in);
    if (runs != NULL)
        fclose(runs);
    if (out != NULL)
        fclose(out);
    return rc;
}

/* The first, the last, and the points 5% from each end, of one coordinate sorted. */
static void ends(const uint64_t *code, size_t n, int axis, uint32_t out[4])
{
    uint64_t *v = malloc(n * sizeof *v);
    if (v == NULL)
        abort();
    for (size_t i = 0u; i < n; i++) {
        uint32_t x = 0u, y = 0u;
        geo_split(code[i], &x, &y);
        v[i] = axis == 0 ? x : y;
    }
    qsort(v, n, sizeof *v, by_value);
    out[0] = (uint32_t)v[0];
    out[1] = (uint32_t)v[n - 1u];
    out[2] = (uint32_t)v[n / 20u];
    out[3] = (uint32_t)v[n - 1u - n / 20u];
    free(v);
}

static void oracle(uint64_t *code, size_t n, struct build_header *h)
{
    uint32_t x[4], y[4];
    memset(h, 0, sizeof *h);
    h->count = n;
    qsort(code, n, sizeof *code, by_value);
    ends(code, n, 0, x);
    ends(code, n, 1, y);
    h->min_x = x[0];
    h->max_x = x[1];
    h->min_y = y[0];
    h->max_y = y[1];
    h->view_min_x = x[2] & 0xFFFF0000u;
    h->view_min_y = y[2] & 0xFFFF0000u;
    h->view_max_x = x[3] | 0xFFFFu;
    h->view_max_y = y[3] | 0xFFFFu;
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++) {
        for (size_t i = 0u, first = 0u; i < n; i++) {
            if (code[i] >> (48u - 2u * z) != code[first] >> (48u - 2u * z))
                first = i;
            if (i - first + 1u > h->max_pixel_count[z])
                h->max_pixel_count[z] = i - first + 1u;
        }
    }
}

/* Points as they come in life: places many of them share, exactly or to within some metres, and others anywhere. */
static void make_points(struct points *p, unsigned kind, const uint32_t place[PLACES][2])
{
    p->n = 1u + (size_t)(check_rand() % MAX_N >> (check_rand() % 8u));
    for (size_t i = 0u; i < p->n; i++) {
        uint32_t x = (uint32_t)check_rand(), y = (uint32_t)check_rand();
        const unsigned at = (unsigned)(check_rand() % PLACES * (check_rand() % PLACES) / PLACES), blur = (unsigned)(check_rand() % 24u);
        if (kind == 1u || (kind == 2u && i % 8u != 0u)) {
            x = place[at][0] + (i % 3u == 0u ? x >> (31u - blur) : 0u);
            y = place[at][1] + (i % 3u == 0u ? y >> (31u - blur) : 0u);
        } else if (kind == 3u) {
            x = place[0][0]; /* all in one point */
            y = place[0][1];
        } else if (kind == 4u) { /* where the world ends in the east and in the south: the last buckets and pixels */
            x = UINT32_MAX - (i % 3u == 0u ? 0u : i % 3u == 1u ? (uint32_t)at : x >> (31u - blur));
            y = UINT32_MAX - (i % 3u == 0u ? 0u : i % 3u == 1u ? (uint32_t)at : y >> (31u - blur));
        }
        p->code[i] = geo_code(x, y);
    }
}

static void close_file(struct points *p)
{
    tilefile_close(&p->tf);
    free(p->bytes);
}

/* 1 if every number in the notes is true about these n points, sorted. `best`: and the noted pixels are the densest. */
static int notes_are_true(const struct mapstats_notes *notes, const uint64_t *code, size_t n, int best)
{
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++) {
        const struct mapstats_zoom *zn = &notes->zoom[z];
        const unsigned shift = 48u - 2u * z;
        unsigned found = 0u, noted = 0u;
        uint64_t others = 0u, least = UINT64_MAX;
        for (unsigned k = 0u; k < MAPSTATS_PEAKS; k++)
            noted += zn->count[k] > 0u;
        for (size_t i = 0u; i < n;) {
            size_t end = i;
            while (end < n && code[end] >> shift == code[i] >> shift)
                end++;
            unsigned k = 0u;
            while (k < MAPSTATS_PEAKS && (zn->count[k] == 0u || zn->pixel[k] != code[i] >> shift))
                k++;
            if (k == MAPSTATS_PEAKS) {
                others = end - i > others ? end - i : others;
            } else if (zn->count[k] != end - i) {
                return 0;
            } else {
                found++;
                least = zn->count[k] < least ? zn->count[k] : least;
            }
            i = end;
        }
        if (found != noted || others > zn->rest || (best && (others != zn->rest || others > least || (others > 0u && noted < MAPSTATS_PEAKS))))
            return 0;
    }
    uint64_t *hist = malloc(MAPSTATS_BUCKETS * sizeof *hist);
    if (hist == NULL)
        abort();
    int ok = 1;
    for (unsigned e = 0u; e < 4u; e++) {
        const struct mapstats_edge *en = &notes->edge[e];
        memset(hist, 0, MAPSTATS_BUCKETS * sizeof *hist);
        for (size_t i = 0u; i < n; i++) {
            uint32_t at[2] = {0u, 0u};
            geo_split(code[i], &at[0], &at[1]);
            hist[at[e % 2u] >> 16]++;
        }
        uint64_t before = 0u;
        for (uint64_t b = 0u; b < en->first; b++)
            before += hist[b];
        ok = ok && en->before == before && memcmp(en->near, hist + en->first, sizeof en->near) == 0;
    }
    free(hist);
    return ok;
}

/* The number at `word` of the notes, as they are written to a file. */
static void change_word(struct mapstats_notes *notes, size_t word, uint64_t add)
{
    uint64_t v = 0u;
    memcpy(&v, (unsigned char *)notes + 8u * word, sizeof v);
    v += add;
    memcpy((unsigned char *)notes + 8u * word, &v, sizeof v);
}

/* As many threads as there are parts, however small the files and whatever machine this is. */
static void use_parts(unsigned parts)
{
    mapstats_parts = parts;
}

static void statistics_stay_exact_when_files_come_and_go(void)
{
    struct points *set = calloc(FILES, sizeof *set);
    uint64_t *all = malloc((size_t)FILES * MAX_N * sizeof *all), *room = malloc((size_t)FILES * MAX_N * sizeof *room);
    CHECK(set != NULL && all != NULL && room != NULL);
    unsigned grew = 0u, shrank = 0u, both = 0u, unsure[2] = {0u, 0u}, untrue = 0u;
    for (unsigned round = 0u; round < 50u; round++) {
        uint32_t place[PLACES][2];
        for (unsigned i = 0u; i < PLACES; i++) {
            /* Every second place next to the one before, across a line between two pixels of some zoom. */
            const uint32_t line = UINT32_C(1) << (check_rand() % 24u);
            place[i][0] = i % 2u == 0u ? ((uint32_t)check_rand() | (line - 1u)) & ~line : place[i - 1u][0] + 1u;
            place[i][1] = i % 2u == 0u ? (uint32_t)check_rand() : place[i - 1u][1];
        }
        uint32_t n = 0u;
        struct mapstats_notes known;
        uint64_t known_count = 0u;
        for (unsigned change = 0u; change < 8u; change++) {
            unsigned char fresh[FILES] = {0};
            struct points old[FILES];
            const struct tilefile *files[FILES], *gone[FILES];
            uint32_t gone_n = 0u;
            const unsigned kind = change % 3u; /* files come; files go (then some come too, or not) */
            for (uint32_t less = kind == 2u && n > 1u ? 1u + (uint32_t)(check_rand() % (n - 1u)) : 0u; less > 0u; less--) {
                uint32_t i = (uint32_t)(check_rand() % n);
                old[gone_n++] = set[i];
                set[i] = set[--n];
            }
            uint32_t more = kind != 2u || change % 2u == 1u ? 1u + (uint32_t)(check_rand() % 3u) : 0u;
            for (; more > 0u && n + gone_n < FILES; more--) {
                struct points *p = &set[n];
                p->code = NULL;
                for (unsigned r = 0u; r < FILES && p->code == NULL; r++) { /* a piece of the room that no file uses */
                    uint64_t *piece = room + (size_t)r * MAX_N;
                    int used = 0;
                    for (uint32_t i = 0u; i < n; i++)
                        used |= set[i].code == piece;
                    for (uint32_t i = 0u; i < gone_n; i++)
                        used |= old[i].code == piece;
                    p->code = used ? NULL : piece;
                }
                make_points(p, round % 5u, (const uint32_t(*)[2])place);
                CHECK(make_file(p) == 0);
                fresh[n++] = 1u;
            }
            size_t points = 0u;
            unsigned came = 0u;
            for (uint32_t i = 0u; i < n; i++) {
                files[i] = &set[i].tf;
                came += fresh[i];
                memcpy(all + points, set[i].code, set[i].n * sizeof *all);
                points += set[i].n;
            }
            for (uint32_t i = 0u; i < gone_n; i++)
                gone[i] = &old[i].tf;
            struct build_header want, got;
            struct mapstats_notes notes, now;
            oracle(all, points, &want); /* sorts them */
            use_parts(1u + (unsigned)(check_rand() % RADIX_MAX_THREADS));
            CHECK(mapstats_read_all(files, n, NULL, 0u, NULL, &notes, &got, NULL, 0u) == 0);
            CHECK(memcmp(&want, &got, sizeof want) == 0 && notes_are_true(&notes, all, points, 1));
            if (known_count > 0u) {
                const int rc = mapstats_change(files, fresh, n, gone, gone_n, &known, known_count, &now, &got);
                CHECK(rc == 0 || rc == 1);
                if (rc == 0) {
                    CHECK(memcmp(&want, &got, sizeof want) == 0 && notes_are_true(&now, all, points, 0));
                    grew += came > 0u && gone_n == 0u;
                    shrank += came == 0u && gone_n > 0u;
                    both += came > 0u && gone_n > 0u;
                    notes = now; /* and the next change starts from these */
                }
                unsure[gone_n > 0u] += rc == 1;
            }
            /* The verifier takes these notes, and not with any one number changed. */
            CHECK(mapstats_read_all(files, n, NULL, 0u, &notes, &now, &got, NULL, 0u) == 0);
            for (unsigned t = 0u; t < 6u; t++) {
                struct mapstats_notes bad = notes;
                change_word(&bad, check_rand() % MAPSTATS_NOTES_WORDS, t % 2u == 0u ? 1u : UINT64_MAX);
                int rc = mapstats_read_all(files, n, NULL, 0u, &bad, &now, &got, NULL, 0u);
                got.count = points;
                CHECK(rc == 0 || rc == -3);
                CHECK((rc == 0) == (mapstats_from_notes(&bad, &got) == 0 && notes_are_true(&bad, all, points, 0)));
                untrue += rc != 0;
            }
            known = notes;
            known_count = points;
            for (uint32_t i = 0u; i < gone_n; i++)
                close_file(&old[i]);
        }
        while (n > 0u)
            close_file(&set[--n]);
    }
    use_parts(0u);
    CHECK(grew > 40u && shrank > 15u && both > 15u && unsure[0] > 10u && unsure[1] > 10u && untrue > 200u); /* or the test shows nothing */
    free(room);
    free(all);
    free(set);
}

/* Enough points for several threads: pixels go on where one thread stops and the next begins. */
static void many_threads_count_like_one(void)
{
    enum { N = 400000 };
    struct points *set = calloc(2u, sizeof *set);
    uint64_t *all = malloc(2u * (size_t)N * sizeof *all);
    CHECK(set != NULL && all != NULL);
    use_parts(5u);
    for (unsigned kind = 0u; kind < 4u; kind++) {
        for (unsigned f = 0u; f < 2u; f++) {
            set[f].n = N;
            set[f].code = malloc(N * sizeof *set[f].code);
            CHECK(set[f].code != NULL);
            for (size_t i = 0u; i < N; i++) {
                const uint32_t x = (uint32_t)check_rand(), y = (uint32_t)check_rand();
                /* Everything in the first point of the curve; in 5 places; all over the world and one point in 4 in one; or in
                 * a harbour: one pixel up to zoom 7, so that each thread's part begins and ends in the middle of it. */
                set[f].code[i] = kind == 0u               ? 0u
                                 : kind == 1u             ? geo_code((x % 5u) << 29, (x % 5u) << 28)
                                 : kind == 3u             ? geo_code((9u << 28) + (x >> 15), (5u << 28) + (y >> 15))
                                 : (y & 3u) == 0u         ? geo_code(1u << 31, 3u)
                                                          : geo_code(x, y);
            }
            CHECK(make_file(&set[f]) == 0);
            memcpy(all + (size_t)f * N, set[f].code, N * sizeof *all);
        }
        const struct tilefile *files[2] = {&set[0].tf, &set[1].tf};
        struct build_header want, got;
        struct mapstats_notes notes;
        oracle(all, 2u * (size_t)N, &want);
        CHECK(mapstats_read_all(files, 2u, NULL, 0u, NULL, &notes, &got, NULL, 0u) == 0);
        CHECK(memcmp(&want, &got, sizeof want) == 0 && notes_are_true(&notes, all, 2u * (size_t)N, 1));
        for (unsigned f = 0u; f < 2u; f++) {
            close_file(&set[f]);
            free(set[f].code);
        }
    }
    use_parts(0u);
    free(all);
    free(set);
}

/* A rollup is compared with the files it stands for, code by code, wherever the threads cut the curve. */
static void another_rollup_is_noticed(void)
{
    enum { N = 20000, SITES = 3000 };
    uint64_t *code = malloc(5u * (size_t)N * sizeof *code);
    CHECK(code != NULL);
    struct points set[3], roll;
    const struct tilefile *files[3];
    for (unsigned f = 0u; f < 3u; f++) {
        set[f] = (struct points){.code = code + (size_t)f * N, .n = N};
        for (size_t i = 0u; i < N; i++) {
            const uint32_t at = (uint32_t)(check_rand() % SITES);
            set[f].code[i] = geo_code(at * 1431655u, at % 7u << 29);
        }
        CHECK(make_file(&set[f]) == 0);
        files[f] = &set[f].tf;
    }
    roll = (struct points){.code = code + 3u * (size_t)N, .n = 2u * (size_t)N}; /* of the first and the last */
    for (unsigned t = 0u; t < 24u; t++) {
        memcpy(roll.code, set[0].code, N * sizeof *code);
        memcpy(roll.code + N, set[2].code, N * sizeof *code);
        roll.n = 2u * (size_t)N;
        const size_t at = (size_t)(check_rand() % roll.n);
        if (t % 4u == 1u)
            roll.code[at] ^= UINT64_C(1) << (check_rand() % 64u); /* one point elsewhere */
        else if (t % 4u == 2u)
            roll.code[at] = roll.code[--roll.n]; /* one is missing */
        else if (t % 4u == 3u)
            roll.code[at] = roll.code[(at + 1u) % roll.n] = UINT64_MAX; /* two behind all others */
        CHECK(make_file(&roll) == 0);
        struct mapstats_notes notes;
        struct build_header h;
        char err[128];
        use_parts(1u + t % RADIX_MAX_THREADS);
        CHECK(mapstats_read_all(files, 3u, &roll.tf, 5u, NULL, &notes, &h, err, sizeof err) == (t % 4u == 0u ? 0 : -3));
        CHECK(t % 4u == 0u || strstr(err, "the rollup's points") != NULL);
        CHECK(t % 4u != 0u || h.count == 3u * (size_t)N);
        close_file(&roll);
    }
    use_parts(0u);
    for (unsigned f = 0u; f < 3u; f++)
        close_file(&set[f]);
    free(code);
}

/* Notes that can't be true, or don't settle the statistics, are refused by whoever reads them. */
static void impossible_notes_are_refused(void)
{
    uint64_t code[1600];
    struct points p = {.code = code, .n = 1600u};
    for (unsigned i = 0u; i < 1600u; i++) /* 160 places with 10 points each */
        code[i] = geo_code((i % 160u) << 24, (i % 160u) << 23);
    CHECK(make_file(&p) == 0);
    const struct tilefile *file = &p.tf;
    struct mapstats_notes good, bad;
    struct build_header h, want;
    CHECK(mapstats_read_all(&file, 1u, NULL, 0u, NULL, &good, &want, NULL, 0u) == 0);
    CHECK(memcmp(&want, &p.tf.header, sizeof want) == 0);
    for (unsigned t = 0u; t < 15u; t++) {
        struct mapstats_zoom *z = &bad.zoom[20];
        struct mapstats_edge *e = &bad.edge[1];
        bad = good;
        memset(&h, 0, sizeof h);
        h.count = 1600u;
        uint64_t pixel = z->pixel[3];
        switch (t) {
        case 0: break;                                    /* as they were: fine */
        case 1: z->rest = 11u; break;                     /* another pixel could be denser */
        case 2: z->pixel[3] = z->pixel[4], z->pixel[4] = pixel; break; /* not in order */
        case 3: z->pixel[4] = pixel; break;               /* the same twice */
        case 4: z->pixel[MAPSTATS_PEAKS - 1u] = UINT64_C(1) << 56; break; /* no such pixel at zoom 20 */
        case 5: z->count[7] = 980u; break;                /* more points than there are */
        case 6: z->count[4] = 0u; break;                  /* a gap */
        case 7: memset(z->count, 0, sizeof z->count), memset(z->pixel, 0, sizeof z->pixel), z->rest = 0u; break;
        case 8: e->first = MAPSTATS_BUCKETS - MAPSTATS_NEAR + 1u; break;
        case 9: e->before = 1600u; break;                 /* the edge lies before what is noted */
        case 10: memset(e->near, 0, sizeof e->near); break; /* and here after it */
        case 11: z->rest = 0u; break;                     /* 960 points aren't in a listed pixel */
        case 12: bad.zoom[19].count[3] = 9u; break;       /* the pixel around this one of zoom 20 has fewer points */
        case 13: e->near[MAPSTATS_NEAR - 1u] = 1411u; break; /* 1501 points up to here, and 1500 before the bottom edge's buckets */
        default: e->near[MAPSTATS_NEAR - 1u] = UINT64_MAX; break;
        }
        CHECK(mapstats_from_notes(&bad, &h) == (t != 0u));
        CHECK(t != 0u || (memcmp(h.max_pixel_count, want.max_pixel_count, sizeof h.max_pixel_count) == 0 &&
                          h.view_min_x == want.view_min_x && h.view_max_y == want.view_max_y));
    }
    close_file(&p);
}

const struct check_case mapstats_cases[] = {
    {"statistics_stay_exact_when_files_come_and_go",
     "a manifest's densest pixel or view box wrong after files are added or dropped: a limit that forgets the new file's densest pixel, a pixel counted twice, an edge of the view box outside of what is noted; or wrong notes that gpstiles verify takes (step 41)",
     statistics_stay_exact_when_files_come_and_go},
    {"many_threads_count_like_one",
     "points lost, or a pixel counted as two, where one thread's part of the curve ends and the next one's begins (step 41)",
     many_threads_count_like_one},
    {"another_rollup_is_noticed",
     "gpstiles verify taking a rollup with other points than its segments, or refusing a true one because a thread starts at the wrong place in it (step 41)",
     another_rollup_is_noticed},
    {"impossible_notes_are_refused",
     "a manifest with a valid checksum and senseless notes crashing the reader or giving wrong statistics (step 41)",
     impossible_notes_are_refused},
};
const size_t mapstats_cases_count = sizeof mapstats_cases / sizeof mapstats_cases[0];
