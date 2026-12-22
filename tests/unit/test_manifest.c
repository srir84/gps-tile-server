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
#include "tilefile.h"
#include "verify.h"

struct pt_rec {
    uint64_t code;
    int64_t ts;
};

static void put_le64_u(unsigned char *p, uint64_t v)
{
    for (unsigned k = 0u; k < 8u; k++)
        p[k] = (unsigned char)(v >> (8u * k));
}

static FILE *ut_open_tmp(void *ctx)
{
    (void)ctx;
    return tmpfile();
}

static int build_epoch_gpt2_file(const char *path, const struct pt_rec *pts, size_t n, int has_grid, int64_t anchor,
                                 uint32_t step, int has_slot, int64_t slot, uint64_t pyr_thresh)
{
    FILE *in = tmpfile();
    FILE *runs = tmpfile();
    FILE *out = fopen(path, "wb");
    if (in == NULL || runs == NULL || out == NULL) {
        if (in)
            fclose(in);
        if (runs)
            fclose(runs);
        if (out)
            fclose(out);
        return -1;
    }
    unsigned char thdr[IMPORT_TIMED_HEADER_SIZE];
    import_encode_timed_header(thdr, (uint64_t)n);
    if (fwrite(thdr, 1u, sizeof thdr, in) != sizeof thdr)
        goto fail;
    for (size_t i = 0u; i < n; i++) {
        unsigned char rec[16];
        put_le64_u(rec, pts[i].code);
        put_le64_u(rec + 8, (uint64_t)pts[i].ts);
        if (fwrite(rec, 1u, sizeof rec, in) != sizeof rec)
            goto fail;
    }
    if (fflush(in) != 0 || fseeko(in, 0, SEEK_SET) != 0)
        goto fail;
    struct build *b = build_start(65536u, runs);
    if (b == NULL || build_add_mode(b, in, 2) != BUILD_OK) {
        build_free(b);
        goto fail;
    }
    struct build_finish_opts opts = {
        .format = BUILD_FORMAT_V2,
        .pyr_thresh = pyr_thresh,
        .time_step = step,
        .min_time_step_out = NULL,
        .open_tmp = ut_open_tmp,
        .tmp_ctx = NULL,
        .has_grid = has_grid,
        .grid_anchor = anchor,
        .has_slot = has_slot,
        .want_slot = slot,
    };
    struct build_header hdr;
    size_t runs_used = 0u;
    enum build_status st = build_finish_opts(b, out, &opts, &hdr, &runs_used);
    build_free(b);
    fclose(in);
    fclose(runs);
    if (fclose(out) != 0 || st != BUILD_OK) {
        unlink(path);
        return -1;
    }
    return 0;
fail:
    fclose(in);
    fclose(runs);
    fclose(out);
    unlink(path);
    return -1;
}

static void rm_tree_shallow(const char *dir)
{
    DIR *d = opendir(dir);
    if (d != NULL) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                continue;
            char p[512];
            int n = snprintf(p, sizeof p, "%s/%s", dir, de->d_name);
            if (n > 0 && (size_t)n < sizeof p)
                (void)unlink(p);
        }
        closedir(d);
    }
    (void)rmdir(dir);
}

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

struct tf_exp_ctx {
    struct exp_buf *b;
    int64_t t_epoch;
    uint32_t t_step;
};

static int collect_tf_row(uint32_t x, uint32_t y, uint16_t bkt, void *ctx)
{
    struct tf_exp_ctx *c = ctx;
    if (c->b->n >= c->b->cap)
        return 1;
    c->b->rows[c->b->n++] = (struct exp_row){x, y, c->t_epoch + (int64_t)bkt * (int64_t)c->t_step};
    return 0;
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
    struct tf_exp_ctx tc = {&b0, anchor, step};
    CHECK(area_points_checked_time_bkt(&tf_mono, &box, 1, t_a, t_b, total_n, collect_tf_row, &tc, NULL) ==
          AREA_POINTS_OK);
    CHECK(manifest_area_points_export(man3, &box, 1, t_a, t_b, total_n, collect_man_row, &b3, NULL) == AREA_POINTS_OK);
    CHECK_EQ_U64(b0.n, b3.n);
    CHECK(memcmp(r0, r3, b0.n * sizeof *r0) == 0);
    free(r0);
    free(r3);

    /* 5. Exact polygon count + histogram + globally ordered staged export parity */
    struct area_polygon poly;
    CHECK(area_parse_poly_msg("-74.03,40.70,-73.94,40.71,-73.93,40.79,-74.02,40.78", &poly, &why) == AREA_OK);
    struct area_poly_request preq_cnt = {.has_time = 1, .t0 = t_a, .t1 = t_b};
    struct area_poly_result pr0;
    struct manifest_poly_result pr3, pr1;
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
        int64_t ts0 = anchor + (int64_t)pr0.rows[i].bucket * (int64_t)step;
        CHECK(pr0.rows[i].x == pr3.rows[i].x && pr0.rows[i].y == pr3.rows[i].y && ts0 == pr3.rows[i].ts_sec);
        CHECK(pr0.rows[i].x == pr1.rows[i].x && pr0.rows[i].y == pr1.rows[i].y && ts0 == pr1.rows[i].ts_sec);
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
    struct manifest_poly_result pr_lim;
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

const struct check_case manifest_cases[] = {
    {"manifest_grid_slot_math_edge_cases",
     "overflow or negative floor-division bugs in gpt2_slot_epoch / gpt2_compute_epoch_slot across pre-1970, slot boundaries, or IMPORT_TIME_MIN/MAX (step 38)",
     manifest_grid_slot_math_edge_cases},
    {"manifest_filename_validation",
     "path traversal, symlink-escape, or invalid filename accepted by manifest_valid_filename (step 38)",
     manifest_filename_validation},
    {"manifest_three_way_parity",
     "tile/count/histogram/export/polygon drift between monolith .gpt2, multi-segment .gpsm, and merge --compact / merge -o .gpt2, shared polygon budget multiplication across K segments, drop/gc orphan bugs, or symlink acceptance (step 38)",
     manifest_three_way_parity},
    {"manifest_merge_edge_cases_and_verify",
     "raw-vs-quantized t_data_min underflow in merge, single-bucket/regrid merge validity, phase-mismatched default merge, or equal-code decreasing bucket order escaping verify (step 38)",
     manifest_merge_edge_cases_and_verify},
};
const size_t manifest_cases_count = sizeof manifest_cases / sizeof manifest_cases[0];
