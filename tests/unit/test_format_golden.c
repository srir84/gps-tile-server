/* Unit tests verifying all 57 golden conformance vectors in tests/golden/format/ against the
 * production C decoders (build_add_mode, tilefile_check, tilefile_verify_buf, tilefile_code,
 * gpt2_read_code, wm_access, counts_wire_decode; steps 32–33). */
#include "suites.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "countswire.h"
#include "gpt2.h"
#include "import.h"
#include "manifest.h"
#include "tilefile.h"
#include "verify.h"
#include "wm.h"

static unsigned char *read_golden(const char *name, size_t *len_out)
{
    char path[256];
    int n = snprintf(path, sizeof path, "tests/golden/format/%s", name);
    if (n <= 0 || (size_t)n >= sizeof path)
        return NULL;
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    unsigned char *buf = malloc(sz > 0 ? (size_t)sz : 1u);
    if (buf == NULL || (sz > 0 && fread(buf, 1u, (size_t)sz, f) != (size_t)sz)) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *len_out = (size_t)sz;
    return buf;
}

static size_t count_manifest_cases(void)
{
    size_t len = 0u;
    unsigned char *raw = read_golden("manifest.json", &len);
    if (raw == NULL)
        return 0u;
    char *s = malloc(len + 1u);
    if (s == NULL) {
        free(raw);
        return 0u;
    }
    memcpy(s, raw, len);
    s[len] = '\0';
    free(raw);
    size_t n = 0u;
    const char *p = s;
    while ((p = strstr(p, "\"file\":")) != NULL) {
        n++;
        p += 7;
    }
    free(s);
    return n;
}

static void golden_pts_vectors_match_format_spec(void)
{
    static const uint64_t want_u3[3] = {
        UINT64_C(4054701282294634064),
        UINT64_C(7098031831747442485),
        UINT64_C(8720745763414686704),
    };
    static const uint64_t want_u40[5] = {
        UINT64_C(0),
        UINT64_C(409620766),
        UINT64_C(68719476737),
        UINT64_C(23736602032558151),
        UINT64_C(4914309074801131520),
    };
    static const struct {
        const char *file;
        int mode; /* 0 = auto, 2 = force timed */
        int ok;
        int is_timed;
        uint64_t count;
        const uint64_t *sorted_codes;
    } cases[] = {
        {"pts_untimed_empty.pts", 0, 1, 0, 0u, NULL},
        {"pts_untimed_3pts.pts", 0, 1, 0, 3u, want_u3},
        {"pts_untimed_40b_magic.pts", 0, 1, 0, 5u, want_u40},
        {"pts_untimed_bad_len.pts", 0, 0, 0, 0u, NULL},
        {"pts_timed_empty.pts", 0, 1, 1, 0u, NULL},
        {"pts_timed_3pts.pts", 0, 1, 1, 3u, want_u3},
        {"pts_bad_magic.pts", 2, 0, 1, 0u, NULL},
        {"pts_bad_version.pts", 2, 0, 1, 0u, NULL},
        {"pts_bad_crc.pts", 2, 0, 1, 0u, NULL},
        {"pts_bad_reserved.pts", 2, 0, 1, 0u, NULL},
        {"pts_truncated.pts", 2, 0, 1, 0u, NULL},
        {"pts_timed_bad_ts.pts", 2, 0, 1, 0u, NULL},
    };
    for (size_t i = 0u; i < sizeof cases / sizeof cases[0]; i++) {
        size_t len = 0u;
        unsigned char *buf = read_golden(cases[i].file, &len);
        CHECK(buf != NULL);
        FILE *in = tmpfile();
        FILE *runs = tmpfile();
        FILE *out = tmpfile();
        CHECK(in != NULL && runs != NULL && out != NULL);
        if (len > 0u)
            CHECK(fwrite(buf, 1u, len, in) == len);
        rewind(in);

        struct build *b = build_start(1024u, runs);
        CHECK(b != NULL);
        enum build_status st = build_add_mode(b, in, cases[i].mode);
        if (cases[i].ok) {
            CHECK(st == BUILD_OK);
            CHECK(build_is_timed(b) == cases[i].is_timed);
            struct build_header hdr;
            size_t runs_used = 0u;
            enum build_format fmt = cases[i].is_timed ? BUILD_FORMAT_V2 : BUILD_FORMAT_V1;
            CHECK(build_finish_format(b, out, fmt, 0u, &hdr, &runs_used) == BUILD_OK);
            CHECK_EQ_U64(cases[i].count, hdr.count);
            if (cases[i].sorted_codes != NULL) {
                CHECK(fseek(out, 0, SEEK_END) == 0);
                long olen = ftell(out);
                CHECK(olen > 0 && fseek(out, 0, SEEK_SET) == 0);
                unsigned char *obuf = malloc((size_t)olen);
                CHECK(obuf != NULL && fread(obuf, 1u, (size_t)olen, out) == (size_t)olen);
                struct tilefile tf;
                CHECK(tilefile_check(obuf, (size_t)olen, &tf) == TILEFILE_OK);
                if (fmt == BUILD_FORMAT_V1) {
                    for (uint64_t k = 0u; k < cases[i].count; k++)
                        CHECK_EQ_U64(cases[i].sorted_codes[k], tilefile_code(&tf, k));
                } else {
                    struct gpt2_cursor *cur = gpt2_cursor_new(tf.v2);
                    CHECK(cur != NULL);
                    for (uint64_t k = 0u; k < cases[i].count; k++) {
                        uint64_t got_c = 0u;
                        CHECK(gpt2_read_code(cur, k, &got_c) == 0);
                        CHECK_EQ_U64(cases[i].sorted_codes[k], got_c);
                    }
                    gpt2_cursor_free(cur);
                }
                tilefile_close(&tf);
                free(obuf);
            }
        } else {
            CHECK(st != BUILD_OK);
        }
        build_free(b);
        fclose(in);
        fclose(runs);
        fclose(out);
        free(buf);
    }
}

