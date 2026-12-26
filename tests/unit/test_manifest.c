/* Unit tests for src/manifest.{h,c} and GPT2_FLAG_EPOCH_SLOT (step 38): grid/slot math, filename
 * rules, 3-way parity (monolith vs multi-segment manifest vs merge --compact & merge -o .gpt2),
 * shared request-wide polygon budget across K segments, drop/gc invariants, and tamper detection. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include "suites.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include "area.h"
#include "build.h"
#include "geo.h"
#include "gpt2.h"
#include "import.h"
#include "manifest.h"
#include "mapstats.h"
#include "tilefile.h"
#include "unit_files.h"
#include "verify.h"

static void manifest_grid_slot_math_edge_cases(void)
{
    int64_t ep = 0;
    /* Standard positive slot */
    CHECK(gpt2_slot_epoch(1700000000, 60u, 0, &ep) == 0 && ep == 1700000000);
    CHECK(gpt2_slot_epoch(1700000000, 60u, 1, &ep) == 0 && ep == 1700000000 + INT64_C(65536) * 60);
    /* Pre-1970 negative slot */
    CHECK(gpt2_slot_epoch(0, 60u, -1, &ep) == 0 && ep == -INT64_C(65536) * 60);
    CHECK(gpt2_slot_epoch(0, 3600u, -10, &ep) == 0 && ep == -INT64_C(10) * 65536 * 3600);
    /* Invalid step == 0 or overflow */
    CHECK(gpt2_slot_epoch(0, 0u, 0, &ep) != 0);
    CHECK(gpt2_slot_epoch(0, 3600u, INT64_MAX / 100, &ep) != 0);
    CHECK(gpt2_slot_epoch(0, 3600u, INT64_MIN / 100, &ep) != 0);

    /* Compute slot from individual timestamps including pre-1970 negative floor division */
    int64_t slot = 0, slot2 = 0, ep2 = 0;
    CHECK(gpt2_compute_epoch_slot(0, 60u, -120, &slot, &ep) == 0);
    CHECK(slot == -1 && ep == -INT64_C(65536) * 60);
    CHECK(gpt2_compute_epoch_slot(0, 60u, -1, &slot2, &ep2) == 0);
    CHECK(slot2 == -1 && ep2 == ep);
    /* Crossing slot boundary (-1 vs 0) lands in different slots! */
    CHECK(gpt2_compute_epoch_slot(0, 60u, 0, &slot2, &ep2) == 0 && slot2 == 0 && slot2 != slot);
    /* Crossing positive slot boundary (65535*60 + 59 vs 65536*60) lands in slot 0 vs slot 1 */
    CHECK(gpt2_compute_epoch_slot(1000, 60u, 1000 + 65535 * 60 + 59, &slot, &ep) == 0 && slot == 0 && ep == 1000);
    CHECK(gpt2_compute_epoch_slot(1000, 60u, 1000 + 65536 * 60, &slot2, &ep2) == 0 && slot2 == 1 &&
          ep2 == 1000 + INT64_C(65536) * 60);
    /* IMPORT_TIME_MIN / IMPORT_TIME_MAX boundary checks */
    CHECK(gpt2_compute_epoch_slot(IMPORT_TIME_MIN, 60u, IMPORT_TIME_MIN + 60, &slot, &ep) == 0 && slot == 0 &&
          ep == IMPORT_TIME_MIN);
    CHECK(gpt2_compute_epoch_slot(IMPORT_TIME_MAX - 100, 1u, IMPORT_TIME_MAX, &slot, &ep) == 0 && slot == 0 &&
          ep == IMPORT_TIME_MAX - 100);
    CHECK(gpt2_compute_epoch_slot(IMPORT_TIME_MIN - 1, 60u, IMPORT_TIME_MIN, &slot, &ep) != 0);
    CHECK(gpt2_compute_epoch_slot(0, 60u, IMPORT_TIME_MAX + 1, &slot, &ep) != 0);
}

static void manifest_filename_validation(void)
{
    CHECK(manifest_valid_filename("demo.s0.0123456789abcdef.gpt2") == 1);
    CHECK(manifest_valid_filename("nyc_2024-a.s-1.fedcba9876543210.gpt2") == 1);
    CHECK(manifest_valid_filename("SegA.gpt2") == 1);
    CHECK(manifest_valid_filename("NYC_2024-A.s-1.0123456789ABCDEF.gpt2") == 1);
    CHECK(manifest_valid_filename("") == 0);
    CHECK(manifest_valid_filename(".gpt2") == 0);
    CHECK(manifest_valid_filename(".hidden.gpt2") == 0);
    CHECK(manifest_valid_filename("../evil.gpt2") == 0);
    CHECK(manifest_valid_filename("a/b.gpt2") == 0);
    CHECK(manifest_valid_filename("a..b.gpt2") == 0);
    CHECK(manifest_valid_filename("bad.gpt") == 0);
    CHECK(manifest_valid_filename("space name.gpt2") == 0);
    CHECK(manifest_valid_filename("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.gpt2") == 0); /* 64 chars */
}

struct exp_row {
    uint32_t x, y;
    int64_t ts;
};

struct exp_buf {
    struct exp_row *rows;
    size_t n;
    size_t cap;
};

static int collect_man_row(uint32_t x, uint32_t y, int64_t ts, void *ctx)
{
    struct exp_buf *b = ctx;
    if (b->n >= b->cap)
        return 1;
    b->rows[b->n++] = (struct exp_row){x, y, ts};
    return 0;
}

/* The rule of docs/FORMAT.md 4.6, checked from its two properties instead of its formula: a base is a multiple of
 * 2^(bits - 1) at or before the first bucket, and fewer bits can't reach the last bucket from any such base. */
static void check_slot_wm_params(uint32_t lo, uint32_t hi)
{
    const int64_t anchor = -5000, slot = -3;
    const uint32_t step = 7u;
    const int64_t start = anchor + slot * 65536 * (int64_t)step;
    struct wm_params p;
    CHECK(gpt2_slot_wm_params(anchor, step, slot, start + (int64_t)lo * step + 6, start + (int64_t)hi * step + 6, &p) == 0);
    int64_t base = (p.t_epoch - start) / step;
    uint32_t half = UINT32_C(1) << (p.wm_bits - 1u);
    CHECK(p.t_epoch == start + base * step && p.t_min == p.t_epoch && p.t_max == start + (int64_t)hi * step + 6 && p.t_step == step);
    CHECK(p.wm_bits >= 1u && p.wm_bits <= 16u && base >= 0 && base <= (int64_t)lo && base % half == 0);
    CHECK((int64_t)hi - base == (int64_t)p.max_bucket && p.max_bucket < 2u * half);
    CHECK(p.wm_bits == 1u || p.max_bucket >= half); /* also the fewest bits for the buckets as stored */
    if (p.wm_bits > 1u) {
        half /= 2u;
        for (uint32_t m = 0u; m <= lo && half >= 64u; m += half)
            CHECK(hi - m >= 2u * half);
        for (uint32_t m = lo - lo % half, k = 0u; k < 3u; m -= half, k++) { /* the closest ones are the ones that could reach */
            CHECK(hi - m >= 2u * half);
            if (m < half)
                break;
        }
    }
}

static void gpt2_slot_wm_params_counts_from_the_best_place(void)
{
    for (uint32_t lo = 0u; lo < 70u; lo++)
        for (uint32_t hi = lo; hi < 140u; hi++)
            check_slot_wm_params(lo, hi);
    for (uint32_t i = 0u; i < 20000u; i++) {
        uint32_t lo = (uint32_t)(check_rand() & 65535u), width = (uint32_t)(check_rand() & 65535u) >> (check_rand() & 15u);
        check_slot_wm_params(lo, lo + width > 65535u ? 65535u : lo + width);
    }
    check_slot_wm_params(0u, 65535u);
    check_slot_wm_params(65535u, 65535u);

    /* A month of half hours takes 11 bits, or 12 where it lies badly, never 15 (NYC taxis, January 2010, docs/FORMAT.md 4.6). */
    struct wm_params p;
    CHECK(gpt2_slot_wm_params(1230768000, 1800u, 0, 1262304000, 1264982399, &p) == 0);
    CHECK(p.wm_bits == 11u && p.max_bucket == 1599u && p.t_epoch == 1230768000 + INT64_C(17408) * 1800);

    /* Not one slot, or not a time at all. */
    CHECK(gpt2_slot_wm_params(0, 60u, 0, -1, 10, &p) == -1);
    CHECK(gpt2_slot_wm_params(0, 60u, 0, 10, 9, &p) == -1);
    CHECK(gpt2_slot_wm_params(0, 60u, 0, 0, INT64_C(65536) * 60, &p) == -1);
    CHECK(gpt2_slot_wm_params(0, 60u, 0, 0, INT64_C(65536) * 60 - 1, &p) == 0 && p.wm_bits == 16u);
    CHECK(gpt2_slot_wm_params(0, 0u, 0, 0, 1, &p) == -1);
    CHECK(gpt2_slot_wm_params(IMPORT_TIME_MAX - 5, 60u, 0, IMPORT_TIME_MAX, IMPORT_TIME_MAX + 1, &p) == -1);
    CHECK(gpt2_slot_wm_params(IMPORT_TIME_MAX - 5, 60u, 0, IMPORT_TIME_MAX, IMPORT_TIME_MAX, &p) == 0 && p.wm_bits == 1u);
}

static FILE *ut_open_tmp(void *ctx)
{
    (void)ctx;
    return tmpfile();
}

/* Writes a slot file again the way step 38 did: its time index counts from the slot's start. */
static int write_as_step38(const char *in_path, const char *out_path)
{
    struct tilefile tf;
    struct gpt2_epoch_slot es;
    if (tilefile_open(in_path, &tf) != TILEFILE_OK)
        return -1;
    int rc = -1;
    const struct wm_index *wm = tilefile_wm(&tf);
    FILE *out = fopen(out_path, "w+b");
    struct gpt2_cursor *cur = gpt2_cursor_new(tf.v2);
    struct wm_cursor *wcur = wm_cursor_new(wm);
    struct gpt2_writer *w = NULL;
    struct wm_tmp_factory tmp = {.open = ut_open_tmp, .ctx = NULL};
    if (out == NULL || cur == NULL || wcur == NULL || !tilefile_epoch_slot_info(&tf, &es))
        goto done;
    struct wm_params p = *wm_get_params(wm);
    uint32_t base = (uint32_t)((p.t_epoch - es.t_epoch) / p.t_step);
    p.t_min = p.t_epoch = es.t_epoch;
    p.max_bucket += base;
    p.wm_bits = 1u;
    while (p.max_bucket >> p.wm_bits != 0u)
        p.wm_bits++;
    if (gpt2_writer_start_timed(out, tf.header.count, 4096u, &p, &tmp, 1u << 20, &w) != BUILD_OK)
        goto done;
    gpt2_writer_set_epoch_slot(w, es.grid_anchor, es.slot_index, es.t_data_min);
    for (uint64_t i = 0u; i < tf.header.count; i++) {
        uint64_t code = 0u;
        uint16_t bucket = 0u;
        if (gpt2_read_code(cur, i, &code) != 0 || wm_access(wcur, i, &bucket) != 0 ||
            gpt2_writer_push_timed(w, code, p.t_epoch + (int64_t)(bucket + base) * p.t_step) != BUILD_OK)
            goto done;
    }
    rc = gpt2_writer_finish(w, &tf.header) == BUILD_OK ? 0 : -1;
done:
    gpt2_writer_free(w);
    wm_cursor_free(wcur);
    gpt2_cursor_free(cur);
    if (out != NULL && fclose(out) != 0)
        rc = -1;
    tilefile_close(&tf);
    return rc;
}

/* The histogram docs/FORMAT.md and area.h describe, from the points themselves. */
static void oracle_hist(const struct pt_rec *pts, size_t n, const struct area_box *box, int64_t start, uint32_t step,
                        uint32_t bins, struct area_histogram *want)
{
    uint64_t lo = UINT64_MAX, hi = 0u;
    for (size_t i = 0u; i < n; i++) {
        uint64_t b = (uint64_t)(pts[i].ts - start) / step;
        lo = b < lo ? b : lo;
        hi = b > hi ? b : hi;
    }
    uint64_t width = 1u;
    while (hi / width - lo / width + 1u > bins)
        width *= 2u;
    memset(want, 0, sizeof *want);
    want->requested_bins = want->bins = bins;
    want->active_bins = (uint32_t)(hi / width - lo / width + 1u);
    want->t_epoch = start + (int64_t)(lo / width * width * step);
    want->t_step = step;
    want->t_max = start + (int64_t)(hi * step);
    want->max_bucket = hi - lo / width * width;
    want->bin_buckets = width;
    want->bin_seconds = width * step;
    for (size_t i = 0u; i < n; i++) {
        uint32_t x = 0u, y = 0u;
        geo_split(pts[i].code, &x, &y);
        if (x < box->x0 || x > box->x1 || y < box->y0 || y > box->y1)
            continue;
        want->counts[(uint64_t)(pts[i].ts - start) / step / width - lo / width]++;
        want->total++;
    }
}