static void golden_gpt_v1_vectors_match_format_spec(void)
{
    static const uint64_t want_v1_4[4] = {
        UINT64_C(4054701282294634064),
        UINT64_C(4054701282294634064),
        UINT64_C(7098031831747442485),
        UINT64_C(8720745763414686704),
    };
    static const struct {
        const char *file;
        int ok;
        uint64_t count;
        const uint64_t *codes;
    } cases[] = {
        {"gpt_v1_empty.gpt", 1, 0u, NULL},
        {"gpt_v1_4pts.gpt", 1, 4u, want_v1_4},
        {"gpt_bad_magic.gpt", 0, 0u, NULL},
        {"gpt_bad_version.gpt", 0, 0u, NULL},
        {"gpt_bad_stats.gpt", 0, 0u, NULL},
        {"gpt_unsorted.gpt", 0, 0u, NULL},
    };
    for (size_t i = 0u; i < sizeof cases / sizeof cases[0]; i++) {
        size_t len = 0u;
        unsigned char *buf = read_golden(cases[i].file, &len);
        CHECK(buf != NULL);
        struct verify_result vr;
        enum verify_status vst = tilefile_verify_buf(buf, len, &vr);
        if (cases[i].ok) {
            CHECK(vst == VERIFY_OK);
            CHECK(vr.format == 1);
            CHECK_EQ_U64(cases[i].count, vr.count);
            struct tilefile tf;
            CHECK(tilefile_check(buf, len, &tf) == TILEFILE_OK);
            CHECK_EQ_U64(cases[i].count, tf.header.count);
            if (cases[i].codes != NULL) {
                for (uint64_t k = 0u; k < cases[i].count; k++)
                    CHECK_EQ_U64(cases[i].codes[k], tilefile_code(&tf, k));
            }
            tilefile_close(&tf);
        } else {
            CHECK(vst != VERIFY_OK);
        }
        free(buf);
    }
}

static void golden_gpt2_vectors_match_format_spec(void)
{
    static const uint64_t want_wm_codes[10] = {
        UINT64_C(4054680677163740249), UINT64_C(4054680817587463152), UINT64_C(4054681113920287648),
        UINT64_C(4054681703643102217), UINT64_C(4054682034302118169), UINT64_C(4054682140231885488),
        UINT64_C(4054704258809244357), UINT64_C(4054704555144163285), UINT64_C(4054705444140531589),
        UINT64_C(4054752640813690517),
    };
    static const uint16_t want_wm_buckets[10] = {2u, 1u, 4u, 5u, 8u, 7u, 0u, 3u, 6u, 0u};
    static const uint64_t want_65_first = UINT64_C(4054680462650770909);
    static const uint64_t want_65_last = UINT64_C(4054771360286248760);
    static const uint64_t want_pyr_const = UINT64_C(8720745763414686704);

    static const struct {
        const char *file;
        int ok;
        uint64_t count;
        uint64_t pidx_count;
        int has_time;
        const char *err_section; /* expected verify_result.section on negative cases */
    } cases[] = {
        {"gpt2_empty.gpt2", 1, 0u, 0u, 0, NULL},
        {"gpt2_untimed_65pts.gpt2", 1, 65u, 0u, 0, NULL},
        {"gpt2_timed_wm.gpt2", 1, 10u, 0u, 1, NULL},
        {"gpt2_pyr_131072.gpt2", 1, 131072u, 25u, 0, NULL},
        {"gpt2_bad_magic.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_bad_version.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_unknown_flag.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_bad_reserved.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_bad_hdr_crc.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_bad_dir_crc.gpt2", 0, 0u, 0u, 0, "directory"},
        {"gpt2_bad_sb_crc.gpt2", 0, 0u, 0u, 0, "superblock"},
        {"gpt2_bad_for64_pad.gpt2", 0, 0u, 0u, 0, "superblock"},
        {"gpt2_bad_for64_bw.gpt2", 0, 0u, 0u, 0, "superblock"},
        {"gpt2_bad_pidx_crc.gpt2", 0, 0u, 0u, 0, "pyramid_index"},
        {"gpt2_pyr_bad_leb128.gpt2", 0, 0u, 0u, 0, "pyramid_blob"},
        {"gpt2_pyr_adj_zrun.gpt2", 0, 0u, 0u, 0, "pyramid_blob"},
        {"gpt2_pyr_overlap.gpt2", 0, 0u, 0u, 0, "pyramid_blob"},
        {"gpt2_pyr_missing_tile.gpt2", 0, 0u, 0u, 0, "pyramid_index"},
        {"gpt2_bad_wm_crc.gpt2", 0, 0u, 0u, 0, "wm_chunk"},
        {"gpt2_bad_wm_pad.gpt2", 0, 0u, 0u, 0, "padding"},
        {"gpt2_bad_wm_bits.gpt2", 0, 0u, 0u, 0, "wm_header"},
        {"gpt2_bad_wm_endpoint.gpt2", 0, 0u, 0u, 0, "wm_header"},
        {"gpt2_bad_wm_prefix.gpt2", 0, 0u, 0u, 0, "wm_chunk"},
        {"gpt2_epoch_slot_ok.gpt2", 1, 10u, 0u, 1, NULL},
        {"gpt2_unknown_flag_bit2.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_epoch_bad_anchor.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_epoch_bad_min_bkt.gpt2", 0, 0u, 0u, 0, "wm_header"},
    };
    /* Total vectors across all 5 suites (12 + 6 + 27 + 16 + 25 = 86) MUST match manifest.json exactly. */
    CHECK_EQ_U64(86u, (uint64_t)count_manifest_cases());

    for (size_t i = 0u; i < sizeof cases / sizeof cases[0]; i++) {
        size_t len = 0u;
        unsigned char *buf = read_golden(cases[i].file, &len);
        CHECK(buf != NULL);
        struct verify_result vr;
        enum verify_status vst = tilefile_verify_buf(buf, len, &vr);
        if (cases[i].ok) {
            CHECK(vst == VERIFY_OK);
            CHECK(vr.format == 2);
            CHECK_EQ_U64(cases[i].count, vr.count);
            CHECK_EQ_U64(cases[i].pidx_count, vr.pyramid_tiles);
            CHECK(vr.has_time == cases[i].has_time);
            struct tilefile tf;
            CHECK(tilefile_check(buf, len, &tf) == TILEFILE_OK);
            CHECK_EQ_U64(cases[i].count, tf.header.count);
            if (cases[i].count > 0u) {
                struct gpt2_cursor *cur = gpt2_cursor_new(tf.v2);
                CHECK(cur != NULL);
                if (strcmp(cases[i].file, "gpt2_untimed_65pts.gpt2") == 0) {
                    uint64_t c0 = 0u, c64 = 0u;
                    CHECK(gpt2_read_code(cur, 0u, &c0) == 0 && c0 == want_65_first);
                    CHECK(gpt2_read_code(cur, 64u, &c64) == 0 && c64 == want_65_last);
                } else if (strcmp(cases[i].file, "gpt2_timed_wm.gpt2") == 0) {
                    for (uint64_t p = 0u; p < 10u; p++) {
                        uint64_t c = 0u;
                        CHECK(gpt2_read_code(cur, p, &c) == 0);
                        CHECK_EQ_U64(want_wm_codes[p], c);
                    }
                    const struct wm_index *wm = gpt2_wm(tf.v2);
                    CHECK(wm != NULL);
                    struct wm_cursor *wc = wm_cursor_new(wm);
                    CHECK(wc != NULL);
                    for (uint64_t p = 0u; p < 10u; p++) {
                        uint16_t b = 0u;
                        CHECK(wm_access(wc, p, &b) == 0);
                        CHECK_EQ_U64(want_wm_buckets[p], b);
                    }
                    wm_cursor_free(wc);
                } else if (strcmp(cases[i].file, "gpt2_pyr_131072.gpt2") == 0) {
                    uint64_t c0 = 0u, cm = 0u, cl = 0u;
                    CHECK(gpt2_read_code(cur, 0u, &c0) == 0 && c0 == want_pyr_const);
                    CHECK(gpt2_read_code(cur, 65536u, &cm) == 0 && cm == want_pyr_const);
                    CHECK(gpt2_read_code(cur, 131071u, &cl) == 0 && cl == want_pyr_const);
                }
                gpt2_cursor_free(cur);
            }
            tilefile_close(&tf);
        } else {
            CHECK(vst != VERIFY_OK);
            CHECK(cases[i].err_section != NULL && strcmp(vr.section, cases[i].err_section) == 0);
        }
        free(buf);
    }
}