static void manifest_answers_do_not_depend_on_where_segments_count_time_from(void)
{
    char dir_tmpl[] = "/tmp/gpstiles-ut-base-XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    CHECK(dir != NULL);
    enum { SEGS = 9, MAX_N = 1200 };
    struct pt_rec *all = malloc((size_t)SEGS * MAX_N * sizeof *all);
    CHECK(all != NULL);
    const char *boxes[3] = {"-180,-85,180,85", "-74.03,40.70,-73.95,40.78", "-73.981,40.749,-73.979,40.751"};
    unsigned from_inside = 0u, multi_slot = 0u, joined = 0u;

    for (unsigned round = 0u; round < 12u; round++) {
        const uint32_t step = round % 3u == 0u ? 1u : round % 3u == 1u ? 60u : 1800u;
        const int64_t anchor = round % 2u == 0u ? 1230768000 : -86400 * 400;
        /* Every fourth round has all its files in one slot, the round after that has its second file in a later one. */
        const int one_slot = round % 4u == 0u, next_slot = round % 4u == 1u;
        const unsigned segs = one_slot || next_slot ? 2u + (unsigned)(check_rand() % (SEGS - 1u)) : 1u + (unsigned)(check_rand() % SEGS);
        const int64_t first_slot = (int64_t)(check_rand() % 5u) - 3;
        char paths[3][SEGS][320]; /* as built now, as built by step 38, and one or the other */
        const char *lists[3][SEGS];
        size_t n = 0u;
        /* Segments are pieces of time, in order: gaps and lengths from one bucket to a good part of a slot. */
        uint64_t at = one_slot ? check_rand() % 20000u : next_slot ? 60000u + check_rand() % 5000u : check_rand() % 65536u;
        for (unsigned i = 0u; i < segs; i++) {
            uint64_t len = 1u + (check_rand() % 20000u >> (one_slot ? 5u : check_rand() % 14u));
            if ((at & 65535u) + len > 65536u)
                at = (at | 65535u) + 1u;
            const int64_t slot = first_slot + (int64_t)(at >> 16), start = anchor + slot * 65536 * (int64_t)step;
            multi_slot += i > 0u && at >> 16 != 0u;
            const size_t count = 1u + (size_t)(check_rand() % MAX_N >> (check_rand() % 6u));
            for (size_t k = 0u; k < count; k++) {
                double lon = -74.05 + (double)(check_rand() % 1000u) / 1000.0 * 0.14, lat = 40.68 + (double)(check_rand() % 1000u) / 1000.0 * 0.14;
                uint64_t b = (at & 65535u) + (k == 0u ? 0u : k == 1u ? len - 1u : check_rand() % len);
                all[n + k] = (struct pt_rec){k % 7u == 3u ? geo_code(geo_world_x(-73.98), geo_world_y(40.75)) : geo_code(geo_world_x(lon), geo_world_y(lat)),
                                             start + (int64_t)(b * step + check_rand() % step)};
            }
            snprintf(paths[0][i], sizeof paths[0][i], "%s/r%u-new%u.gpt2", dir, round, i);
            snprintf(paths[1][i], sizeof paths[1][i], "%s/r%u-old%u.gpt2", dir, round, i);
            CHECK(build_epoch_gpt2_file(paths[0][i], all + n, count, 1, anchor, step, 1, slot, 4096u) == 0);
            CHECK(write_as_step38(paths[0][i], paths[1][i]) == 0);
            memcpy(paths[2][i], paths[check_rand() % 2u][i], sizeof paths[2][i]);
            for (unsigned v = 0u; v < 3u; v++)
                lists[v][i] = paths[v][i];
            struct tilefile a, b;
            struct verify_result vr;
            CHECK(tilefile_verify_path(paths[0][i], &vr) == VERIFY_OK && tilefile_verify_path(paths[1][i], &vr) == VERIFY_OK);
            CHECK(tilefile_open(paths[0][i], &a) == TILEFILE_OK && tilefile_open(paths[1][i], &b) == TILEFILE_OK);
            const struct wm_params *pa = wm_get_params(tilefile_wm(&a)), *pb = wm_get_params(tilefile_wm(&b));
            CHECK(pb->t_epoch == start && pa->t_epoch >= start && pa->wm_bits <= pb->wm_bits);
            from_inside += pa->t_epoch != start;
            tilefile_close(&a);
            tilefile_close(&b);
            n += count;
            at += len + (check_rand() % 90000u >> (one_slot ? 5u : check_rand() % 16u));
            if (next_slot && i == 0u)
                at += 6000u;
        }

        struct manifest *man[3] = {NULL, NULL, NULL};
        char err[192];
        for (unsigned v = 0u; v < 3u; v++) {
            char path[320];
            struct manifest_commit_info ci;
            snprintf(path, sizeof path, "%s/r%u-%u.gpsm", dir, round, v);
            CHECK(manifest_cmd_add(path, lists[v], segs, &ci, err, sizeof err) == 0);
            CHECK(manifest_open(path, NULL, &man[v], err, sizeof err) == 0);
        }
        const int64_t grid_start = man[0]->segs[0].t_epoch;
        struct area_polygon poly;
        const char *why = NULL;
        CHECK(area_parse_poly_msg("-74.03,40.70,-73.94,40.71,-73.93,40.79,-74.02,40.78", &poly, &why) == AREA_OK);
        for (uint32_t bins = 64u; bins <= 256u; bins *= 2u) {
            for (size_t bi = 0u; bi < 3u; bi++) {
                struct area_box box;
                struct area_histogram want, got;
                CHECK(area_parse_bbox(boxes[bi], &box, &why) == 0);
                oracle_hist(all, n, &box, grid_start, step, bins, &want);
                CHECK(bi > 0u || want.total == n);
                for (unsigned v = 0u; v < 3u; v++) {
                    CHECK(manifest_area_histogram(man[v], &box, bins, &got) == AREA_OK);
                    CHECK(memcmp(&want, &got, sizeof want) == 0);
                }
            }
            struct area_poly_result pr[3];
            struct area_poly_request req = {.bins = bins};
            for (unsigned v = 0u; v < 3u; v++)
                CHECK(manifest_poly_query_limits(man[v], &poly, &req, NULL, &pr[v], &why) == AREA_OK);
            CHECK(memcmp(&pr[0].hist, &pr[1].hist, sizeof pr[0].hist) == 0 && memcmp(&pr[0].hist, &pr[2].hist, sizeof pr[0].hist) == 0);
            uint64_t sum = 0u;
            for (uint32_t i = 0u; i < bins; i++)
                sum += pr[0].hist.counts[i];
            CHECK_EQ_U64(pr[0].hist.total, sum);
        }

        /* Counts and rows in time windows that begin and end anywhere, with the time each row carries. */
        struct exp_row *rows = malloc(3u * n * sizeof *rows);
        CHECK(rows != NULL);
        for (unsigned q = 0u; q < 8u; q++) {
            int64_t t0 = all[check_rand() % n].ts - (int64_t)(check_rand() % 3u) * step, t1 = all[check_rand() % n].ts;
            if (t0 > t1) {
                int64_t t = t0;
                t0 = t1;
                t1 = t;
            }
            struct area_box box;
            CHECK(area_parse_bbox(boxes[q % 3u], &box, &why) == 0);
            uint64_t want = 0u, got = 0u;
            for (size_t i = 0u; i < n; i++) {
                uint32_t x = 0u, y = 0u;
                geo_split(all[i].code, &x, &y);
                int64_t rounded = all[i].ts - (all[i].ts - grid_start) % step; /* what the file keeps of a time */
                want += x >= box.x0 && x <= box.x1 && y >= box.y0 && y <= box.y1 && rounded >= t0 && rounded <= t1;
            }
            struct exp_buf buf[3];
            for (unsigned v = 0u; v < 3u; v++) {
                CHECK(manifest_area_count(man[v], &box, 1, t0, t1, &got) == AREA_OK);
                CHECK_EQ_U64(want, got);
                buf[v] = (struct exp_buf){rows + v * n, 0u, n};
                CHECK(manifest_area_points_export(man[v], &box, 1, t0, t1, 1, n, collect_man_row, &buf[v], NULL) == AREA_POINTS_OK);
                CHECK_EQ_U64(want, buf[v].n);
                CHECK(memcmp(rows, buf[v].rows, want * sizeof *rows) == 0);
            }
            for (size_t i = 0u; i < want; i++)
                CHECK(rows[i].ts >= t0 && rows[i].ts <= t1);
        }
        free(rows);

        /* Compacting joins the files of a slot, and the result doesn't depend on where they counted time from. A file
         * alone in its slot stays as it is. */
        uint64_t fp[3][SEGS][2];
        for (unsigned v = 0u; v < 3u; v++) {
            char in[320], out[320];
            struct manifest_commit_info ci;
            struct manifest *m = NULL;
            uint32_t before = 0u;
            struct manifest_merge_opts opts = {.mem_bytes = 16u << 20};
            snprintf(in, sizeof in, "%s/r%u-%u.gpsm", dir, round, v);
            snprintf(out, sizeof out, "%s/r%u-%u-compact.gpsm", dir, round, v);
            CHECK(manifest_cmd_merge_compact(in, out, &opts, &ci, &before, err, sizeof err) == 0);
            CHECK(manifest_open(out, NULL, &m, err, sizeof err) == 0);
            for (uint32_t i = 0u; i < m->seg_count; i++) {
                const struct manifest_seg *in_slot = NULL;
                unsigned files = 0u;
                for (uint32_t k = 0u; k < man[v]->seg_count; k++) {
                    if (man[v]->segs[k].slot_index != m->segs[i].slot_index)
                        continue;
                    in_slot = &man[v]->segs[k];
                    files++;
                }
                CHECK(files > 0u && tilefile_header_fingerprint(&m->segs[i].tf, &fp[v][i][0], &fp[v][i][1]) == 0);
                if (files == 1u)
                    CHECK(fp[v][i][0] == in_slot->fp1 && fp[v][i][1] == in_slot->fp2);
                else
                    CHECK(memcmp(fp[0][i], fp[v][i], sizeof fp[0][i]) == 0);
                joined += files > 1u;
            }
            struct area_box box;
            struct area_histogram want, got;
            CHECK(area_parse_bbox(boxes[1], &box, &why) == 0);
            oracle_hist(all, n, &box, grid_start, step, 128u, &want);
            CHECK(manifest_area_histogram(m, &box, 128u, &got) == AREA_OK && memcmp(&want, &got, sizeof want) == 0);
            manifest_close(m);
            manifest_close(man[v]);
        }
    }
    CHECK(from_inside >= 3u && multi_slot >= 3u && joined >= 9u); /* or the test shows nothing */

    /* Bins longer than a whole segment that meet inside it. 5,000 buckets in 64 bins make 128 to a bin, and the second
     * segment holds buckets 127 and 128, or 126 to 129: one and two bits of index, split between the bins. */
    for (unsigned wide = 0u; wide < 2u; wide++) {
        const uint64_t from[3] = {0u, wide ? 126u : 127u, 5000u}, len[3] = {1u, wide ? 4u : 2u, 1u};
        const char *files[3];
        char name[3][320], path[320], err[192];
        size_t n = 0u;
        for (unsigned i = 0u; i < 3u; i++) {
            const size_t start = n;
            for (uint64_t k = 0u; k < 12u; k++)
                all[n++] = (struct pt_rec){geo_code(geo_world_x(-73.98), geo_world_y(40.75)), 1230768000 + (int64_t)(from[i] + k * 5u % len[i]) * 60};
            snprintf(name[i], sizeof name[i], "%s/meet%u-%u.gpt2", dir, wide, i);
            CHECK(build_epoch_gpt2_file(name[i], all + start, n - start, 1, 1230768000, 60u, 0, 0, 4096u) == 0);
            files[i] = name[i];
        }
        struct manifest_commit_info ci;
        struct manifest *m = NULL;
        struct area_box box;
        struct area_histogram want, got;
        struct area_time_grid grid;
        struct area_hist_map map;
        const char *why = NULL;
        snprintf(path, sizeof path, "%s/meet%u.gpsm", dir, wide);
        CHECK(manifest_cmd_add(path, files, 3u, &ci, err, sizeof err) == 0 && manifest_open(path, NULL, &m, err, sizeof err) == 0);
        const struct tilefile *second = &m->segs[1].tf;
        CHECK(wm_get_params(tilefile_wm(second))->wm_bits == 1u + wide && area_file_grid(second, &grid) == AREA_OK);
        CHECK(area_hist_map(second, &grid, 7u, 0u, 64u, &map) == AREA_OK && map.depth == 1u && map.n == 2u && map.at == 0u);
        CHECK(area_parse_bbox(boxes[1], &box, &why) == 0);
        oracle_hist(all, n, &box, 1230768000, 60u, 64u, &want);
        CHECK(want.bin_buckets == 128u && want.counts[0] == 18u && want.counts[1] == 6u);
        CHECK(manifest_area_histogram(m, &box, 64u, &got) == AREA_OK && memcmp(&want, &got, sizeof want) == 0);
        manifest_close(m);
    }
    free(all);
    rm_tree_shallow(dir);
}