static unsigned golden_compact8(uint32_t c)
{
    c &= 0x5555u;
    c = (c | (c >> 1)) & 0x3333u;
    c = (c | (c >> 2)) & 0x0F0Fu;
    c = (c | (c >> 4)) & 0x00FFu;
    return (unsigned)c;
}

static void golden_counts_vectors_match_format_spec(void)
{
    static const struct {
        const char *file;
        int ok;
        uint8_t codec;
        uint8_t z;
        uint32_t x;
        uint32_t y;
        uint8_t flags;
        int64_t t0;
        int64_t t1;
        uint64_t points;
        uint64_t max_cell;
    } cases[] = {
        {"counts_c1_empty.counts", 1, 0u, 0u, 0u, 0u, 0u, 0, 0, 0u, 0u},
        {"counts_c2_cell0.counts", 1, 0u, 4u, 3u, 5u, 0u, 0, 0, 1u, 1u},
        {"counts_c3_cell65535.counts", 1, 0u, 4u, 15u, 15u, 0u, 0, 0, 1u, 1u},
        {"counts_c4_2p62.counts", 1, 0u, 0u, 0u, 0u, 0u, 0, 0, UINT64_C(1) << 62, UINT64_C(1) << 62},
        {"counts_c5_checkerboard_zlib.counts", 1, 1u, 8u, 100u, 120u, 0u, 0, 0, 2080u, 64u},
        {"counts_c6_timed.counts", 1, 1u, 12u, 1205u, 1539u, 1u, INT64_C(-2208574800), INT64_C(1704067200), 2080u, 64u},
        {"counts_n1_adj_zrun.counts", 0, 0u, 0u, 0u, 0u, 0u, 0, 0, 0u, 0u},
        {"counts_n2_zero_tok.counts", 0, 0u, 0u, 0u, 0u, 0u, 0, 0, 0u, 0u},
        {"counts_n3_short_cells.counts", 0, 0u, 0u, 0u, 0u, 0u, 0, 0, 0u, 0u},
        {"counts_n4_overlong_leb.counts", 0, 0u, 0u, 0u, 0u, 0u, 0, 0, 0u, 0u},
        {"counts_n5_bad_raw_crc.counts", 0, 0u, 0u, 0u, 0u, 0u, 0, 0, 0u, 0u},
        {"counts_n6_bad_hdr_crc.counts", 0, 0u, 0u, 0u, 0u, 0u, 0, 0, 0u, 0u},
        {"counts_n7_bad_inflate_len.counts", 0, 0u, 0u, 0u, 0u, 0u, 0, 0, 0u, 0u},
        {"counts_n8_trailing_bytes.counts", 0, 0u, 0u, 0u, 0u, 0u, 0, 0, 0u, 0u},
        {"counts_n9_bad_reserved.counts", 0, 0u, 0u, 0u, 0u, 0u, 0, 0, 0u, 0u},
        {"counts_n10_wrong_codec.counts", 0, 0u, 0u, 0u, 0u, 0u, 0, 0, 0u, 0u},
    };
    uint64_t *grid = malloc(COUNTSWIRE_PIXELS * sizeof *grid);
    uint64_t *grid2 = malloc(COUNTSWIRE_PIXELS * sizeof *grid2);
    CHECK(grid != NULL && grid2 != NULL);
    for (size_t i = 0u; i < sizeof cases / sizeof cases[0]; i++) {
        size_t len = 0u;
        unsigned char *buf = read_golden(cases[i].file, &len);
        CHECK(buf != NULL);
        struct countswire_header hdr;
        memset(&hdr, 0, sizeof hdr);
        int rc = counts_wire_decode(buf, len, &hdr, grid);
        if (cases[i].ok) {
            CHECK(rc == 0);
            CHECK(hdr.codec == cases[i].codec);
            CHECK(hdr.z == cases[i].z);
            CHECK(hdr.x == cases[i].x);
            CHECK(hdr.y == cases[i].y);
            CHECK(hdr.flags == cases[i].flags);
            CHECK(hdr.t0 == cases[i].t0);
            CHECK(hdr.t1 == cases[i].t1);
            CHECK_EQ_U64(cases[i].points, hdr.points);
            CHECK_EQ_U64(cases[i].max_cell, hdr.max_cell);
            if (strcmp(cases[i].file, "counts_c2_cell0.counts") == 0)
                CHECK_EQ_U64(1u, grid[0]);
            else if (strcmp(cases[i].file, "counts_c3_cell65535.counts") == 0)
                CHECK_EQ_U64(1u, grid[255u * 256u + 255u]);
            else if (strcmp(cases[i].file, "counts_c4_2p62.counts") == 0)
                CHECK_EQ_U64(UINT64_C(1) << 62, grid[0]);
            else if (strcmp(cases[i].file, "counts_c5_checkerboard_zlib.counts") == 0 ||
                     strcmp(cases[i].file, "counts_c6_timed.counts") == 0) {
                /* Independently verify exact Morton -> (px, py) placement for all 65,536 cells. */
                for (uint32_t mc = 0u; mc < COUNTSWIRE_PIXELS; mc++) {
                    unsigned px = golden_compact8(mc);
                    unsigned py = golden_compact8(mc >> 1);
                    uint64_t want = (mc < 128u && (mc & 1u) == 0u) ? (uint64_t)(mc / 2u + 1u) : 0u;
                    CHECK_EQ_U64(want, grid[(size_t)py * 256u + (size_t)px]);
                }
            }
            /* Re-encode through C counts_wire_encode(): codec=0 must be byte-identical; codec=1 grid-identical. */
            unsigned char *re = NULL;
            size_t re_len = 0u;
            CHECK(counts_wire_encode(grid, hdr.z, hdr.x, hdr.y, (hdr.flags & 1u) != 0u, hdr.t0, hdr.t1, &re,
                                     &re_len) == 0);
            if (hdr.codec == 0u) {
                CHECK(re_len == len && memcmp(re, buf, len) == 0);
            } else {
                struct countswire_header hdr2;
                CHECK(counts_wire_decode(re, re_len, &hdr2, grid2) == 0);
                CHECK(hdr2.raw_len == hdr.raw_len && hdr2.raw_crc32 == hdr.raw_crc32);
                CHECK(memcmp(grid, grid2, COUNTSWIRE_PIXELS * sizeof *grid) == 0);
            }
            free(re);
        } else {
            CHECK(rc == -1);
        }
        free(buf);
    }
    free(grid);
    free(grid2);
}