static void manifest_three_way_parity(void)
{
    char dir_tmpl[] = "/tmp/gpstiles-ut-man-XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    CHECK(dir != NULL);

    /* Create 3 disjoint daily segments inside slot 0 on grid 1700000000:60 (so monolith, 3-seg manifest,
     * and merge --compact / merge -o .gpt2 can ALL be compared 3-ways bit-for-bit!). */
    const int64_t anchor = 1700000000;
    const uint32_t step = 60u;
    const size_t per_day = 300u;
    const size_t total_n = per_day * 3u;
    struct pt_rec *all = malloc(total_n * sizeof *all);
    CHECK(all != NULL);

    uint64_t rng = UINT64_C(0x123456789abcdef1);
    for (size_t d = 0u; d < 3u; d++) {
        int64_t day_base = anchor + (int64_t)(d * 2000u + 120u) * (int64_t)step;
        for (size_t i = 0u; i < per_day; i++) {
            rng ^= rng >> 12;
            rng ^= rng << 25;
            rng ^= rng >> 27;
            uint64_t r = rng * UINT64_C(0x2545F4914F6CDD1D);
            double lon = -74.05 + (double)(r & 0xFFFFu) / 65535.0 * 0.14;
            double lat = 40.68 + (double)((r >> 16) & 0xFFFFu) / 65535.0 * 0.14;
            uint32_t wx = geo_world_x(lon);
            uint32_t wy = geo_world_y(lat);
            /* Include duplicate coordinates across days to exercise global (code, ts_sec) tie-break! */
            if (i < 10u) {
                wx = geo_world_x(-73.98);
                wy = geo_world_y(40.75);
            }
            int64_t ts = day_base + (int64_t)((r >> 32) % 1400u) * (int64_t)step + (int64_t)(i % 59u);
            all[d * per_day + i] = (struct pt_rec){geo_code(wx, wy), ts};
        }
    }

    char p_mono[320], p_seg[3][320], p_man[320], p_cmp[320], p_mrg[320];
    snprintf(p_mono, sizeof p_mono, "%s/mono.gpt2", dir);
    CHECK(build_epoch_gpt2_file(p_mono, all, total_n, 1, anchor, step, 1, 0, 4096u) == 0);
    for (size_t d = 0u; d < 3u; d++) {
        snprintf(p_seg[d], sizeof p_seg[d], "%s/day%zu.gpt2", dir, d);
        CHECK(build_epoch_gpt2_file(p_seg[d], all + d * per_day, per_day, 1, anchor, step, 1, 0, 4096u) == 0);
    }

    snprintf(p_man, sizeof p_man, "%s/nyc.gpsm", dir);
    char err[192];
    struct manifest_commit_info ci;
    const char *add_list[3] = {p_seg[0], p_seg[1], p_seg[2]};
    CHECK(manifest_cmd_add(p_man, add_list, 3u, &ci, err, sizeof err) == 0);
    CHECK_EQ_U64(1u, ci.generation);
    CHECK_EQ_U64(3u, ci.seg_count);
    CHECK_EQ_U64(total_n, ci.total_points);

    /* Compact the 3 same-slot segments into 1 segment via merge --compact */
    snprintf(p_cmp, sizeof p_cmp, "%s/nyc_cmp.gpsm", dir);
    struct manifest_merge_opts mopts = {.mem_bytes = 16u * 1024u * 1024u};
    uint32_t before_segs = 0u;
    CHECK(manifest_cmd_merge_compact(p_man, p_cmp, &mopts, &ci, &before_segs, err, sizeof err) == 0);
    CHECK_EQ_U64(3u, before_segs);
    CHECK_EQ_U64(1u, ci.seg_count);
    CHECK_EQ_U64(total_n, ci.total_points);

    /* Merge manifest into single .gpt2 via merge -o */
    snprintf(p_mrg, sizeof p_mrg, "%s/merged.gpt2", dir);
    const char *mrg_in[1] = {p_man};
    uint64_t mrg_pts = 0u, mrg_bytes = 0u;
    mopts.has_grid = 1;
    mopts.grid_anchor = anchor;
    mopts.grid_step = step;
    CHECK(manifest_cmd_merge_to_gpt2(mrg_in, 1u, p_mrg, &mopts, &mrg_pts, &mrg_bytes, err, sizeof err) == 0);
    CHECK_EQ_U64(total_n, mrg_pts);
    struct stat st_mrg;
    CHECK(stat(p_mrg, &st_mrg) == 0);
    CHECK_EQ_U64((uint64_t)st_mrg.st_size, mrg_bytes);

    /* Open all 4 views: mono, 3-seg manifest, compacted 1-seg manifest, merged .gpt2 */
    struct tilefile tf_mono, tf_mrg;
    struct manifest *man3 = NULL, *man1 = NULL;
    CHECK(tilefile_open(p_mono, &tf_mono) == TILEFILE_OK);
    CHECK(tilefile_open(p_mrg, &tf_mrg) == TILEFILE_OK);
    CHECK(manifest_open(p_man, NULL, &man3, err, sizeof err) == 0);
    CHECK(manifest_open(p_cmp, NULL, &man1, err, sizeof err) == 0);

    /* 1. Exact header stats parity */
    CHECK(memcmp(&tf_mono.header, &man3->header, sizeof tf_mono.header) == 0);
    CHECK(memcmp(&tf_mono.header, &man1->header, sizeof tf_mono.header) == 0);
    CHECK(memcmp(&tf_mono.header, &tf_mrg.header, sizeof tf_mono.header) == 0);

    /* 2. Exact tile counts parity (untimed & timed across zooms) */
    uint64_t *c_mono = malloc(256u * 256u * sizeof(uint64_t));
    uint64_t *c_man3 = malloc(256u * 256u * sizeof(uint64_t));
    uint64_t *c_man1 = malloc(256u * 256u * sizeof(uint64_t));
    CHECK(c_mono != NULL && c_man3 != NULL && c_man1 != NULL);

    int64_t t_a = anchor + 1000 * (int64_t)step;
    int64_t t_b = anchor + 4500 * (int64_t)step;
    uint64_t p0 = 0, p3 = 0, p1 = 0;
    CHECK(tilefile_tile_counts_v2(&tf_mono, 0u, 0u, 0u, c_mono, &p0) == 0);
    CHECK(manifest_tile_counts(man3, 0u, 0u, 0u, c_man3, &p3) == 0);
    CHECK(manifest_tile_counts(man1, 0u, 0u, 0u, c_man1, &p1) == 0);
    CHECK_EQ_U64(total_n, p0);
    CHECK_EQ_U64(p0, p3);
    CHECK_EQ_U64(p0, p1);
    CHECK(memcmp(c_mono, c_man3, 256u * 256u * sizeof(uint64_t)) == 0);
    CHECK(memcmp(c_mono, c_man1, 256u * 256u * sizeof(uint64_t)) == 0);

    CHECK(tilefile_tile_counts_time(&tf_mono, 0u, 0u, 0u, t_a, t_b, c_mono, &p0) == 0);
    CHECK(manifest_tile_counts_time(man3, 0u, 0u, 0u, t_a, t_b, c_man3, &p3) == 0);
    CHECK(manifest_tile_counts_time(man1, 0u, 0u, 0u, t_a, t_b, c_man1, &p1) == 0);
    CHECK(p0 > 0u && p0 < total_n);
    CHECK_EQ_U64(p0, p3);
    CHECK_EQ_U64(p0, p1);
    CHECK(memcmp(c_mono, c_man3, 256u * 256u * sizeof(uint64_t)) == 0);
    CHECK(memcmp(c_mono, c_man1, 256u * 256u * sizeof(uint64_t)) == 0);

    /* Zoom-10 tile parity (exercises non-root tile clipping across segments, both untimed & timed) */
    uint32_t tx10 = geo_world_x(-73.98) >> (32u - 10u);
    uint32_t ty10 = geo_world_y(40.75) >> (32u - 10u);
    CHECK(tilefile_tile_counts_v2(&tf_mono, 10u, tx10, ty10, c_mono, &p0) == 0);
    CHECK(manifest_tile_counts(man3, 10u, tx10, ty10, c_man3, &p3) == 0);
    CHECK(manifest_tile_counts(man1, 10u, tx10, ty10, c_man1, &p1) == 0);
    CHECK(p0 > 0u);
    CHECK_EQ_U64(p0, p3);
    CHECK_EQ_U64(p0, p1);
    CHECK(memcmp(c_mono, c_man3, 256u * 256u * sizeof(uint64_t)) == 0);
    CHECK(memcmp(c_mono, c_man1, 256u * 256u * sizeof(uint64_t)) == 0);
    CHECK(tilefile_tile_counts_time(&tf_mono, 10u, tx10, ty10, t_a, t_b, c_mono, &p0) == 0);
    CHECK(manifest_tile_counts_time(man3, 10u, tx10, ty10, t_a, t_b, c_man3, &p3) == 0);
    CHECK(manifest_tile_counts_time(man1, 10u, tx10, ty10, t_a, t_b, c_man1, &p1) == 0);
    CHECK(p0 > 0u);
    CHECK_EQ_U64(p0, p3);
    CHECK_EQ_U64(p0, p1);
    CHECK(memcmp(c_mono, c_man3, 256u * 256u * sizeof(uint64_t)) == 0);
    CHECK(memcmp(c_mono, c_man1, 256u * 256u * sizeof(uint64_t)) == 0);

    free(c_mono);
    free(c_man3);
    free(c_man1);

    /* 3. Exact area count & histogram parity (64, 128, 256 bins) */
    struct area_box box;
    const char *why = NULL;
    CHECK(area_parse_bbox("-74.03,40.70,-73.93,40.80", &box, &why) == 0);
    CHECK(area_count_checked_time(&tf_mono, &box, t_a, t_b, &p0, NULL) == AREA_OK);
    CHECK(manifest_area_count(man3, &box, 1, t_a, t_b, &p3) == AREA_OK);
    CHECK(manifest_area_count(man1, &box, 1, t_a, t_b, &p1) == AREA_OK);
    CHECK_EQ_U64(p0, p3);
    CHECK_EQ_U64(p0, p1);

    static const uint32_t bin_opts[3] = {64u, 128u, 256u};
    for (size_t bi = 0u; bi < 3u; bi++) {
        struct area_histogram h0, h3, h1;
        CHECK(area_histogram_checked(&tf_mono, &box, bin_opts[bi], &h0, NULL) == AREA_OK);
        CHECK(manifest_area_histogram(man3, &box, bin_opts[bi], &h3) == AREA_OK);
        CHECK(manifest_area_histogram(man1, &box, bin_opts[bi], &h1) == AREA_OK);
        CHECK(memcmp(&h0, &h3, sizeof h0) == 0);
        CHECK(memcmp(&h0, &h1, sizeof h0) == 0);
    }

    /* 4. Exact global-order box export parity */
    struct exp_row *r0 = malloc(total_n * sizeof *r0);
    struct exp_row *r3 = malloc(total_n * sizeof *r3);
    CHECK(r0 != NULL && r3 != NULL);
    struct exp_buf b0 = {r0, 0u, total_n}, b3 = {r3, 0u, total_n};
    CHECK(area_points_checked_time(&tf_mono, &box, 1, t_a, t_b, 1, total_n, collect_man_row, &b0, NULL) == AREA_POINTS_OK);
    CHECK(manifest_area_points_export(man3, &box, 1, t_a, t_b, 1, total_n, collect_man_row, &b3, NULL) == AREA_POINTS_OK);
    CHECK_EQ_U64(b0.n, b3.n);
    CHECK(memcmp(r0, r3, b0.n * sizeof *r0) == 0);
    free(r0);
    free(r3);

    /* 5. Exact polygon count + histogram + globally ordered staged export parity */
    struct area_polygon poly;
    CHECK(area_parse_poly_msg("-74.03,40.70,-73.94,40.71,-73.93,40.79,-74.02,40.78", &poly, &why) == AREA_OK);
    struct area_poly_request preq_cnt = {.has_time = 1, .t0 = t_a, .t1 = t_b};
    struct area_poly_result pr0;
    struct area_poly_result pr3, pr1;
    CHECK(area_poly_query_limits(&tf_mono, &poly, &preq_cnt, NULL, &pr0, &why) == AREA_OK);
    CHECK(manifest_poly_query_limits(man3, &poly, &preq_cnt, NULL, &pr3, &why) == AREA_OK);
    CHECK(manifest_poly_query_limits(man1, &poly, &preq_cnt, NULL, &pr1, &why) == AREA_OK);
    CHECK_EQ_U64(pr0.total, pr3.total);
    CHECK_EQ_U64(pr0.total, pr1.total);

    struct area_poly_request preq_hist = {.bins = 128u};
    CHECK(area_poly_query_limits(&tf_mono, &poly, &preq_hist, NULL, &pr0, &why) == AREA_OK);
    CHECK(manifest_poly_query_limits(man3, &poly, &preq_hist, NULL, &pr3, &why) == AREA_OK);
    CHECK(manifest_poly_query_limits(man1, &poly, &preq_hist, NULL, &pr1, &why) == AREA_OK);
    CHECK(memcmp(&pr0.hist, &pr3.hist, sizeof pr0.hist) == 0);
    CHECK(memcmp(&pr0.hist, &pr1.hist, sizeof pr0.hist) == 0);

    struct area_poly_request preq_exp = {
        .has_time = 1, .export_rows = 1, .include_time = 1, .t0 = t_a, .t1 = t_b, .limit = 500u};
    CHECK(area_poly_query_limits(&tf_mono, &poly, &preq_exp, NULL, &pr0, &why) == AREA_OK);
    CHECK(manifest_poly_query_limits(man3, &poly, &preq_exp, NULL, &pr3, &why) == AREA_OK);
    CHECK(manifest_poly_query_limits(man1, &poly, &preq_exp, NULL, &pr1, &why) == AREA_OK);
    CHECK_EQ_U64(pr0.total, pr3.total);
    CHECK_EQ_U64(pr0.nrows, pr3.nrows);
    CHECK_EQ_U64(pr0.nrows, pr1.nrows);
    for (uint32_t i = 0u; i < pr0.nrows; i++) {
        const int64_t ts0 = pr0.rows[i].time;
        CHECK(ts0 >= t_a && ts0 <= t_b && (ts0 - anchor) % step == 0);
        CHECK(pr0.rows[i].x == pr3.rows[i].x && pr0.rows[i].y == pr3.rows[i].y && ts0 == pr3.rows[i].time);
        CHECK(pr0.rows[i].x == pr1.rows[i].x && pr0.rows[i].y == pr1.rows[i].y && ts0 == pr1.rows[i].time);
    }
    free(pr0.rows);
    free(pr3.rows);
    free(pr1.rows);

    /* 6. Shared request-wide polygon budget across K=3 segments (proves K segments do NOT get Kx budget!). */
    struct area_poly_limits tight;
    area_poly_default_limits(&tight);
    /* Measure exact cells consumed by EACH segment via area_poly_walk_budget, then cap max_cells strictly above
     * max(single seg) and strictly below sum(all 3 segs) so ALL 3 pass individually yet 3-seg manifest fails! */
    uint64_t max_seg_cells = 0u, sum_seg_cells = 0u;
    for (uint32_t si = 0u; si < 3u; si++) {
        struct area_poly_limits probe_lim = tight;
        struct wm_interval *probe_iv = NULL;
        uint32_t probe_iv_n = 0u;
        CHECK(area_poly_walk_budget(&man3->segs[si].tf, &poly, &probe_lim, &probe_iv, &probe_iv_n, &why) == AREA_OK);
        free(probe_iv);
        uint64_t c_used = tight.max_cells - probe_lim.max_cells;
        CHECK(c_used > 0u);
        if (c_used > max_seg_cells)
            max_seg_cells = c_used;
        sum_seg_cells += c_used;
    }
    CHECK(sum_seg_cells > max_seg_cells + 1u);
    struct area_poly_request preq_u = {.has_time = 0};
    struct area_poly_limits shared_lim = tight;
    shared_lim.max_cells = max_seg_cells + (sum_seg_cells - max_seg_cells) / 2u;
    CHECK(shared_lim.max_cells >= max_seg_cells && shared_lim.max_cells < sum_seg_cells);
    for (uint32_t si = 0u; si < 3u; si++) {
        struct area_poly_result si_res;
        CHECK(area_poly_query_limits(&man3->segs[si].tf, &poly, &preq_u, &shared_lim, &si_res, &why) == AREA_OK);
    }
    struct area_poly_result pr_lim;
    enum area_status lst = manifest_poly_query_limits(man3, &poly, &preq_u, &shared_lim, &pr_lim, &why);
    CHECK(lst == AREA_LIMIT);
    CHECK(pr_lim.rows == NULL);

    /* Also verify shared cumulative exhaustion for max_intervals, max_wm_positions, and max_payload_bytes! */
    uint32_t max_seg_iv = 0u, sum_seg_iv = 0u;
    uint64_t max_seg_wm = 0u, sum_seg_wm = 0u;
    for (uint32_t si = 0u; si < 3u; si++) {
        struct area_poly_limits probe_lim = tight;
        struct wm_interval *probe_iv = NULL;
        uint32_t probe_iv_n = 0u;
        CHECK(area_poly_walk_budget(&man3->segs[si].tf, &poly, &probe_lim, &probe_iv, &probe_iv_n, &why) == AREA_OK);
        free(probe_iv);
        if (probe_iv_n > max_seg_iv)
            max_seg_iv = probe_iv_n;
        sum_seg_iv += probe_iv_n;
        uint64_t wm_used = tight.max_wm_positions - probe_lim.max_wm_positions;
        if (wm_used > max_seg_wm)
            max_seg_wm = wm_used;
        sum_seg_wm += wm_used;
    }
    if (sum_seg_iv > max_seg_iv) {
        struct area_poly_limits iv_lim = tight;
        iv_lim.max_intervals = max_seg_iv + (sum_seg_iv - max_seg_iv) / 2u;
        if (iv_lim.max_intervals >= sum_seg_iv)
            iv_lim.max_intervals = sum_seg_iv - 1u;
        for (uint32_t si = 0u; si < 3u; si++) {
            struct area_poly_result si_res;
            CHECK(area_poly_query_limits(&man3->segs[si].tf, &poly, &preq_u, &iv_lim, &si_res, &why) == AREA_OK);
        }
        CHECK(manifest_poly_query_limits(man3, &poly, &preq_u, &iv_lim, &pr_lim, &why) == AREA_LIMIT);
    }
    if (sum_seg_wm > max_seg_wm) {
        struct area_poly_limits wm_lim = tight;
        wm_lim.max_wm_positions = max_seg_wm + (sum_seg_wm - max_seg_wm) / 2u;
        if (wm_lim.max_wm_positions >= sum_seg_wm)
            wm_lim.max_wm_positions = sum_seg_wm - 1u;
        CHECK(manifest_poly_query_limits(man3, &poly, &preq_cnt, &wm_lim, &pr_lim, &why) == AREA_LIMIT);
    }
    struct area_poly_limits pay_lim = tight;
    pay_lim.max_payload_bytes = 1u; /* Shared payload byte cap must fail closed with AREA_LIMIT! */
    CHECK(manifest_poly_query_limits(man3, &poly, &preq_cnt, &pay_lim, &pr_lim, &why) == AREA_LIMIT);

    /* Export row limit shared across segments: set max_export_rows = 5 (< global_total) -> AREA_LIMIT */
    struct area_poly_limits exp_lim = tight;
    exp_lim.max_export_rows = 5u;
    CHECK(manifest_poly_query_limits(man3, &poly, &preq_exp, &exp_lim, &pr_lim, &why) == AREA_LIMIT);
    CHECK(pr_lim.rows == NULL);

    /* 7. Verify manifest_verify_path passes, and drop/gc work cleanly */
    struct manifest_verify_result mvr;
    CHECK(manifest_verify_path(p_man, &mvr) == VERIFY_OK);
    CHECK_EQ_U64(3u, mvr.seg_count);
    CHECK_EQ_U64(total_n, mvr.total_points);

    manifest_close(man3);
    manifest_close(man1);
    tilefile_close(&tf_mono);
    tilefile_close(&tf_mrg);

    /* Drop oldest segment via --before, verify K >= 1 guard, and test gc --dry-run + real gc */
    uint32_t dropped = 0u;
    int64_t cutoff = anchor + 2000 * (int64_t)step;
    CHECK(manifest_cmd_drop(p_man, MANIFEST_DROP_BEFORE, cutoff, NULL, &ci, &dropped, err, sizeof err) == 0);
    CHECK_EQ_U64(1u, dropped);
    CHECK_EQ_U64(2u, ci.seg_count);
    CHECK_EQ_U64(2u * per_day, ci.total_points);
    /* Refusing to drop all remaining segments */
    CHECK(manifest_cmd_drop(p_man, MANIFEST_DROP_BEFORE, anchor + 99999999, NULL, &ci, &dropped, err, sizeof err) != 0);

    /* Place an unrelated .gpt2 file in dir and verify gc NEVER deletes it, only owned orphan! */
    uint32_t rem = 0u, kept = 0u;
    CHECK(manifest_cmd_gc(p_man, 1, &rem, &kept, err, sizeof err) == 0);
    CHECK_EQ_U64(1u, rem);
    CHECK_EQ_U64(2u, kept);
    CHECK(manifest_cmd_gc(p_man, 0, &rem, &kept, err, sizeof err) == 0);
    CHECK_EQ_U64(1u, rem);
    CHECK_EQ_U64(2u, kept);
    struct stat st_unrel;
    CHECK(stat(p_mono, &st_unrel) == 0); /* unrelated mono.gpt2 untouched! */

    /* Tamper check: replace a segment file with a symlink -> manifest_open MUST reject via O_NOFOLLOW! */
    struct manifest *man2 = NULL;
    CHECK(manifest_open(p_man, NULL, &man2, err, sizeof err) == 0);
    char seg0_path[320];
    snprintf(seg0_path, sizeof seg0_path, "%s/%s", dir, man2->segs[0].filename);
    manifest_close(man2);
    CHECK(unlink(seg0_path) == 0);
    CHECK(symlink(p_seg[1], seg0_path) == 0);
    CHECK(manifest_open(p_man, NULL, &man2, err, sizeof err) != 0);
    CHECK(manifest_verify_path(p_man, &mvr) != VERIFY_OK);

    /* Cleanup temp files */
    unlink(seg0_path);
    unlink(p_mono);
    unlink(p_mrg);
    for (size_t d = 0u; d < 3u; d++)
        unlink(p_seg[d]);
    /* Clean remaining manifest & owned segments */
    struct manifest *mc = NULL;
    if (manifest_open(p_cmp, NULL, &mc, err, sizeof err) == 0) {
        char sp[320];
        for (uint32_t i = 0u; i < mc->seg_count; i++) {
            snprintf(sp, sizeof sp, "%s/%s", dir, mc->segs[i].filename);
            unlink(sp);
        }
        manifest_close(mc);
    }
    unlink(p_cmp);
    unlink(p_man);
    /* Remove remaining segment from p_man if present */
    rm_tree_shallow(dir);
    free(all);
}