static void golden_manifest_vectors_match_format_spec(void)
{
    static const struct {
        const char *file;
        int ok;
        uint64_t generation;
        uint32_t seg_count;
        uint64_t count;
    } cases[] = {
        {"manifest_1seg.gpsm", 1, 1u, 1u, 10u},
        {"manifest_2seg_multislot.gpsm", 1, 2u, 2u, 18u},
        {"manifest_n01_short.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n02_bad_magic.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n03_bad_version.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n04_bad_hdr_size.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n05_bad_hdr_crc.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n06_unknown_flags.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n07_bad_reserved.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n08_gen_zero.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n09_seg_zero.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n10_seg_65.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n11_bad_entry_size.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n12_len_mismatch.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n13_bad_entries_crc.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n14_grid_step_zero.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n15_total_pts_zero.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n16_bad_time_span.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n17_bad_stats.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n18_bad_slot_epoch.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n19_misaligned_q.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n20_overlap.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n21_unsafe_filename.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n22_dup_filename.gpsm", 0, 0u, 0u, 0u},
        {"manifest_n23_fn_pad_nonzero.gpsm", 0, 0u, 0u, 0u},
    };
    for (size_t i = 0u; i < sizeof cases / sizeof cases[0]; i++) {
        size_t len = 0u;
        unsigned char *buf = read_golden(cases[i].file, &len);
        CHECK(buf != NULL);
        struct manifest_wire w;
        char err[128];
        int rc = manifest_parse_buf(buf, len, &w, err, sizeof err);
        if (cases[i].ok) {
            CHECK(rc == 0);
            CHECK_EQ_U64(cases[i].generation, w.generation);
            CHECK_EQ_U64(cases[i].seg_count, w.seg_count);
            CHECK_EQ_U64(cases[i].count, w.header.count);
            unsigned char re[MANIFEST_MAX_FILE_SIZE];
            size_t re_len = 0u;
            manifest_encode_wire(&w, re, &re_len);
            CHECK(re_len == len && memcmp(re, buf, len) == 0);
        } else {
            CHECK(rc != 0);
        }
        free(buf);
    }
}