/* 10,000 places along a diagonal, one after the other in the files' order, by turns inside and outside a triangle: 5,000
 * pieces for each of four files with these places, and more than the 16,384 that one file may have. A question asked with
 * limits of its own keeps them. */
static void manifest_polygon_limits_grow_with_the_files(void)
{
    enum { PLACES = 10000, FILES = 4 };
    char dir[] = "/tmp/gpstiles_ut_polyk_XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    const uint32_t x0 = UINT32_C(0x40000000), y0 = UINT32_C(0x60000000);
    const int64_t anchor = 1700000000;
    struct pt_rec *pts = malloc((size_t)PLACES * FILES * sizeof *pts);
    CHECK(pts != NULL);
    char one[320], man[320], day[FILES][320], err[192];
    const char *days[FILES];
    for (uint32_t d = 0u; d < FILES; d++) {
        for (uint32_t i = 0u; i < PLACES; i++) {
            const uint32_t right = (i & 1u) ? 40u : 24u, down = (i & 1u) ? 24u : 40u;
            pts[d * PLACES + i] = (struct pt_rec){geo_code(x0 + 64u * i + right, y0 + 64u * i + down), anchor + (int64_t)(d * 2000u + i % 1000u) * 60};
        }
        snprintf(day[d], sizeof day[d], "%s/day%u.gpt2", dir, (unsigned)d);
        CHECK(build_epoch_gpt2_file(day[d], pts + d * PLACES, PLACES, 1, anchor, 60u, 1, 0, 4096u) == 0);
        days[d] = day[d];
    }
    snprintf(one, sizeof one, "%s/one.gpt2", dir);
    snprintf(man, sizeof man, "%s/days.gpsm", dir);
    CHECK(build_epoch_gpt2_file(one, pts, (size_t)PLACES * FILES, 1, anchor, 60u, 1, 0, 4096u) == 0);
    struct manifest_commit_info ci;
    CHECK(manifest_cmd_add(man, days, FILES, &ci, err, sizeof err) == 0 && ci.seg_count == FILES);
    struct tilefile tf;
    struct manifest *m = NULL;
    CHECK(tilefile_open(one, &tf) == TILEFILE_OK);
    CHECK(manifest_open(man, NULL, &m, err, sizeof err) == 0);

    const uint32_t far = 64u * PLACES;
    const struct area_polygon right_of_it = {.n = 3u,
                                             .v = {{x0, y0}, {x0 + far, y0 + far}, {x0 + far, y0}},
                                             .bounds = {.x0 = x0, .y0 = y0, .x1 = x0 + far, .y1 = y0 + far}};
    const char *why = NULL;
    for (int timed = 0; timed < 2; timed++) {
        const struct area_poly_request count = {.has_time = timed, .t0 = anchor, .t1 = anchor + (FILES * 2000 + 999) * 60};
        struct area_poly_result r1;
        struct area_poly_result rk;
        CHECK(area_poly_query_limits(&tf, &right_of_it, &count, NULL, &r1, &why) == AREA_OK);
        CHECK_EQ_U64(PLACES / 2 * FILES, r1.total);
        CHECK(manifest_poly_query_limits(m, &right_of_it, &count, NULL, &rk, &why) == AREA_OK);
        CHECK_EQ_U64(PLACES / 2 * FILES, rk.total);
        struct area_poly_limits own;
        area_poly_default_limits(&own);
        CHECK(manifest_poly_query_limits(m, &right_of_it, &count, &own, &rk, &why) == AREA_LIMIT);
    }
    manifest_close(m);
    tilefile_close(&tf);
    free(pts);
    rm_tree_shallow(dir);
}