const struct check_case format_golden_cases[] = {
    {"golden_pts_vectors_match_format_spec",
     "production C .pts reader (build_add_mode) disagreeing with docs/FORMAT.md golden vectors on untimed/timed auto-detect, bad magic/version/CRC/reserved/ts, or decoded codes (step 32)",
     golden_pts_vectors_match_format_spec},
    {"golden_gpt_v1_vectors_match_format_spec",
     "C v1 .gpt verifier accepting bad magic/version/stats/unsorted files or returning wrong decoded codes on golden .gpt fixtures (step 32)",
     golden_gpt_v1_vectors_match_format_spec},
    {"golden_gpt2_vectors_match_format_spec",
     "C v2 .gpt2 verifier accepting invalid headers, epoch-slot fields, directory/superblock/FOR-64/pyramid/WM defects, or returning wrong decoded codes/WM buckets on all 86 golden fixtures (steps 32, 38)",
     golden_gpt2_vectors_match_format_spec},
    {"golden_counts_vectors_match_format_spec",
     "C GPSCNT1 .counts encoder/decoder disagreeing with docs/FORMAT.md golden vectors C1-C6 or accepting N1-N10 corruptions (step 33)",
     golden_counts_vectors_match_format_spec},
    {"golden_manifest_vectors_match_format_spec",
     "C GPSMAN1 .gpsm wire parser/encoder disagreeing with docs/FORMAT.md golden vectors or accepting any of the 23 negative manifest corruptions (step 38)",
     golden_manifest_vectors_match_format_spec},
};
const size_t format_golden_cases_count = sizeof format_golden_cases / sizeof format_golden_cases[0];