static void manifest_merge_edge_cases_and_verify(void)
{
    char dir_tmpl[] = "/tmp/gpstiles-ut-mrg-XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    CHECK(dir != NULL);

    /* 1. Round 2 H1 regression: default merge -o on --grid 0:60 segments with raw t_data_min=127 (quantized 120)
     * and long span >= 18,000 minutes MUST NOT underflow wm_bucket_of(120) to bucket 17476! */
    uint64_t c0 = geo_code(geo_world_x(-74.00), geo_world_y(40.70));
    uint64_t c1 = geo_code(geo_world_x(-73.99), geo_world_y(40.71));
    uint64_t c2 = geo_code(geo_world_x(-73.98), geo_world_y(40.72));
    struct pt_rec p_s0[2] = {{c0, 127}, {c1, 187}};
    struct pt_rec p_s1[2] = {{c1, 240}, {c2, 120 + INT64_C(20000) * 60}};
    struct pt_rec p_one[2] = {{c0, 127}, {c1, 127}}; /* Single-bucket segment (raw 127, quantized 120) */
    char f_s0[320], f_s1[320], f_one[320], f_out[320], f_one_grid[320], f_one_def[320], f_regrid[320];
    snprintf(f_s0, sizeof f_s0, "%s/s0.gpt2", dir);
    snprintf(f_s1, sizeof f_s1, "%s/s1.gpt2", dir);
    snprintf(f_one, sizeof f_one, "%s/one.gpt2", dir);
    snprintf(f_out, sizeof f_out, "%s/out_def.gpt2", dir);
    snprintf(f_one_grid, sizeof f_one_grid, "%s/one_grid.gpt2", dir);
    snprintf(f_one_def, sizeof f_one_def, "%s/one_def.gpt2", dir);
    snprintf(f_regrid, sizeof f_regrid, "%s/regrid_1s.gpt2", dir);
    CHECK(build_epoch_gpt2_file(f_s0, p_s0, 2u, 1, 0, 60u, 1, 0, 4096u) == 0);
    CHECK(build_epoch_gpt2_file(f_s1, p_s1, 2u, 1, 0, 60u, 1, 0, 4096u) == 0);
    CHECK(build_epoch_gpt2_file(f_one, p_one, 2u, 1, 0, 60u, 1, 0, 4096u) == 0);

    char err[192];
    uint64_t mpts = 0u, mbytes = 0u;
    struct manifest_merge_opts mopts;
    memset(&mopts, 0, sizeof mopts);
    mopts.mem_bytes = 8u * 1024u * 1024u;
    const char *in_pair[2] = {f_s0, f_s1};
    CHECK(manifest_cmd_merge_to_gpt2(in_pair, 2u, f_out, &mopts, &mpts, &mbytes, err, sizeof err) == 0);
    CHECK_EQ_U64(4u, mpts);
    struct verify_result vr;
    CHECK(tilefile_verify_path(f_out, &vr) == VERIFY_OK);
    struct tilefile tf;
    CHECK(tilefile_open(f_out, &tf) == TILEFILE_OK);
    int64_t tmin = 0, tmax = 0;
    uint32_t tstep = 0u;
    CHECK(tilefile_time_info(&tf, &tmin, &tmax, &tstep, NULL) == 0);
    CHECK(tmin == 120 && tmax == 120 + INT64_C(20000) * 60 && tstep == 60u);
    /* Verify the point at t=120 is genuinely counted at [120, 120] and NOT shifted to bucket 17476! */
    uint64_t cnt_120 = 0u;
    CHECK(tilefile_count_tile_time(&tf, 0u, 0u, 0u, 120, 120, &cnt_120) == 0);
    CHECK_EQ_U64(1u, cnt_120);
    tilefile_close(&tf);

    /* Single-bucket merge (both --grid 0:60 and default merge -o) MUST succeed & verify! */
    const char *in_one[1] = {f_one};
    CHECK(manifest_cmd_merge_to_gpt2(in_one, 1u, f_one_def, &mopts, &mpts, &mbytes, err, sizeof err) == 0);
    CHECK(tilefile_verify_path(f_one_def, &vr) == VERIFY_OK);
    mopts.has_grid = 1;
    mopts.grid_anchor = 0;
    mopts.grid_step = 60u;
    CHECK(manifest_cmd_merge_to_gpt2(in_one, 1u, f_one_grid, &mopts, &mpts, &mbytes, err, sizeof err) == 0);
    CHECK(tilefile_verify_path(f_one_grid, &vr) == VERIFY_OK);
    /* Explicit regrid --grid 0:1 on 0:60 input with raw t_data_min=127 MUST write valid openable file! */
    mopts.grid_step = 1u;
    const char *in_s0[1] = {f_s0};
    CHECK(manifest_cmd_merge_to_gpt2(in_s0, 1u, f_regrid, &mopts, &mpts, &mbytes, err, sizeof err) == 0);
    CHECK(tilefile_verify_path(f_regrid, &vr) == VERIFY_OK);
    CHECK(tilefile_open(f_regrid, &tf) == TILEFILE_OK);
    tilefile_close(&tf);

    /* 2. Round 2 M1 regression: default merge -o with same step=60 but mismatched epoch phase (0 vs 30) MUST fail! */
    char f_ph0[320], f_ph30[320], f_ph_out[320];
    snprintf(f_ph0, sizeof f_ph0, "%s/ph0.gpt2", dir);
    snprintf(f_ph30, sizeof f_ph30, "%s/ph30.gpt2", dir);
    snprintf(f_ph_out, sizeof f_ph_out, "%s/ph_out.gpt2", dir);
    struct pt_rec p_ph0[2] = {{c0, 0}, {c1, 60}};
    struct pt_rec p_ph30[2] = {{c1, 30}, {c2, 90}};
    CHECK(build_epoch_gpt2_file(f_ph0, p_ph0, 2u, 0, 0, 60u, 0, 0, 4096u) == 0);
    CHECK(build_epoch_gpt2_file(f_ph30, p_ph30, 2u, 0, 0, 60u, 0, 0, 4096u) == 0);
    memset(&mopts, 0, sizeof mopts);
    const char *in_ph[2] = {f_ph0, f_ph30};
    CHECK(manifest_cmd_merge_to_gpt2(in_ph, 2u, f_ph_out, &mopts, &mpts, &mbytes, err, sizeof err) != 0);

    /* 3. Round 2 M2 regression: verify MUST reject a .gpt2 with decreasing timestamps on equal Morton codes! */
    char f_eq[320];
    snprintf(f_eq, sizeof f_eq, "%s/eq_codes.gpt2", dir);
    struct pt_rec p_eq[2] = {{c0, 100}, {c0, 160}}; /* bucket 0, bucket 1 at identical Morton code */
    CHECK(build_epoch_gpt2_file(f_eq, p_eq, 2u, 0, 0, 60u, 0, 0, 4096u) == 0);
    CHECK(tilefile_verify_path(f_eq, &vr) == VERIFY_OK);
    /* Flip the 2-bit WM chunk from [0, 1] (0x02) to [1, 0] (0x01) and repair chunk CRC + wm_crc + header CRC */
    FILE *ef = fopen(f_eq, "r+b");
    CHECK(ef != NULL);
    CHECK(fseeko(ef, 0, SEEK_END) == 0);
    long flen = ftell(ef);
    CHECK(flen >= 512);
    unsigned char *fbuf = malloc((size_t)flen);
    CHECK(fbuf != NULL);
    CHECK(fseeko(ef, 0, SEEK_SET) == 0 && fread(fbuf, 1u, (size_t)flen, ef) == (size_t)flen);
    /* Read wm_off from GPT2 header offset 344 (le64) and wm_bytes at 352 (le64); wm_crc32 is at 372 */
    uint64_t wm_off = 0u, wm_bytes = 0u;
    for (unsigned k = 0u; k < 8u; k++) {
        wm_off |= (uint64_t)fbuf[344u + k] << (8u * k);
        wm_bytes |= (uint64_t)fbuf[352u + k] << (8u * k);
    }
    /* For wm_bits=1, n=2: 192B WM header + 64B line 0 (8B prefix1 + 56B bitwords) + 4B chunk_crc + 2B chunk_ones */
    unsigned char *sec = fbuf + wm_off;
    CHECK(wm_off + wm_bytes == (uint64_t)flen && wm_bytes == 192u + 64u + 6u);
    CHECK(sec[192u + 8u] == 0x02u); /* bit 0 = 0 (pos 0 -> bkt 0), bit 1 = 1 (pos 1 -> bkt 1) */
    sec[192u + 8u] = 0x01u;         /* flip to pos 0 -> bkt 1, pos 1 -> bkt 0 (decreasing on equal code!) */
    /* Recompute chunk_crc (64B line 0), wm_crc32 (192B header + 6B tables at header+372), and header CRC-32 */
    uint32_t ncrc = (uint32_t)crc32(0u, sec + 192u, 64u);
    for (unsigned k = 0u; k < 4u; k++)
        sec[192u + 64u + k] = (unsigned char)(ncrc >> (8u * k));
    uint32_t wmcrc = (uint32_t)crc32(0u, sec, 192u);
    wmcrc = (uint32_t)crc32(wmcrc, sec + 192u + 64u, 6u);
    for (unsigned k = 0u; k < 4u; k++)
        fbuf[372u + k] = (unsigned char)(wmcrc >> (8u * k));
    uint32_t hcrc = (uint32_t)crc32(0u, fbuf, 16u);
    hcrc = (uint32_t)crc32(hcrc, fbuf + 20u, 512u - 20u);
    for (unsigned k = 0u; k < 4u; k++)
        fbuf[16u + k] = (unsigned char)(hcrc >> (8u * k));
    CHECK(fseeko(ef, 0, SEEK_SET) == 0 && fwrite(fbuf, 1u, (size_t)flen, ef) == (size_t)flen);
    CHECK(fclose(ef) == 0);
    free(fbuf);
    CHECK(tilefile_verify_path(f_eq, &vr) == VERIFY_CORRUPT);

    rm_tree_shallow(dir);
}

/* Writes the manifest again as step 38 did: without notes. */
static void take_notes_away(const char *path)
{
    unsigned char buf[MANIFEST_MAX_FILE_SIZE];
    struct manifest_wire w;
    char err[192] = "";
    FILE *fp = fopen(path, "r+b");
    CHECK(fp != NULL);
    size_t len = fread(buf, 1u, sizeof buf, fp);
    CHECK(manifest_parse_buf(buf, len, &w, err, sizeof err) == 0 && w.has_notes);
    manifest_encode_wire(&w, NULL, buf, &len);
    CHECK(len == MANIFEST_HEADER_SIZE + (size_t)w.file_count * MANIFEST_ENTRY_SIZE);
    CHECK(fseeko(fp, 0, SEEK_SET) == 0 && fwrite(buf, 1u, len, fp) == len && fflush(fp) == 0);
    CHECK(ftruncate(fileno(fp), (off_t)len) == 0 && fclose(fp) == 0);
}

/* After every kind of commit the manifest has the statistics that reading all its points gives. Were they all read? Only
 * for the first one, for a manifest without notes (step 38 wrote those) and where the notes can't settle it (`even`:
 * points spread evenly over the world, so that no pixel stands out; after dropping some it may go either way). */
static void manifest_commits_read_only_what_changes(void)
{
    enum { PER_FILE = 60000, NFILES = 4 };
    const int64_t anchor = 1230768000;
    const uint32_t step = 60u;
    char dir[] = "/tmp/gpstiles_ut_man_stats_XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    struct pt_rec *pts = malloc(PER_FILE * sizeof *pts);
    CHECK(pts != NULL);
    uint32_t place[64][2]; /* none of them near the world's edges */
    for (unsigned i = 0u; i < 64u; i++) {
        place[i][0] = (1u << 29) + (uint32_t)(check_rand() % (UINT32_MAX - (1u << 30)));
        place[i][1] = (1u << 29) + (uint32_t)(check_rand() % (UINT32_MAX - (1u << 30)));
    }
    for (int even = 0; even < 2; even++) {
        char man[256], seg[NFILES][256], err[256] = "";
        snprintf(man, sizeof man, "%s/m%d.gpsm", dir, even);
        for (unsigned f = 0u; f < NFILES; f++) {
            for (unsigned i = 0u; i < PER_FILE; i++) {
                uint32_t x = (uint32_t)check_rand(), y = (uint32_t)check_rand();
                if (!even && i % 5u == 4u) { /* a tenth near each of two corners: the view box ends in the middle of these, now here, now a little beside */
                    x = (i % 10u == 4u ? 1u << 28 : 0xE8000000u) + x % (100u << 16);
                    y = (i % 10u == 4u ? 1u << 28 : 0xE8000000u) + y % (100u << 16);
                } else if (!even) { /* as devices report: the same places again and again, some exactly, some nearly */
                    const unsigned at = (unsigned)((check_rand() % 64u) * (check_rand() % 64u) / 64u);
                    const unsigned near = (unsigned)(check_rand() % 24u);
                    x = place[at][0] + (i % 3u == 0u ? x >> (31u - near) : 0u);
                    y = place[at][1] + (i % 3u == 0u ? y >> (31u - near) : 0u);
                }
                pts[i].code = geo_code(x, y);
                pts[i].ts = anchor + (int64_t)step * (int64_t)(f * 1000u + (unsigned)(check_rand() % 1000u));
            }
            snprintf(seg[f], sizeof seg[f], "%s/in%d_%u.gpt2", dir, even, f);
            CHECK(build_epoch_gpt2_file(seg[f], pts, PER_FILE, 1, anchor, step, 0, 0, 4096u) == 0);
        }
        for (unsigned op = 0u; op < 5u; op++) {
            struct manifest_commit_info ci;
            uint32_t dropped = 0u, before = 0u;
            const char *add[2] = {seg[op == 0u ? 0u : op == 1u ? 2u : 3u], seg[1]};
            memset(&ci, 0xFF, sizeof ci);
            if (op == 3u)
                take_notes_away(man);
            if (op == 2u) {
                CHECK(manifest_cmd_drop(man, MANIFEST_DROP_BEFORE, anchor + 1000 * (int64_t)step, NULL, &ci, &dropped, err,
                                        sizeof err) == 0 && dropped == 1u);
            } else if (op == 4u) {
                struct manifest_merge_opts opts = {.mem_bytes = 8u * 1024u * 1024u};
                CHECK(manifest_cmd_merge_compact(man, man, &opts, &ci, &before, err, sizeof err) == 0 && ci.seg_count == 1u);
            } else {
                CHECK(manifest_cmd_add(man, add, op == 0u ? 2u : 1u, &ci, err, sizeof err) == 0);
            }
            CHECK((even && op == 2u) || ci.read_all == (op == 0u || op == 3u || (even && op != 4u))); /* joining changes no point */

            struct manifest *m = NULL;
            CHECK(manifest_open(man, NULL, &m, err, sizeof err) == 0);
            const struct tilefile *files[NFILES];
            for (uint32_t i = 0u; i < m->seg_count; i++)
                files[i] = &m->segs[i].tf;
            struct build_header want;
            struct mapstats_notes notes;
            CHECK(m->has_notes && mapstats_read_all(files, m->seg_count, NULL, 0u, &m->notes, &notes, &want, err, sizeof err) == 0);
            CHECK(want.count == PER_FILE * (op == 0u || op == 2u ? 2u : 3u) && memcmp(&want, &m->header, sizeof want) == 0);
            manifest_close(m);
        }
    }
    free(pts);
    rm_tree_shallow(dir);
}

/* ---- Rollups ---- */

enum { ROLL_N = 2500, ROLL_SEGS = 6 };
#define ROLL_ANCHOR INT64_C(1230768000)
#define ROLL_STEP 60

struct roll_model {
    struct pt_rec *pts;     /* ROLL_N points for each of ROLL_SEGS segments */
    char in[ROLL_SEGS][320]; /* their files */
};

/* Counts the points of the segments in `has` (bit i: segment i) in a box and a time window, one by one. */
static uint64_t roll_count(const struct roll_model *rm, unsigned has, const struct area_box *b, int has_time, int64_t t0,
                           int64_t t1)
{
    uint64_t n = 0u;
    for (unsigned i = 0u; i < ROLL_SEGS * ROLL_N; i++) {
        uint32_t x, y;
        geo_split(rm->pts[i].code, &x, &y);
        int64_t t = rm->pts[i].ts - (rm->pts[i].ts - ROLL_ANCHOR) % ROLL_STEP;
        n += ((has >> (i / ROLL_N)) & 1u) != 0u && x >= b->x0 && x <= b->x1 && y >= b->y0 && y <= b->y1 &&
             (!has_time || (t >= t0 && t <= t1));
    }
    return n;
}

/* Asks a manifest every kind of question a rollup can answer, and compares with a count of the points in `has`. */
static void check_roll_answers(const struct manifest *m, const struct roll_model *rm, unsigned has)
{
    uint64_t *counts = malloc(65536u * sizeof *counts);
    CHECK(counts != NULL);
    /* Windows: none, all points, all but the first or last step, exactly each segment, and across segments. */
    int64_t win[3 + 2 * ROLL_SEGS][2];
    size_t n = 0u;
    win[n][0] = m->t_min_q, win[n++][1] = m->t_max_q;
    win[n][0] = m->t_min_q + 1, win[n++][1] = m->t_max_q;
    win[n][0] = m->t_min_q, win[n++][1] = m->t_max_q - 1;
    for (uint32_t i = 0u; i < m->seg_count; i++) {
        win[n][0] = m->segs[i].t_data_min_q, win[n++][1] = m->segs[i].t_data_max_q;
        win[n][0] = m->segs[i].t_data_min_q, win[n++][1] = m->t_max_q;
    }
    const char *boxes[3] = {"-100,20,-50,60", "-74.03,40.70,-73.95,40.78", "-73.981,40.749,-73.979,40.751"};
    for (size_t w = 0u; w <= n; w++) {
        const int timed = w > 0u;
        const int64_t t0 = timed ? win[w - 1u][0] : 0, t1 = timed ? win[w - 1u][1] : 0;
        const char *why = NULL;
        for (unsigned k = 0u; k < 3u; k++) {
            struct area_box b;
            uint64_t got = 0u;
            CHECK(area_parse_bbox(boxes[k], &b, &why) == 0);
            CHECK(manifest_area_count(m, &b, timed, t0, t1, &got) == AREA_OK);
            CHECK_EQ_U64(got, roll_count(rm, has, &b, timed, t0, t1));
            char text[160];
            double q[4];
            CHECK(sscanf(boxes[k], "%lf,%lf,%lf,%lf", &q[0], &q[1], &q[2], &q[3]) == 4);
            snprintf(text, sizeof text, "%f,%f,%f,%f,%f,%f,%f,%f", q[0], q[1], q[2], q[1], q[2], q[3], q[0], q[3]);
            struct area_polygon poly;
            CHECK(area_parse_poly_msg(text, &poly, &why) == AREA_OK);
            struct area_poly_request req = {.has_time = timed, .t0 = t0, .t1 = t1};
            struct area_poly_result pr;
            CHECK(manifest_poly_query_limits(m, &poly, &req, NULL, &pr, &why) == AREA_OK);
            CHECK_EQ_U64(pr.total, got); /* the polygon is the box */
        }
        for (unsigned z = 0u; z <= 14u; z += 7u) {
            const uint32_t px = geo_world_x(-73.98), py = geo_world_y(40.75);
            const uint32_t x = z == 0u ? 0u : px >> (32u - z), y = z == 0u ? 0u : py >> (32u - z);
            const uint32_t span = z == 0u ? UINT32_MAX : (UINT32_C(1) << (32u - z)) - 1u;
            const struct area_box b = {.x0 = z == 0u ? 0u : x << (32u - z), .y0 = z == 0u ? 0u : y << (32u - z),
                                       .x1 = (z == 0u ? 0u : x << (32u - z)) + span, .y1 = (z == 0u ? 0u : y << (32u - z)) + span};
            const uint64_t want = roll_count(rm, has, &b, timed, t0, t1);
            uint64_t got = 0u, points = 0u, sum = 0u;
            CHECK(manifest_count_tile_time(m, z, x, y, timed, t0, t1, &got) == 0);
            CHECK_EQ_U64(got, want);
            CHECK((timed ? manifest_tile_counts_time(m, z, x, y, t0, t1, counts, &points)
                         : manifest_tile_counts(m, z, x, y, counts, &points)) == 0);
            for (unsigned p = 0u; p < 65536u; p++)
                sum += counts[p];
            CHECK(points == want && sum == want);
            const struct area_box pixel = {.x0 = px & ~(span >> 8), .y0 = py & ~(span >> 8), .x1 = px | (span >> 8), .y1 = py | (span >> 8)};
            CHECK_EQ_U64(counts[(((py - b.y0) >> (24u - z)) << 8) + ((px - b.x0) >> (24u - z))],
                         roll_count(rm, has, &pixel, timed, t0, t1));
        }
    }
    free(counts);
}

/* Opens and verifies a manifest, checks what its rollup covers and what it answers. */
static void check_rolled(const char *path, const struct roll_model *rm, unsigned has, uint64_t covers)
{
    struct manifest *m = NULL;
    struct manifest_verify_result vr;
    char err[192] = "";
    CHECK(manifest_verify_path(path, &vr) == VERIFY_OK);
    CHECK(manifest_open(path, NULL, &m, err, sizeof err) == 0);
    uint32_t n = 0u;
    CHECK((manifest_rollup(m, &n) != NULL) == (covers != 0u) && m->rollup_covers == covers && vr.rollup_segments == n);
    check_roll_answers(m, rm, has);
    manifest_close(m);
}

static void overwrite_points(const char *dir, const struct manifest_seg *f)
{
    static const unsigned char zeros[4096];
    char path[640];
    snprintf(path, sizeof path, "%s/%s", dir, f->filename);
    FILE *fp = fopen(path, "r+b");
    CHECK(fp != NULL && fseeko(fp, 512, SEEK_SET) == 0 && fwrite(zeros, 1u, sizeof zeros, fp) == sizeof zeros && fclose(fp) == 0);
}

/* Segments that know their points' seconds: the rollup, which has no times, answers for a window that holds their first and last second, and for no
 * shorter one, though these lie within a step. */
static void manifest_rollup_is_asked_to_the_second(void)
{
    enum { POINTS = 5000 };
    const uint32_t left = 0x90000000u, top = 0x60000000u, cell = 65536u;
    char dir[] = "/tmp/gpstiles_ut_rols_XXXXXX", name[2][320], man[320], err[192] = "";
    struct pt_rec *pts = malloc(2u * POINTS * sizeof *pts);
    CHECK(pts != NULL && mkdtemp(dir) != NULL);
    for (unsigned i = 0u; i < 2u * POINTS; i++)
        pts[i] = (struct pt_rec){geo_code(left + (uint32_t)(check_rand() % 1000u) * cell, top + (uint32_t)(check_rand() % 1000u) * cell),
                                 ROLL_ANCHOR + ((int64_t)(i / POINTS) * 32768 + 100 + (int64_t)(check_rand() % 20000u)) * ROLL_STEP + 20 + (int64_t)(check_rand() % 20u)};
    const int64_t first = ROLL_ANCHOR + 100 * ROLL_STEP + 5, last = ROLL_ANCHOR + (32768 + 20099) * ROLL_STEP + 50;
    pts[0] = (struct pt_rec){geo_code(left + 300u * cell, top + 300u * cell), first};
    pts[2u * POINTS - 1u] = (struct pt_rec){pts[0].code, last};
    const char *in[2] = {name[0], name[1]};
    for (unsigned s = 0u; s < 2u; s++) {
        snprintf(name[s], sizeof name[s], "%s/in%u.gpt2", dir, s);
        CHECK(build_seconds_file(name[s], pts + s * POINTS, POINTS, 1, ROLL_ANCHOR, ROLL_STEP) == 0);
    }
    snprintf(man, sizeof man, "%s/m.gpsm", dir);
    struct manifest_commit_info ci;
    const struct manifest_merge_opts opts = {.mem_bytes = 8u * 1024u * 1024u};
    CHECK(manifest_cmd_add(man, in, 2u, &ci, err, sizeof err) == 0 && manifest_cmd_rollup(man, &opts, &ci, err, sizeof err) == 0 && ci.rollup_segments == 2u);
    struct manifest *m = NULL;
    CHECK(manifest_open(man, NULL, &m, err, sizeof err) == 0);
    CHECK(first == m->t_min_q + 5 && last == m->t_max_q + 50); /* so there are shorter windows that hold the same steps */
    const struct {
        int64_t t0, t1;
        int by_rollup;
    } window[] = {{first, last, 1}, {m->t_min_q, last + 1, 1}, {INT64_MIN, INT64_MAX, 1}, {first + 1, last, 0}, {first, last - 1, 0}, {first + 1, INT64_MAX, 0}, {INT64_MIN, last - 1, 0}};
    /* A box that cuts blocks of points, and the tile 7/72/48. */
    const struct area_box box = {.x0 = left + 100u * cell, .y0 = top + 100u * cell, .x1 = left + 899u * cell, .y1 = top + 899u * cell};
    for (int damaged = 0; damaged < 2; damaged++) {
        for (size_t i = 0u; i < sizeof window / sizeof window[0]; i++) {
            uint64_t in_box = 0u, in_tile = 0u, got = 0u;
            for (unsigned k = 0u; k < 2u * POINTS; k++) {
                uint32_t x, y;
                geo_split(pts[k].code, &x, &y);
                if (pts[k].ts < window[i].t0 || pts[k].ts > window[i].t1)
                    continue;
                in_box += x >= box.x0 && x <= box.x1 && y >= box.y0 && y <= box.y1;
                in_tile += x >> 25 == 72u && y >> 25 == 48u;
            }
            const int answered = !damaged || window[i].by_rollup;
            CHECK((manifest_area_count(m, &box, 1, window[i].t0, window[i].t1, &got) == AREA_OK) == answered && (!answered || got == in_box));
            CHECK((manifest_count_tile_time(m, 7u, 72u, 48u, 1, window[i].t0, window[i].t1, &got) == 0) == answered && (!answered || got == in_tile));
        }
        manifest_close(m); /* and once more, with the segments' points overwritten */
        CHECK(manifest_open(man, NULL, &m, err, sizeof err) == 0);
        overwrite_points(dir, &m->segs[0]);
        overwrite_points(dir, &m->segs[1]);
    }
    manifest_close(m);
    free(pts);
    rm_tree_shallow(dir);
}

static void manifest_rollup_answers_for_its_segments(void)
{
    char dir[] = "/tmp/gpstiles_ut_roll_XXXXXX", dir2[] = "/tmp/gpstiles_ut_rol2_XXXXXX";
    CHECK(mkdtemp(dir) != NULL && mkdtemp(dir2) != NULL);
    struct roll_model rm;
    rm.pts = malloc(sizeof *rm.pts * ROLL_SEGS * ROLL_N);
    CHECK(rm.pts != NULL);
    /* Segments 0 and 1 in slot 0, 2 and 3 in slot 1, 4 and 5 in slot 2: half of a slot between two of them. */
    for (unsigned i = 0u; i < ROLL_SEGS * ROLL_N; i++) {
        double lon = -74.05 + (double)(check_rand() % 1000u) / 1000.0 * 0.14, lat = 40.68 + (double)(check_rand() % 1000u) / 1000.0 * 0.14;
        uint64_t minute = (uint64_t)(i / ROLL_N) * 32768u + 100u + check_rand() % 20000u;
        rm.pts[i] = (struct pt_rec){i % 9u == 0u ? geo_code(geo_world_x(-73.98), geo_world_y(40.75)) : geo_code(geo_world_x(lon), geo_world_y(lat)),
                                    ROLL_ANCHOR + (int64_t)(minute * ROLL_STEP + check_rand() % ROLL_STEP)};
    }
    for (unsigned i = 0u; i < ROLL_SEGS; i++) {
        snprintf(rm.in[i], sizeof rm.in[i], "%s/in%u.gpt2", dir, i);
        CHECK(build_epoch_gpt2_file(rm.in[i], rm.pts + i * ROLL_N, ROLL_N, 1, ROLL_ANCHOR, ROLL_STEP, 0, 0, 4096u) == 0);
    }
    char man[320], man2[320], err[192] = "";
    snprintf(man, sizeof man, "%s/m.gpsm", dir);
    snprintf(man2, sizeof man2, "%s/other.gpsm", dir2);
    const struct manifest_merge_opts opts = {.mem_bytes = 8u * 1024u * 1024u};
    struct manifest_commit_info ci;
    uint32_t n = 0u;

    const char *one[1] = {rm.in[0]};
    CHECK(manifest_cmd_add(man, one, 1u, &ci, err, sizeof err) == 0 && ci.generation == 1u);
    CHECK(manifest_cmd_rollup(man, &opts, &ci, err, sizeof err) == 0);
    CHECK(ci.generation == 1u && ci.rollup_segments == 0u); /* one segment needs none */
    const char *three[3] = {rm.in[1], rm.in[3], rm.in[4]};
    CHECK(manifest_cmd_add(man, three, 3u, &ci, err, sizeof err) == 0);
    CHECK(manifest_cmd_rollup(man, &opts, &ci, err, sizeof err) == 0 && ci.generation == 3u && ci.rollup_segments == 4u);
    check_rolled(man, &rm, 27u, 15u);
    CHECK(manifest_cmd_rollup(man, &opts, &ci, err, sizeof err) == 0 && ci.generation == 3u); /* nothing to do */

    /* A segment between the others moves the places of those after it. */
    one[0] = rm.in[2];
    CHECK(manifest_cmd_add(man, one, 1u, &ci, err, sizeof err) == 0 && ci.rollup_segments == 4u && !ci.rollup_removed);
    CHECK(!ci.read_all);
    check_rolled(man, &rm, 31u, 27u);
    CHECK(manifest_cmd_rollup(man, &opts, &ci, err, sizeof err) == 0 && ci.rollup_segments == 5u); /* old rollup + one */
    check_rolled(man, &rm, 31u, 31u);

    /* Joining segments that are all in the rollup keeps it, here and in another folder. */
    CHECK(manifest_cmd_merge_compact(man, man2, &opts, &ci, &n, err, sizeof err) == 0 && ci.rollup_segments == 3u);
    check_rolled(man2, &rm, 31u, 7u);
    CHECK(manifest_cmd_merge_compact(man, man, &opts, &ci, &n, err, sizeof err) == 0);
    CHECK(n == 5u && ci.seg_count == 3u && ci.rollup_segments == 3u && !ci.rollup_removed);
    check_rolled(man, &rm, 31u, 7u);

    /* Joining one that is in it with one that isn't leaves points in the rollup that belong to no whole segment. */
    one[0] = rm.in[5];
    CHECK(manifest_cmd_add(man, one, 1u, &ci, err, sizeof err) == 0 && ci.seg_count == 4u && ci.rollup_segments == 3u);
    check_rolled(man, &rm, 63u, 7u);
    CHECK(manifest_cmd_merge_compact(man, man, &opts, &ci, &n, err, sizeof err) == 0);
    CHECK(ci.seg_count == 3u && ci.rollup_segments == 0u && ci.rollup_removed);
    check_rolled(man, &rm, 63u, 0u);

    /* So does dropping one that is in it. Dropping the rollup by its name leaves the segments. */
    CHECK(manifest_cmd_rollup(man, &opts, &ci, err, sizeof err) == 0 && ci.rollup_segments == 3u);
    CHECK(manifest_cmd_drop(man, MANIFEST_DROP_SLOT, 2, NULL, &ci, &n, err, sizeof err) == 0);
    CHECK(n == 1u && ci.seg_count == 2u && ci.rollup_segments == 0u && ci.rollup_removed);
    check_rolled(man, &rm, 15u, 0u);
    CHECK(manifest_cmd_rollup(man, &opts, &ci, err, sizeof err) == 0 && ci.rollup_segments == 2u);
    CHECK(manifest_cmd_drop(man, MANIFEST_DROP_BEFORE, ROLL_ANCHOR, NULL, &ci, &n, err, sizeof err) != 0); /* no segment is that old */
    struct manifest *m = NULL;
    CHECK(manifest_open(man, NULL, &m, err, sizeof err) == 0);
    char name[MANIFEST_NAME_MAX];
    memcpy(name, manifest_rollup(m, &n)->filename, sizeof name);
    manifest_close(m);
    CHECK(manifest_cmd_drop(man, MANIFEST_DROP_FILE, 0, name, &ci, &n, err, sizeof err) == 0 && n == 1u && ci.seg_count == 2u);
    check_rolled(man, &rm, 15u, 0u);

    /* gc keeps the rollup that is in use and removes the others. */
    CHECK(manifest_cmd_rollup(man, &opts, &ci, err, sizeof err) == 0 && ci.rollup_segments == 2u);
    uint32_t removed = 0u;
    CHECK(manifest_cmd_gc(man, 0, &removed, &n, err, sizeof err) == 0 && n == 3u);
    CHECK(removed == 10u); /* six segments and one joined from two of them, three older rollups */
    check_rolled(man, &rm, 15u, 3u);

    /* Who is asked? With the segments' points overwritten, only what the rollup answers still works. */
    struct area_box world;
    const char *why = NULL;
    uint64_t got = 0u;
    CHECK(area_parse_bbox("-74.02,40.69,-73.95,40.78", &world, &why) == 0);
    CHECK(manifest_open(man, NULL, &m, err, sizeof err) == 0);
    overwrite_points(dir, &m->segs[0]);
    overwrite_points(dir, &m->segs[1]);
    CHECK(manifest_area_count(m, &world, 0, 0, 0, &got) == AREA_OK && got == roll_count(&rm, 15u, &world, 0, 0, 0));
    CHECK(manifest_area_count(m, &world, 1, m->t_min_q, m->t_max_q, &got) == AREA_OK && got == roll_count(&rm, 15u, &world, 0, 0, 0));
    CHECK(manifest_area_count(m, &world, 1, m->t_min_q + 1, m->t_max_q, &got) != AREA_OK);
    CHECK(manifest_area_count(m, &world, 1, m->t_min_q, m->t_max_q - 1, &got) != AREA_OK);
    struct area_polygon poly;
    struct area_poly_result pr;
    struct area_hotspots_result spots;
    uint64_t *cells = malloc(65536u * sizeof *cells);
    CHECK(cells != NULL && area_parse_poly_msg("-74.02,40.69,-73.95,40.69,-73.95,40.78,-74.02,40.78", &poly, &why) == AREA_OK);
    const uint32_t tx = geo_world_x(-73.98) >> 18, ty = geo_world_y(40.75) >> 18; /* zoom 14 */
    for (int cut = -1; cut < 2; cut++) { /* no window, one with all points, one that cuts the first off */
        const int timed = cut >= 0, answered = cut < 1;
        const int64_t t0 = timed ? m->t_min_q + cut : 0, t1 = timed ? m->t_max_q : 0;
        const struct area_poly_request req = {.has_time = timed, .t0 = t0, .t1 = t1};
        CHECK((manifest_count_tile_time(m, 14u, tx, ty, timed, t0, t1, &got) == 0) == answered);
        CHECK((manifest_poly_query_limits(m, &poly, &req, NULL, &pr, &why) == AREA_OK) == answered);
        CHECK((manifest_area_hotspots(m, &world, timed, t0, t1, 0, 0, 0, 3u, &spots) == AREA_OK) == answered);
        CHECK(((timed ? manifest_tile_counts_time(m, 14u, tx, ty, t0, t1, cells, &got)
                      : manifest_tile_counts(m, 14u, tx, ty, cells, &got)) == 0) == answered);
    }
    free(cells);
    manifest_close(m);
    free(rm.pts);
    rm_tree_shallow(dir);
    rm_tree_shallow(dir2);
}

/* Writes `w` as the manifest `name` in dir, with notes or (NULL) without. */
static void write_wire(const char *dir, const char *name, const struct manifest_wire *w, const struct mapstats_notes *notes,
                       char path[320])
{
    unsigned char bytes[MANIFEST_MAX_FILE_SIZE];
    size_t len = 0u;
    manifest_encode_wire(w, notes, bytes, &len);
    snprintf(path, 320u, "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL && fwrite(bytes, 1u, len, f) == len && fclose(f) == 0);
}

/* Manifests with valid checksums that say something wrong, and a merge that would write over a file one of them needs. */
static void manifest_refuses_what_would_answer_wrongly(void)
{
    char dir[] = "/tmp/gpstiles_ut_wrong_XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    struct pt_rec *pts = malloc(3u * ROLL_N * sizeof *pts);
    CHECK(pts != NULL);
    char in[3][320], man[320], other[320], err[192] = "";
    const char *files[3];
    for (unsigned i = 0u; i < 3u; i++) { /* a region each, and one place that all have in common */
        for (unsigned k = 0u; k < ROLL_N; k++)
            pts[i * ROLL_N + k] = (struct pt_rec){k % 9u == 0u ? geo_code(7000000u, 7000000u) : geo_code(10000000u * (i + 1u) + (uint32_t)(check_rand() % 1000000u), 9000000u),
                                                  ROLL_ANCHOR + (int64_t)(i * 1000u + k % 900u) * ROLL_STEP};
        snprintf(in[i], sizeof in[i], "%s/in%u.gpt2", dir, i);
        CHECK(build_epoch_gpt2_file(in[i], pts + i * ROLL_N, ROLL_N, 1, ROLL_ANCHOR, ROLL_STEP, 0, 0, 4096u) == 0);
        files[i] = in[i];
    }
    snprintf(man, sizeof man, "%s/m.gpsm", dir);
    const struct manifest_merge_opts opts = {.mem_bytes = 8u * 1024u * 1024u};
    struct manifest_commit_info ci;
    struct manifest *m = NULL;
    struct manifest_wire w;
    unsigned char bytes[MANIFEST_MAX_FILE_SIZE];
    uint32_t n = 0u;
    CHECK(manifest_cmd_add(man, files, 2u, &ci, err, sizeof err) == 0);
    CHECK(manifest_cmd_rollup(man, &opts, &ci, err, sizeof err) == 0 && ci.rollup_segments == 2u);
    CHECK(manifest_cmd_add(man, files + 2, 1u, &ci, err, sizeof err) == 0 && ci.rollup_segments == 2u);
    FILE *f = fopen(man, "rb");
    CHECK(f != NULL);
    size_t len = fread(bytes, 1u, sizeof bytes, f);
    CHECK(fclose(f) == 0 && manifest_parse_buf(bytes, len, &w, err, sizeof err) == 0 && w.rollup_covers == 3u);
    struct mapstats_notes notes;
    CHECK(manifest_load_notes(&w, bytes, len, &notes) == &notes);

    /* The rollup of segments 0 and 1 said to be that of 0 and 2, which have as many points: segment 1 would count twice. */
    w.rollup_covers = 5u;
    write_wire(dir, "mask.gpsm", &w, &notes, other);
    CHECK(manifest_open(other, NULL, &m, err, sizeof err) != 0 && strstr(err, "doesn't hold the points of its segments") != NULL);
    CHECK(unlink(other) == 0);
    w.rollup_covers = 3u;

    /* Sizes that fit in 64 bits without the rollup's, but not with it. */
    struct manifest_wire big = w;
    big.entries[0].file_size = big.entries[1].file_size = big.entries[3].file_size = (uint64_t)INT64_MAX;
    big.entries[2].file_size = GPT2_HEADER_SIZE;
    big.entries[0].file_size -= GPT2_HEADER_SIZE;
    big.total_bytes = 2u * (uint64_t)INT64_MAX;
    write_wire(dir, "big.gpsm", &big, &notes, other);
    CHECK(manifest_open(other, NULL, &m, err, sizeof err) != 0 && strstr(err, "totals overflow") != NULL);
    big.file_count = big.seg_count;
    big.rollup_covers = 0u;
    write_wire(dir, "big.gpsm", &big, &notes, other); /* and without it, the sizes are only not those of the files */
    CHECK(manifest_open(other, NULL, &m, err, sizeof err) != 0 && strstr(err, "totals overflow") == NULL && strstr(err, "size") != NULL);
    CHECK(unlink(other) == 0);

    /* A densest pixel of the finest zoom that fits each file but not all of them, with notes that say the same: joining the
     * files shows it, and must not end in a manifest that nobody can open. */
    w.file_count = w.seg_count;
    w.rollup_covers = 0u;
    const unsigned fine = GEO_MAX_ZOOM;
    uint64_t low = 0u;
    CHECK(manifest_open(man, NULL, &m, err, sizeof err) == 0);
    for (uint32_t i = 0u; i < 3u; i++)
        low = m->segs[i].tf.header.max_pixel_count[fine] > low ? m->segs[i].tf.header.max_pixel_count[fine] : low;
    manifest_close(m);
    CHECK(low < w.header.max_pixel_count[fine]);
    w.header.max_pixel_count[fine] = low;
    for (unsigned k = 0u; k < MAPSTATS_PEAKS; k++)
        notes.zoom[fine].count[k] = notes.zoom[fine].count[k] < low ? notes.zoom[fine].count[k] : low;
    notes.zoom[fine].rest = notes.zoom[fine].rest < low ? notes.zoom[fine].rest : low;
    struct manifest_verify_result vr;
    write_wire(dir, "low.gpsm", &w, &notes, other);
    CHECK(manifest_verify_path(other, &vr) == VERIFY_CORRUPT && strstr(vr.message, "notes") != NULL);
    CHECK(manifest_cmd_merge_compact(other, other, &opts, &ci, &n, err, sizeof err) != 0 && strstr(err, "exceeds manifest") != NULL);
    CHECK(manifest_open(other, NULL, &m, err, sizeof err) == 0 && m->generation == w.generation && m->seg_count == 3u);

    /* Merging plain files into one must not replace a file that a manifest beside it names. */
    char target[640];
    uint64_t points = 0u, size = 0u;
    snprintf(target, sizeof target, "%s/%s", dir, m->segs[2].filename);
    manifest_close(m);
    CHECK(manifest_cmd_merge_to_gpt2(files, 2u, target, &opts, &points, &size, err, sizeof err) != 0 &&
          strstr(err, "a name like those that manifests give") != NULL);
    CHECK(manifest_verify_path(man, &vr) == VERIFY_OK && vr.total_points == 3u * ROLL_N);
    /* The same without notes, as step 38 wrote it: every point is read, and the next manifest is right again. */
    write_wire(dir, "low.gpsm", &w, NULL, other);
    CHECK(manifest_verify_path(other, &vr) == VERIFY_CORRUPT && strstr(vr.message, "max_pixel_count") != NULL);
    CHECK(manifest_cmd_merge_compact(other, other, &opts, &ci, &n, err, sizeof err) == 0 && ci.read_all && ci.seg_count == 1u);
    CHECK(manifest_verify_path(other, &vr) == VERIFY_OK && vr.total_points == 3u * ROLL_N);
    snprintf(target, sizeof target, "%s/new.gpt2", dir);
    CHECK(manifest_cmd_merge_to_gpt2(files, 2u, target, &opts, &points, &size, err, sizeof err) == 0 && points == 2u * ROLL_N);

    /* A manifest by another program can name its files as it likes. Asked twice: before the work and after it. */
    CHECK(manifest_open(man, NULL, &m, err, sizeof err) == 0);
    snprintf(target, sizeof target, "%s/%s", dir, m->segs[0].filename);
    manifest_close(m);
    snprintf(w.entries[0].filename, sizeof w.entries[0].filename, "monday.gpt2");
    CHECK(rename(other, in[0]) == 0); /* the compacted manifest: not needed any more */
    snprintf(other, sizeof other, "%s/monday.gpt2", dir);
    CHECK(link(target, other) == 0);
    write_wire(dir, "named.gpsm", &w, NULL, other);
    const int dfd = open(dir, O_RDONLY | O_DIRECTORY);
    CHECK(dfd >= 0);
    for (unsigned i = 0u; i < 2u; i++) {
        CHECK(manifest_refuses_output(dfd, "monday.gpt2", err, sizeof err) == 1 && strstr(err, "a manifest in this folder needs") != NULL);
        CHECK(manifest_refuses_output(dfd, "new.gpt2", err, sizeof err) == 0);
        CHECK(manifest_refuses_output(dfd, "named.gpsm", err, sizeof err) == 1);
        CHECK(manifest_refuses_output(dfd, "tuesday.gpsm", err, sizeof err) == 1);
        CHECK(manifest_refuses_output(dfd, "a.rollup.0123456789abcdef.gpt2", err, sizeof err) == 1);
        CHECK(manifest_refuses_output(dfd, "a.s-3.0123456789abcdef.gpt2", err, sizeof err) == 1);
        CHECK(manifest_refuses_output(dfd, "a.s-3.0123456789abcde.gpt2", err, sizeof err) == 0);
        struct stat st; /* the same file by another name, on the disks of most Macs */
        CHECK(manifest_refuses_output(dfd, "NAMED.GPSM", err, sizeof err) == (fstatat(dfd, "NAMED.GPSM", &st, 0) == 0));
    }
    f = fopen(other, "r+b"); /* a damaged manifest doesn't keep anyone from writing a file it can't be said to need */
    CHECK(f != NULL && fputc('x', f) == 'x' && fclose(f) == 0);
    CHECK(manifest_refuses_output(dfd, "new.gpt2", err, sizeof err) == 0);
    CHECK(close(dfd) == 0 && unlink(other) == 0);

    /* Dropping the rollup by its own name says that it is gone. */
    char name[MANIFEST_NAME_MAX];
    CHECK(manifest_open(man, NULL, &m, err, sizeof err) == 0);
    memcpy(name, manifest_rollup(m, &n)->filename, sizeof name);
    manifest_close(m);
    CHECK(manifest_cmd_drop(man, MANIFEST_DROP_FILE, 0, name, &ci, &n, err, sizeof err) == 0 && ci.rollup_removed && ci.seg_count == 3u);
    CHECK(manifest_cmd_drop(man, MANIFEST_DROP_BEFORE, ROLL_ANCHOR + 1000 * ROLL_STEP, NULL, &ci, &n, err, sizeof err) == 0 && !ci.rollup_removed);
    free(pts);
    rm_tree_shallow(dir);
}

/* A rollup with as many points as its segments, one of them at another place: verify reads them all and finds it. */
static void verify_compares_a_rollup_with_its_segments(void)
{
    char dir[] = "/tmp/gpstiles_ut_rolv_XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    struct pt_rec *pts = malloc(2u * ROLL_N * sizeof *pts);
    CHECK(pts != NULL);
    for (unsigned i = 0u; i < 2u * ROLL_N; i++)
        pts[i] = (struct pt_rec){geo_code((uint32_t)(check_rand() >> 34) + 1000000u, (uint32_t)(check_rand() >> 34) + 1000000u),
                                 ROLL_ANCHOR + ROLL_STEP * (int64_t)i};
    pts[0].code = geo_code(5000u, 5000u); /* keeps the bounds, whichever point moves */
    pts[1].code = geo_code(UINT32_MAX - 5000u, UINT32_MAX - 5000u);
    unsigned char bytes[2][MANIFEST_MAX_FILE_SIZE];
    struct manifest_wire w[2];
    char err[192] = "", man[2][320];
    for (unsigned v = 0u; v < 2u; v++) {
        char in[2][320];
        const char *add[2] = {in[0], in[1]};
        const struct manifest_merge_opts opts = {.mem_bytes = 8u * 1024u * 1024u};
        struct manifest_commit_info ci;
        for (unsigned i = 0u; i < 2u; i++) {
            snprintf(in[i], sizeof in[i], "%s/v%u_%u.gpt2", dir, v, i);
            CHECK(build_epoch_gpt2_file(in[i], pts + i * ROLL_N, ROLL_N, 1, ROLL_ANCHOR, ROLL_STEP, 0, 0, 4096u) == 0);
        }
        snprintf(man[v], sizeof man[v], "%s/v%u.gpsm", dir, v);
        CHECK(manifest_cmd_add(man[v], add, 2u, &ci, err, sizeof err) == 0);
        CHECK(manifest_cmd_rollup(man[v], &opts, &ci, err, sizeof err) == 0 && ci.rollup_segments == 2u);
        FILE *f = fopen(man[v], "rb");
        CHECK(f != NULL);
        size_t len = fread(bytes[v], 1u, sizeof bytes[v], f);
        CHECK(fclose(f) == 0 && manifest_parse_buf(bytes[v], len, &w[v], err, sizeof err) == 0 && w[v].file_count == 3u);
        uint32_t x, y;
        geo_split(pts[ROLL_N + 77u].code, &x, &y);
        pts[ROLL_N + 77u].code = geo_code(x ^ 1u, y); /* for the second manifest */
    }
    struct manifest_verify_result vr;
    CHECK(manifest_verify_path(man[0], &vr) == VERIFY_OK && manifest_verify_path(man[1], &vr) == VERIFY_OK);
    CHECK(w[0].entries[2].count == w[1].entries[2].count && w[0].entries[2].fp1 != w[1].entries[2].fp1);
    w[0].entries[2] = w[1].entries[2];
    size_t len = 0u;
    manifest_encode_wire(&w[0], NULL, bytes[0], &len);
    FILE *f = fopen(man[0], "wb");
    CHECK(f != NULL && fwrite(bytes[0], 1u, len, f) == len && fclose(f) == 0);
    CHECK(manifest_verify_path(man[0], &vr) == VERIFY_CORRUPT && strstr(vr.message, "rollup") != NULL);
    free(pts);
    rm_tree_shallow(dir);
}

const struct check_case manifest_cases[] = {
    {"manifest_grid_slot_math_edge_cases",
     "overflow or negative floor-division bugs in gpt2_slot_epoch / gpt2_compute_epoch_slot across pre-1970, slot boundaries, or IMPORT_TIME_MIN/MAX (step 38)",
     manifest_grid_slot_math_edge_cases},
    {"gpt2_slot_wm_params_counts_from_the_best_place",
     "a segment's time index wider than its data needs (15 bits instead of 11 for a month of taxis), starting where histogram bins can't be split exactly, or accepting times outside the slot (step 41)",
     gpt2_slot_wm_params_counts_from_the_best_place},
    {"manifest_answers_do_not_depend_on_where_segments_count_time_from",
     "histograms, time windows or exported times wrong when a segment's time index starts inside its slot, or when a manifest mixes such segments with step 38's (step 41)",
     manifest_answers_do_not_depend_on_where_segments_count_time_from},
    {"manifest_commits_read_only_what_changes",
     "adding, dropping or joining segments writes statistics or notes that aren't true about the points, reads the whole history for each new day, or trusts notes that a manifest of step 38 doesn't have (step 41)",
     manifest_commits_read_only_what_changes},
    {"manifest_rollup_is_asked_to_the_second",
     "a window that leaves out the first or the last point answered by the rollup, which has no times, because it holds the segments' first and last steps (step 49)",
     manifest_rollup_is_asked_to_the_second},
    {"manifest_rollup_answers_for_its_segments",
     "with a rollup, points counted twice or not at all (after a segment was added between others, joined or dropped), a window that cuts a covered segment answered without its time, a rollup kept whose points are gone, or gc deleting the one in use (step 41)",
     manifest_rollup_answers_for_its_segments},
    {"manifest_refuses_what_would_answer_wrongly",
     "points counted twice through a rollup said to cover other segments, a commit replacing a good manifest with one that can't be opened, or a plain merge writing over a file a manifest names (step 41)",
     manifest_refuses_what_would_answer_wrongly},
    {"verify_compares_a_rollup_with_its_segments",
     "verify accepting a rollup that has the right number of points at other places (step 41)",
     verify_compares_a_rollup_with_its_segments},
    {"manifest_filename_validation",
     "path traversal, symlink-escape, or invalid filename accepted by manifest_valid_filename (step 38)",
     manifest_filename_validation},
    {"manifest_three_way_parity",
     "tile/count/histogram/export/polygon drift between monolith .gpt2, multi-segment .gpsm, and merge --compact / merge -o .gpt2, shared polygon budget multiplication across K segments, drop/gc orphan bugs, or symlink acceptance (step 38)",
     manifest_three_way_parity},
    {"manifest_polygon_limits_grow_with_the_files",
     "a polygon that one file answers refused by the same points in segments, because all of them share the limits of one file, or a caller's own limits exceeded (step 41)",
     manifest_polygon_limits_grow_with_the_files},
    {"manifest_merge_edge_cases_and_verify",
     "raw-vs-quantized t_data_min underflow in merge, single-bucket/regrid merge validity, phase-mismatched default merge, or equal-code decreasing bucket order escaping verify (step 38)",
     manifest_merge_edge_cases_and_verify},
};
const size_t manifest_cases_count = sizeof manifest_cases / sizeof manifest_cases[0];
