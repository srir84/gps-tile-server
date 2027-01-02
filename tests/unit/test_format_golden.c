/* Unit tests verifying all golden conformance vectors in tests/golden/format/ against the
 * production C decoders (build_add_mode, tilefile_check, tilefile_verify_buf, tilefile_code,
 * gpt2_read_code, wm_access, counts_wire_decode; steps 32–33; ztable_open and zonal_answer, step 48). */
#include "suites.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#include <unistd.h>

#include "build.h"
#include "columns.h"
#include "countswire.h"
#include "gpt2.h"
#include "import.h"
#include "manifest.h"
#include "measure.h"
#include "pts.h"
#include "tilefile.h"
#include "tracks.h"
#include "values.h"
#include "verify.h"
#include "wm.h"
#include "zones.h"
#include "ztable.h"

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

/* manifest.json, with a 0 at its end, or NULL. */
static char *read_list(void)
{
    size_t len = 0u;
    unsigned char *raw = read_golden("manifest.json", &len);
    char *s = raw != NULL ? realloc(raw, len + 1u) : NULL;
    if (s == NULL)
        free(raw);
    else
        s[len] = '\0';
    return s;
}

static size_t count_manifest_cases(void)
{
    char *s = read_list();
    if (s == NULL)
        return 0u;
    size_t n = 0u;
    const char *p = s;
    while ((p = strstr(p, "\n      \"kind\": \"")) != NULL) { /* a file's, not a column's in it */
        p += 16;
        /* The browser reader alone reads the first (tests/e2e/test_remote.py). golden_zones_and_tables_... finds the others itself. */
        n += strncmp(p, "sidecar\"", 8) != 0 && strncmp(p, "zone", 4) != 0;
    }
    free(s);
    return n;
}

/* The number in the field `key` of the file's entry in manifest.json; 0 if it has none. */
static uint64_t number_of(const char *file, const char *key)
{
    char *s = read_list();
    const char *at = s != NULL ? strstr(s, file) : NULL, *end = at != NULL ? strstr(at, "\n    }") : NULL;
    at = at != NULL ? strstr(at, key) : NULL;
    const uint64_t v = at != NULL && end != NULL && at < end ? strtoull(at + strlen(key) + 2u, NULL, 10) : 0u; /* behind `": ` */
    free(s);
    return v;
}

/* The text of the field `key` in the entry of manifest.json that begins at `from`, or "" if it has none. */
static const char *text_of(const char *from, const char *key, char out[160])
{
    char field[40];
    snprintf(field, sizeof field, "\"%s\": \"", key);
    const char *const end = strstr(from, "\n    }"), *const at = strstr(from, field);
    out[0] = '\0';
    if (end != NULL && at != NULL && at < end)
        snprintf(out, 160u, "%.*s", (int)strcspn(at + strlen(field), "\""), at + strlen(field));
    return out;
}

/* Builds a .gpt2 from a .pts whose points have values, as gpstiles build does. Returns 0, or -1 if the file is refused. */
static int build_with_values(FILE *in, uint64_t size, FILE *out)
{
    const struct build_finish_opts opts = {.format = BUILD_FORMAT_V2, .time_step = 60u};
    unsigned char raw[PTS_HEAD];
    struct pts_head h;
    struct columns its, all;
    struct columns_map map = {{0}};
    size_t wrong = 0u, used = 0u;
    struct build_header made;
    if (fread(raw, 1u, sizeof raw, in) != sizeof raw || !pts_has_values(raw, sizeof raw) || pts_decode_head(raw, size, &h) != 0 || pts_read_columns(fileno(in), &h, &its) != 0)
        return -1;
    rewind(in);
    const struct columns *const each = &its;
    FILE *const runs = tmpfile();
    struct build *const b = runs != NULL ? build_start(1024u, runs) : NULL;
    const int rc = b != NULL && columns_join(&each, 1u, &all, &map, &wrong) == 0 && build_set_values(b, &all, h.first, h.last, &opts) == BUILD_OK &&
                           build_add_values(b, in, size, &its, &map) == BUILD_OK && build_finish_opts(b, out, &opts, &made, &used) == BUILD_OK && made.count == h.points
                       ? 0
                       : -1;
    build_free(b);
    columns_map_free(&map);
    columns_free(&all);
    columns_free(&its);
    fclose(runs);
    return rc;
}

/* The numbers of all points' values, by place: their CRC-32, each as 4 bytes. Returns 0, or -1. */
static int crc_of_values(const struct tilefile *tf, uint32_t *crc)
{
    static uint64_t got[4096];
    const struct values *const vs = gpt2_values(tf->v2);
    struct gpt2_cursor *const c = gpt2_cursor_new(tf->v2);
    struct values_ask q = {.c = c};
    int rc = c != NULL && vs != NULL ? 0 : -1;
    *crc = 0u;
    for (uint64_t p = 0u, n; rc == 0 && p < tf->header.count; p += n) {
        n = tf->header.count - p < 1000u ? tf->header.count - p : 1000u;
        rc = values_read(&q, (1u << vs->columns.n) - 1u, p, (size_t)n, got);
        for (uint64_t i = 0u; rc == 0 && i < n * vs->columns.n; i++) {
            const uint32_t x = column_number(&vs->columns.c[i % vs->columns.n], got[i / vs->columns.n]);
            const unsigned char four[4] = {(unsigned char)x, (unsigned char)(x >> 8), (unsigned char)(x >> 16), (unsigned char)(x >> 24)};
            *crc = (uint32_t)crc32(*crc, four, 4u);
        }
    }
    values_done(&q);
    gpt2_cursor_free(c);
    return rc;
}

/* Whether the last point's numbers can be read, in the order of time if the file has it. */
static int last_point_reads(const struct tilefile *tf)
{
    const struct values *const vs = gpt2_values(tf->v2);
    struct gpt2_cursor *const c = gpt2_cursor_new(tf->v2);
    struct values_ask q = {.c = c, .order = vs->blocks[1] != 0u};
    uint64_t got = 0u;
    const int rc = c != NULL ? values_read(&q, (1u << vs->columns.n) - 1u, tf->header.count - 1u, 1u, &got) : -1;
    values_done(&q);
    gpt2_cursor_free(c);
    return rc == 0;
}

static void golden_values_match_format_spec(void)
{
    /* Wrong files that a reader doesn't know as such, because all that it uses can be so. In every other one it finds the mistake. */
    static const char *const for_verify[] = {"crc_of_all", "page_with_a_block_more", "another_none", "another_sum", "another_most", "gap_before_the_blocks", "a_page_too_many",
                                             "a_byte_behind_the_blocks", "bases_padding", "bits_behind_the_last_point", "out_of_order", "others_by_time"};
    /* What the reference reader says of a file that must not even be opened. Everything else is found when its bytes are used, or by verify alone. */
    static const char *const at_once[] = {"head of the list", "wrong name", "can't be what", "too long, or empty", "don't fill their room", "behind the last name", "out of order",
                                          "isn't UTF-8", "control character", "more than 64 bits", "sum of all points", "chunk 0 CRC-32", "no room for the pages", "without times"};
    char *const list = read_list(), file[160], reason[160], expect[160];
    unsigned right = 0u, wrong = 0u, closed = 0u, pts = 0u, wrong_pts = 0u;
    CHECK(list != NULL);
    for (const char *at = list; (at = strstr(at, "\"name\": \"")) != NULL; at++) {
        const int from_pts = strncmp(text_of(at, "file", file), "pts_values_", 11u) == 0;
        if (!from_pts && strncmp(file, "gpt2_values_", 12u) != 0)
            continue;
        size_t len = 0u;
        unsigned char *const buf = read_golden(file, &len);
        CHECK(buf != NULL);
        const int ok = strcmp(text_of(at, "expect", expect), "ok") == 0;
        text_of(at, "error_match", reason);
        if (from_pts) {
            FILE *const in = tmpfile(), *const out = tmpfile();
            CHECK(in != NULL && out != NULL && fwrite(buf, 1u, len, in) == len && fflush(in) == 0);
            rewind(in);
            const int rc = build_with_values(in, len, out);
            if (rc != (ok ? 0 : -1))
                fprintf(stderr, "%s: %d\n", file, rc);
            CHECK(rc == (ok ? 0 : -1));
            if (ok) { /* the same points as in the .gpt2 of that name, or none */
                char other[160];
                size_t want = 0u;
                snprintf(other, sizeof other, "gpt2_%.*s.gpt2", (int)(strlen(file) - 8u), file + 4);
                unsigned char *const made = strstr(file, "empty") == NULL ? read_golden(other, &want) : NULL;
                CHECK(made != NULL || strstr(file, "empty") != NULL);
                rewind(out);
                for (size_t i = 0u; i < want; i++)
                    CHECK(getc(out) == made[i]);
                CHECK(made == NULL || getc(out) == EOF);
                free(made);
            }
            fclose(in);
            fclose(out);
            pts += ok != 0;
            wrong_pts += !ok;
            free(buf);
            continue;
        }
        struct verify_result r;
        struct tilefile tf;
        const enum verify_status st = tilefile_verify_buf(buf, len, &r);
        const enum tilefile_status opened = tilefile_check(buf, len, &tf);
        int early = 0;
        for (size_t i = 0u; i < sizeof at_once / sizeof *at_once; i++)
            early |= strstr(reason, at_once[i]) != NULL && strstr(reason, "points 0 and 1") == NULL;
        if (st != (ok ? VERIFY_OK : VERIFY_CORRUPT) || (opened == TILEFILE_OK) != !early)
            fprintf(stderr, "%s: verify %d (%s: %s), opened %d\n", file, (int)st, r.section, r.message, (int)opened);
        CHECK(st == (ok ? VERIFY_OK : VERIFY_CORRUPT));
        CHECK((opened == TILEFILE_OK) == !early && opened != TILEFILE_NO_MEMORY && opened != TILEFILE_OPEN_ERROR);
        if (ok) {
            uint32_t crc = 0u;
            CHECK(r.columns == gpt2_values(tf.v2)->columns.n && r.columns >= 1u && crc_of_values(&tf, &crc) == 0);
            CHECK_EQ_U64(number_of(file, "values_crc32"), crc);
        } else {
            CHECK(strcmp(r.section, strstr(reason, "without times") != NULL ? "header" : strstr(reason, "than by place") != NULL ? "time_order" : "values") == 0);
        }
        if (!ok && opened == TILEFILE_OK) {
            const char *const name = file + strlen("gpt2_values_");
            const int of_page = strncmp(name, "page_", 5u) == 0;
            uint32_t crc = 0u;
            size_t k = 0u;
            while (k < sizeof for_verify / sizeof *for_verify && strncmp(name, for_verify[k], strcspn(name, ".")) != 0)
                k++;
            const int reads = of_page ? last_point_reads(&tf) : crc_of_values(&tf, &crc) == 0;
            if (reads != (k < sizeof for_verify / sizeof *for_verify))
                fprintf(stderr, "%s: %s\n", file, reads ? "read" : "not read");
            CHECK(reads == (k < sizeof for_verify / sizeof *for_verify));
            if (strncmp(name, "a_number_beyond", 15u) == 0) { /* nor does it say what the numbers add up to: of all points, by name of a minute, and in tiles of a few points each */
                struct measured all;
                char why[256] = "";
                for (uint64_t every = 60u; every <= 3600u; every *= 60u) {
                    const struct area_box box = {.x1 = UINT32_MAX, .y1 = UINT32_MAX};
                    const struct measure ask = {.box = &box, .of = "wide", .every = every};
                    CHECK(measure(&tf, NULL, &ask, &all, why, sizeof why) == AREA_DATA_ERROR);
                }
            }
        }
        right += ok != 0;
        wrong += !ok;
        closed += early != 0;
        if (opened == TILEFILE_OK)
            tilefile_close(&tf);
        free(buf);
    }
    free(list);
    CHECK_EQ_U64(7u, right);
    CHECK_EQ_U64(69u, wrong);
    CHECK_EQ_U64(38u, closed);
    CHECK_EQ_U64(2u, pts);
    CHECK_EQ_U64(12u, wrong_pts);
}

/* Where each name's points begin among the tracks, and where the last name's end: their CRC-32, each as 8 bytes. Returns 0, or -1. */
static int crc_of_begins(const struct tilefile *tf, char name[COLUMN_NAME + 1u], uint32_t *crc)
{
    uint64_t begin[TRACKS_BEGINS + 1u];
    const struct column *who = NULL;
    struct gpt2_cursor *const c = gpt2_cursor_new(tf->v2);
    int rc = c != NULL && gpt2_tracks(tf->v2, &who) != NULL ? 0 : -1;
    *crc = 0u;
    if (rc == 0)
        snprintf(name, COLUMN_NAME + 1u, "%s", who->name);
    for (uint32_t n = 0u; rc == 0 && n <= who->names + 1u; n++) {
        const uint32_t k = n <= who->names ? n / TRACKS_BEGINS : who->names / TRACKS_BEGINS, i = n - k * TRACKS_BEGINS;
        unsigned char eight[8];
        rc = gpt2_track_begins(c, k, begin);
        for (unsigned b = 0u; b < 8u; b++)
            eight[b] = (unsigned char)(begin[i] >> 8u * b);
        *crc = (uint32_t)crc32(*crc, eight, 8u);
    }
    gpt2_cursor_free(c);
    return rc;
}

static int count_row(const struct area_row *row, void *ctx)
{
    *(uint64_t *)ctx += row != NULL;
    return 0;
}

/* Whether all that the tracks say can be read: where each name's points begin, and every point with its values, name by name. 1: and these are as many as there are; -1: others. */
static int tracks_read(const struct tilefile *tf)
{
    char name[COLUMN_NAME + 1u], why[256];
    uint32_t crc = 0u;
    uint64_t seen = 0u, given = 0u;
    const struct measure all = {.zoom = 0u};
    const struct measure_list list = {.times = 1, .values = 1, .tracks = 1, .limit = UINT64_MAX, .row = count_row, .ctx = &seen};
    if (crc_of_begins(tf, name, &crc) != 0 || measure_rows(tf, NULL, &all, &list, &given, why, sizeof why) != AREA_OK)
        return 0;
    return given == tf->header.count && seen >= given ? 1 : -1;
}

static void golden_tracks_match_format_spec(void)
{
    /* Wrong files that a reader doesn't know as such; in every other one it finds the mistake. */
    static const char *const for_verify[] = {"crc_of_all", "a_point_of_another_name", "seconds_out_of_order", "places_out_of_order", "values_out_of_order",
                                             "another_second", "another_place", "another_value", "gap_before_the_blocks", "a_byte_behind_the_blocks"};
    /* What the reference reader says of a file that must not even be opened. */
    static const char *const at_once[] = {"without the points' seconds or values", "names no category", "chunk 0 CRC-32", "no room for the pages", "more than 2^32 - 2 seconds"};
    char *const list = read_list(), file[160], reason[160], expect[160], by[160], name[COLUMN_NAME + 1u];
    unsigned right = 0u, wrong = 0u, closed = 0u;
    CHECK(list != NULL);
    for (const char *at = list; (at = strstr(at, "\"name\": \"")) != NULL; at++) {
        if (strncmp(text_of(at, "file", file), "gpt2_tracks_", 12u) != 0)
            continue;
        size_t len = 0u;
        unsigned char *const buf = read_golden(file, &len);
        CHECK(buf != NULL);
        const int ok = strcmp(text_of(at, "expect", expect), "ok") == 0;
        text_of(at, "error_match", reason);
        struct verify_result r;
        struct tilefile tf;
        const enum verify_status st = tilefile_verify_buf(buf, len, &r);
        const enum tilefile_status opened = tilefile_check(buf, len, &tf);
        int early = 0;
        for (size_t i = 0u; i < sizeof at_once / sizeof *at_once; i++)
            early |= strstr(reason, at_once[i]) != NULL;
        if (st != (ok ? VERIFY_OK : VERIFY_CORRUPT) || (opened == TILEFILE_OK) != !early)
            fprintf(stderr, "%s: verify %d (%s: %s), opened %d\n", file, (int)st, r.section, r.message, (int)opened);
        CHECK(st == (ok ? VERIFY_OK : VERIFY_CORRUPT));
        CHECK((opened == TILEFILE_OK) == !early && opened != TILEFILE_NO_MEMORY && opened != TILEFILE_OPEN_ERROR);
        if (ok) {
            uint32_t crc = 0u;
            CHECK(r.has_tracks && r.has_seconds && crc_of_begins(&tf, name, &crc) == 0);
            CHECK(strcmp(name, text_of(at, "tracks", by)) == 0);
            CHECK_EQ_U64(number_of(file, "begins_crc32"), crc);
        } else {
            if (strcmp(r.section, strstr(reason, "without the points'") != NULL ? "header" : "tracks") != 0)
                fprintf(stderr, "%s: %s: %s\n", file, r.section, r.message);
            CHECK(strcmp(r.section, strstr(reason, "without the points'") != NULL ? "header" : "tracks") == 0);
        }
        if (opened == TILEFILE_OK) {
            const char *const which = file + strlen("gpt2_tracks_");
            size_t k = 0u;
            while (k < sizeof for_verify / sizeof *for_verify && (strncmp(which, for_verify[k], strlen(for_verify[k])) != 0 || which[strlen(for_verify[k])] != '.'))
                k++;
            const int all = tracks_read(&tf), reads = all != 0, can = ok || k < sizeof for_verify / sizeof *for_verify;
            if (reads != can || (ok && all != 1))
                fprintf(stderr, "%s: %s\n", file, all < 0 ? "other points" : reads ? "read" : "not read");
            CHECK(reads == can && (!ok || all == 1));
        }
        right += ok != 0;
        wrong += !ok;
        closed += early != 0;
        if (opened == TILEFILE_OK)
            tilefile_close(&tf);
        free(buf);
    }
    free(list);
    CHECK_EQ_U64(6u, right);
    CHECK_EQ_U64(35u, wrong);
    CHECK_EQ_U64(10u, closed);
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
        int ok; /* 2: it can be read, but verify doesn't know one of its sections */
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
        {"gpt2_bad_wm_last_step.gpt2", 0, 0u, 0u, 0, "wm_header"},
        {"gpt2_bad_wm_prefix.gpt2", 0, 0u, 0u, 0, "wm_chunk"},
        {"gpt2_epoch_slot_ok.gpt2", 1, 10u, 0u, 1, NULL},
        {"gpt2_unknown_flag_bit2.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_epoch_bad_anchor.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_epoch_bad_min_bkt.gpt2", 0, 0u, 0u, 0, "wm_header"},
        {"gpt2_local_base_ok.gpt2", 1, 10u, 0u, 1, NULL},
        {"gpt2_epoch_slot_from_start_ok.gpt2", 1, 10u, 0u, 1, NULL},
        {"gpt2_local_base_unknown_flag_bit5.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_local_base_without_slot.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_local_base_not_marked.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_local_base_is_slot_start.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_local_base_between_buckets.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_local_base_not_a_multiple.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_local_base_too_many_bits.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_local_base_past_the_slot.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_local_base_one_bit_too_early.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_times_out_of_order.gpt2", 0, 0u, 0u, 0, "wm_chunk"},
        {"gpt2_by_time_ok.gpt2", 1, 4206u, 0u, 1, NULL},
        {"gpt2_by_time_segment_ok.gpt2", 1, 4206u, 0u, 1, NULL},
        {"gpt2_section_unknown_ok.gpt2", 2, 4206u, 0u, 1, "header"},
        {"gpt2_section_untimed_ok.gpt2", 2, 65u, 0u, 0, "header"},
        {"gpt2_section_of_no_points_ok.gpt2", 2, 0u, 0u, 0, "header"},
        {"gpt2_section_none.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_section_not_marked.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_section_bad_name.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_section_after_an_unused_one.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_section_gap_in_the_list.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_section_twice.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_section_unknown_twice.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_section_reserved.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_section_not_right_behind.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_section_empty.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_section_past_the_end.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_section_wraps_around.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_section_untimed.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_section_bad_pad.gpt2", 0, 0u, 0u, 0, "padding"},
        {"gpt2_section_bad_pad_behind.gpt2", 0, 0u, 0u, 0, "padding"},
        {"gpt2_section_bad_pad_untimed.gpt2", 0, 0u, 0u, 0, "padding"},
        {"gpt2_section_bad_pad_of_no_points.gpt2", 0, 0u, 0u, 0, "padding"},
        {"gpt2_section_bad_tables.gpt2", 0, 0u, 0u, 0, "time_order"},
        {"gpt2_by_time_no_room_for_buckets.gpt2", 0, 0u, 0u, 0, "time_order"},
        {"gpt2_by_time_no_room_for_directory.gpt2", 0, 0u, 0u, 0, "time_order"},
        {"gpt2_by_time_ends_descend.gpt2", 0, 0u, 0u, 0, "time_order"},
        {"gpt2_by_time_a_point_less.gpt2", 0, 0u, 0u, 0, "time_order"},
        {"gpt2_by_time_gap_before_the_blocks.gpt2", 0, 0u, 0u, 0, "time_order"},
        {"gpt2_by_time_gap_behind_the_blocks.gpt2", 0, 0u, 0u, 0, "time_order"},
        {"gpt2_by_time_block_too_short.gpt2", 0, 0u, 0u, 0, "time_order"},
        {"gpt2_by_time_block_too_long.gpt2", 0, 0u, 0u, 0, "time_order"},
        {"gpt2_by_time_blocks_descend.gpt2", 0, 0u, 0u, 0, "time_order"},
        {"gpt2_by_time_bad_block_crc.gpt2", 0, 0u, 0u, 0, "time_order"},
        {"gpt2_by_time_bad_first_key.gpt2", 0, 0u, 0u, 0, "time_order"},
        {"gpt2_by_time_other_points.gpt2", 0, 0u, 0u, 0, "time_order"},
        {"gpt2_by_time_other_hour.gpt2", 0, 0u, 0u, 0, "time_order"},
        {"gpt2_seconds_ok.gpt2", 1, 4206u, 0u, 1, NULL},
        {"gpt2_seconds_segment_ok.gpt2", 1, 4206u, 0u, 1, NULL},
        {"gpt2_seconds_step_of_one_ok.gpt2", 1, 4206u, 0u, 1, NULL},
        {"gpt2_seconds_few_ok.gpt2", 1, 10u, 0u, 1, NULL},
        {"gpt2_seconds_no_section.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_seconds_not_marked.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_seconds_without_times.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_seconds_section_without_times.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_seconds_section_of_a_step_of_one.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_seconds_step_too_long.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_seconds_a_chunk_more.gpt2", 0, 0u, 0u, 0, "header"},
        {"gpt2_seconds_chunk_of_another_place.gpt2", 0, 0u, 0u, 0, "seconds"},
        {"gpt2_seconds_bad_crc_of_all.gpt2", 0, 0u, 0u, 0, "seconds"},
        {"gpt2_seconds_behind_the_last_point.gpt2", 0, 0u, 0u, 0, "seconds"},
        {"gpt2_seconds_behind_the_numbers.gpt2", 0, 0u, 0u, 0, "seconds"},
        {"gpt2_seconds_as_large_as_a_step.gpt2", 0, 0u, 0u, 0, "seconds"},
        {"gpt2_seconds_not_at_the_first.gpt2", 0, 0u, 0u, 0, "seconds"},
        {"gpt2_seconds_not_at_the_last.gpt2", 0, 0u, 0u, 0, "seconds"},
        {"gpt2_seconds_not_at_the_first_of_a_slot.gpt2", 0, 0u, 0u, 0, "seconds"},
        {"gpt2_seconds_out_of_order.gpt2", 0, 0u, 0u, 0, "seconds"},
        {"gpt2_two_chunks.gpt2", 1, 30000u, 0u, 1, NULL},
        {"gpt2_zone_points.gpt2", 1, 126u, 0u, 1, NULL},
        {"gpt2_segment_1.gpt2", 1, 10u, 0u, 1, NULL},
        {"gpt2_segment_2.gpt2", 1, 8u, 0u, 1, NULL},
        {"gpt2_segment_3.gpt2", 1, 5u, 0u, 1, NULL},
        {"gpt2_rollup_of_1_and_3.gpt2", 1, 15u, 0u, 0, NULL},
    };
    /* Total vectors across all 6 suites (12 + 6 + 102 + 40 + 56, and 131 with values and tracks = 347) MUST match manifest.json exactly. */
    CHECK_EQ_U64(347u, (uint64_t)count_manifest_cases());

    for (size_t i = 0u; i < sizeof cases / sizeof cases[0]; i++) {
        size_t len = 0u;
        unsigned char *buf = read_golden(cases[i].file, &len);
        CHECK(buf != NULL);
        struct verify_result vr;
        enum verify_status vst = tilefile_verify_buf(buf, len, &vr);
        if (cases[i].ok) {
            CHECK(vst == (cases[i].ok == 2 ? VERIFY_UNKNOWN : VERIFY_OK));
            if (cases[i].ok == 1) {
                CHECK(vr.format == 2);
                CHECK_EQ_U64(cases[i].count, vr.count);
                CHECK_EQ_U64(cases[i].pidx_count, vr.pyramid_tiles);
                CHECK(vr.has_time == cases[i].has_time);
                CHECK((vr.time_blocks != 0u) == (strstr(cases[i].file, "by_time") != NULL || strstr(cases[i].file, "seconds_segment") != NULL));
                CHECK(vr.has_seconds == (strstr(cases[i].file, "seconds") != NULL));
            }
            struct tilefile tf;
            CHECK(tilefile_check(buf, len, &tf) == TILEFILE_OK);
            if (strstr(cases[i].file, "seconds") != NULL) { /* all points' times, by place, are the generator's */
                const struct wm_time_filter all = {.hi = UINT32_MAX};
                static int64_t got[4096];
                uint32_t crc = 0u;
                struct wm_cursor *wc = wm_cursor_new(gpt2_wm(tf.v2));
                CHECK(wc != NULL);
                for (uint64_t p = 0u, n; p < cases[i].count; p += n) {
                    n = cases[i].count - p < 4096u ? cases[i].count - p : 4096u;
                    CHECK(wm_times(wc, p, p + n, &all, 1, got) == 0);
                    for (uint64_t k = 0u; k < n; k++) {
                        unsigned char b[8];
                        for (unsigned j = 0u; j < 8u; j++)
                            b[j] = (unsigned char)((uint64_t)got[k] >> (8u * j));
                        crc = (uint32_t)crc32(crc, b, sizeof b);
                    }
                }
                wm_cursor_free(wc);
                CHECK_EQ_U64(number_of(cases[i].file, "times_crc32"), crc);
            }
            CHECK_EQ_U64(cases[i].count, tf.header.count);
            CHECK((gpt2_time_order_bytes(tf.v2) != 0u) == (strstr(cases[i].file, "by_time") != NULL || strstr(cases[i].file, "unknown_ok") != NULL ||
                                                         strstr(cases[i].file, "seconds_segment") != NULL));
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
                } else if (strcmp(cases[i].file, "gpt2_seconds_few_ok.gpt2") == 0) {
                    /* The generator gave point p the second (7 p + 1) mod 60 of its minute, but the first and the last time are whole minutes. */
                    const struct wm_time_filter all = {.hi = UINT32_MAX};
                    int64_t got[10];
                    struct wm_cursor *wc = wm_cursor_new(gpt2_wm(tf.v2));
                    CHECK(wc != NULL && wm_times(wc, 0u, 10u, &all, 1, got) == 0);
                    for (unsigned p = 0u, begun = 0u; p < 10u; p++) {
                        const uint32_t minute = want_wm_buckets[p];
                        const int whole = minute == 8u || (minute == 0u && !begun);
                        begun |= minute == 0u;
                        CHECK(got[p] == 1700000000 + (int64_t)(minute * 60u + (whole ? 0u : (7u * p + 1u) % 60u)));
                    }
                    wm_cursor_free(wc);
                } else if (strstr(cases[i].file, "local_base_ok") != NULL || strstr(cases[i].file, "from_start_ok") != NULL) {
                    /* One set of points in two files: buckets 1001..1007 of the slot, counted from 1000 or from 0. */
                    static const uint16_t want[10] = {1003u, 1002u, 1005u, 1006u, 1002u, 1001u, 1001u, 1004u, 1007u, 1003u};
                    struct gpt2_epoch_slot es;
                    CHECK(tilefile_epoch_slot_info(&tf, &es) && es.t_epoch == 1700000000 && es.t_data_min_q == 1700000000 + 1001 * 60);
                    const struct wm_params *wp = wm_get_params(gpt2_wm(tf.v2));
                    int local = strstr(cases[i].file, "local") != NULL;
                    CHECK(wp->t_epoch == 1700000000 + (local ? 1000 * 60 : 0) && wp->wm_bits == (local ? 3u : 10u));
                    struct wm_cursor *wc = wm_cursor_new(gpt2_wm(tf.v2));
                    CHECK(wc != NULL);
                    uint32_t seen = 0u;
                    for (uint64_t p = 0u; p < 10u; p++) {
                        uint16_t b = 0u;
                        CHECK(wm_access(wc, p, &b) == 0);
                        CHECK_EQ_U64(want[p], (uint64_t)b + (local ? 1000u : 0u));
                        seen |= UINT32_C(1) << (want[p] - 1001u);
                    }
                    CHECK(seen == 0x7Fu);
                    wm_cursor_free(wc);
                } else if (strcmp(cases[i].file, "gpt2_two_chunks.gpt2") == 0) {
                    /* Point i is at place i % 8 of 8, in second i * 31 % 900: so these times are in both chunks of each level. */
                    uint64_t have = 0u, want = 0u;
                    for (uint64_t k = 0u; k < 30000u; k++)
                        want += k * 31u % 900u >= 240u && k * 31u % 900u < 540u;
                    struct wm_cursor *wc = wm_cursor_new(gpt2_wm(tf.v2));
                    CHECK(wc != NULL && wm_range_count(wc, 0u, 30000u, 4u, 8u, &have) == 0);
                    CHECK_EQ_U64(want, have);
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
            CHECK(vst == VERIFY_CORRUPT);
            CHECK(cases[i].err_section != NULL && strcmp(vr.section, cases[i].err_section) == 0);
            CHECK(strstr(cases[i].file, "ends_descend") == NULL || strstr(vr.message, "up to bucket 5 are fewer") != NULL);
            struct tilefile tf;
            /* Not only verify: no command or server may open it. What is wrong in a block shows when that is read. */
            const int block = strstr(cases[i].file, "bad_block_crc") != NULL || strstr(cases[i].file, "first_key") != NULL ||
                              strstr(cases[i].file, "by_time_other") != NULL;
            if (strcmp(cases[i].err_section, "header") == 0 || (strcmp(cases[i].err_section, "time_order") == 0 && !block) ||
                strstr(cases[i].file, "section_bad_pad") != NULL) {
                const enum tilefile_status st = tilefile_check(buf, len, &tf);
                CHECK(st != TILEFILE_OK && st != TILEFILE_NO_MEMORY && st != TILEFILE_OPEN_ERROR); /* and not for another reason */
            }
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
        {"counts_n11_empty_zrun.counts", 0, 0u, 0u, 0u, 0u, 0u, 0, 0, 0u, 0u},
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

/* What tools/gen_golden_format.py puts into a cell of these tiles (in Morton order): how many points, and what their values add up to. */
static uint64_t golden_cell(size_t tile, uint32_t cell, uint64_t *sum)
{
    static const uint32_t cells[] = {2u, 65536u, 694u, 0u, 65536u, 30u, 31u}; /* the first one behind those with points */
    *sum = 0u;
    if (cell >= cells[tile] || (tile == 1u && cell != 65535u) || (tile == 2u && cell % 7u != 0u))
        return 0u;
    switch (tile) {
    case 0u: *sum = cell * 5u; return cell + 1u;
    case 1u: *sum = 3u * UINT64_C(4294967294); return 3u;
    case 2u: *sum = cell / 7u * 1000u; return cell / 7u % 5u + 1u;
    case 4u: *sum = (UINT64_C(1) << 62) + cell % 11u * 3u; return (UINT64_C(1) << 40) + cell % 7u;
    case 5u: *sum = cell == 0u ? 128u : cell - 1u; return 1u;
    default: *sum = cell; return 1u;
    }
}

static void golden_sums_in_tiles_match_format_spec(void)
{
    static const struct {
        const char *file;
        int ok;
        uint8_t codec, flags, decimals;
        int64_t t0, t1, base;
        uint32_t raw_len;
        uint64_t points, max_cell;
    } cases[] = {
        /* the order of golden_cell() */
        {"c7_sums", 1, 0u, 2u, 1u, 0, 0, -50, 7u, 3u, 2u},
        {"c8_sums_largest", 1, 0u, 3u, 9u, -5, 1704067200, -(INT64_C(1) << 62), 9u, 3u, 3u},
        {"c9_sums_zlib", 1, 1u, 2u, 0u, 0, 0, INT64_C(1) << 62, 484u, 300u, 5u},
        {"c10_sums_of_no_points", 1, 0u, 2u, 2u, 0, 0, 12345, 3u, 0u, 0u},
        {"c11_sums_everywhere", 1, 1u, 2u, 3u, 0, 0, -1, 983040u, (UINT64_C(1) << 56) + 196603u, (UINT64_C(1) << 40) + 6u},
        {"c12_sums_of_64_bytes", 1, 0u, 2u, 0u, 0, 0, 0, 64u, 30u, 1u},
        {"c13_sums_of_65_bytes", 1, 1u, 2u, 0u, 0, 0, 0, 65u, 31u, 1u},
        {.file = "n12_sum_missing"}, {.file = "n13_sum_more"}, {.file = "n14_sum_overlong"}, {.file = "n15_sum_too_large"}, {.file = "n16_sum_cut"},
        {.file = "n17_sums_decimals"}, {.file = "n18_sums_base"}, {.file = "n19_base_without_sums"}, {.file = "n20_sums_reserved"}, {.file = "n21_unknown_flag"},
        {.file = "n22_sums_times"}, {.file = "n23_sums_crc"}, {.file = "n24_sums_too_long"}, {.file = "n25_sums_endless_token"}, {.file = "n26_sums_not_packed"},
        {.file = "n27_sums_packed"},
    };
    uint64_t *const counts = malloc(COUNTSWIRE_PIXELS * 4u * sizeof *counts);
    CHECK(counts != NULL);
    uint64_t *const sums = counts + COUNTSWIRE_PIXELS, *const again = sums + COUNTSWIRE_PIXELS;
    for (size_t i = 0u; i < sizeof cases / sizeof cases[0]; i++) {
        char file[64];
        snprintf(file, sizeof file, "counts_%s.counts", cases[i].file);
        size_t len = 0u, size = 0u;
        unsigned char *const buf = read_golden(file, &len), *made = NULL;
        CHECK(buf != NULL);
        struct countswire_header h, h2;
        CHECK(counts_wire_decode_sums(buf, len, &h, counts, sums) == (cases[i].ok ? 0 : -1));
        if (cases[i].ok) {
            CHECK(h.z == 6u && h.x == 33u && h.y == 21u && h.codec == cases[i].codec && h.flags == cases[i].flags && h.t0 == cases[i].t0 && h.t1 == cases[i].t1);
            CHECK(h.base == cases[i].base && h.decimals == cases[i].decimals && h.points == cases[i].points && h.max_cell == cases[i].max_cell);
            CHECK_EQ_U64(cases[i].raw_len, h.raw_len);
            for (uint32_t cell = 0u; cell < COUNTSWIRE_PIXELS; cell++) {
                const size_t pixel = (size_t)golden_compact8(cell >> 1) * 256u + golden_compact8(cell);
                uint64_t sum;
                CHECK_EQ_U64(golden_cell(i, cell, &sum), counts[pixel]);
                CHECK_EQ_U64(sum, sums[pixel]);
            }
            const struct countswire_sums with = {sums, h.base, h.decimals};
            CHECK(counts_wire_encode_sums(counts, &with, h.z, h.x, h.y, (h.flags & 1u) != 0u, h.t0, h.t1, &made, &size) == 0);
            CHECK(h.codec != 0u || (size == len && memcmp(made, buf, len) == 0));
            CHECK(counts_wire_decode_sums(made, size, &h2, again, again + COUNTSWIRE_PIXELS) == 0 && h2.raw_len == h.raw_len && h2.raw_crc32 == h.raw_crc32);
            CHECK(memcmp(counts, again, COUNTSWIRE_PIXELS * 2u * sizeof *counts) == 0);
            free(made);
        }
        free(buf);
    }
    free(counts);
}

static void golden_manifest_vectors_match_format_spec(void)
{
    static const struct {
        const char *file;
        int ok;
        uint64_t generation;
        uint32_t seg_count;
        uint64_t count;
        uint64_t covers;
        int notes;
    } cases[] = {
        {"manifest_1seg_notes.gpsm", 1, 1u, 1u, 10u, 0u, 1},
        {"manifest_3seg_rollup_notes.gpsm", 1, 3u, 3u, 23u, 5u, 1},
        {"manifest_2seg_notes_many_places.gpsm", 1, 1u, 2u, 210u, 0u, 1},
        {"manifest_1seg.gpsm", 1, 1u, 1u, 10u, 0u, 0},
        {"manifest_2seg_multislot.gpsm", 1, 2u, 2u, 18u, 0u, 0},
        {"manifest_2seg_local_base.gpsm", 1, 1u, 2u, 18u, 0u, 0},
        {"manifest_2seg_rollup.gpsm", 1, 2u, 2u, 15u, 3u, 0},
        {"manifest_3seg_rollup_of_two.gpsm", 1, 3u, 3u, 23u, 5u, 0},
        {"manifest_n01_short.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n02_bad_magic.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n03_bad_version.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n04_bad_hdr_size.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n05_bad_hdr_crc.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n06_unknown_flags.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n07_bad_reserved.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n08_gen_zero.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n09_seg_zero.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n10_seg_65.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n11_bad_entry_size.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n12_len_mismatch.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n13_bad_entries_crc.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n14_grid_step_zero.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n15_total_pts_zero.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n16_bad_time_span.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n17_bad_stats.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n18_bad_slot_epoch.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n19_misaligned_q.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n20_overlap.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n21_unsafe_filename.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n22_dup_filename.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n23_fn_pad_nonzero.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n24_rollup_missing.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n25_rollup_of_one.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n26_rollup_of_none.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n27_rollup_of_a_third.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n28_rollup_count.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n29_rollup_reserved.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n30_rollup_size.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n31_rollup_unsafe_name.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n32_rollup_named_as_segment.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n33_notes_crc.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n34_notes_missing.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n35_notes_reserved.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n36_notes_pixels_out_of_order.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n37_notes_pixel_outside.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n38_notes_gap.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n39_notes_too_many_points.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n40_notes_peak.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n41_notes_rest.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n42_notes_edge_outside.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n43_notes_edge_elsewhere.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n44_notes_edge_wrong.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n45_notes_pixel_not_inside.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n46_notes_points_left_over.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n47_notes_rest_too_large.gpsm", 0, 0u, 0u, 0u, 0u, 0},
        {"manifest_n48_notes_edges_disagree.gpsm", 0, 0u, 0u, 0u, 0u, 0},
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
            CHECK_EQ_U64(cases[i].covers, w.rollup_covers);
            CHECK(cases[i].notes == w.has_notes);
            unsigned char re[MANIFEST_MAX_FILE_SIZE];
            size_t re_len = 0u;
            struct mapstats_notes notes;
            manifest_encode_wire(&w, manifest_load_notes(&w, buf, len, &notes), re, &re_len);
            CHECK(re_len == len && memcmp(re, buf, len) == 0);
        } else {
            CHECK(rc != 0);
        }
        free(buf);
    }
}

/* 1 if the table is what counting the points of `file` in the zones in it gives. */
static int table_is_right(const struct ztable *t, const struct zones_file *file)
{
    char err[256];
    struct text shapes = {0};
    const char *why = NULL;
    struct zones *z = ztable_zones(t, &shapes) == ZONAL_OK ? zones_read((const unsigned char *)shapes.data, shapes.length, UINT64_MAX, &why) : NULL;
    const int right = z != NULL && zones_count(z, file, ZONES_OR_MORE, NULL, t->fd, NULL, err, sizeof err) == 0;
    zones_free(z);
    free(shapes.data);
    return right;
}

/* What the program has to do with each file is in its name (tools/gen_golden_format.py). */
static void golden_zones_and_tables_match_format_spec(void)
{
    char *list = read_list();
    unsigned zones = 0u, refused = 0u, right = 0u, broken = 0u, unfit = 0u, damaged = 0u, wrong = 0u;
    CHECK(list != NULL);
    for (const char *p = list; (p = strstr(p, "\"file\": \"")) != NULL;) {
        char name[128], parent[160];
        size_t len = 0u;
        p += 9;
        snprintf(name, sizeof name, "%.*s", (int)strcspn(p, "\""), p);
        if (strncmp(name, "zones_", 6) == 0) {
            unsigned char *data = read_golden(name, &len);
            const char *why = NULL;
            struct zones *z = data != NULL ? zones_read(data, len, UINT64_C(1) << 30, &why) : NULL;
            const int ok = strncmp(name, "zones_ok_", 9) == 0;
            CHECK(data != NULL && (z != NULL) == ok && (ok || strstr(why, "memory") == NULL)); /* a wrong file isn't one that needs more memory */
            zones += ok != 0;
            refused += ok == 0;
            zones_free(z);
            free(data);
        }
        if (strncmp(name, "table_", 6) != 0)
            continue;
        const char *kind = name + 6, *q = strstr(p, "\"parent\": \""), *answer = strstr(p, "\"answer_crc32\": "), *end = strchr(p, '}');
        CHECK(q != NULL && q < end);
        snprintf(parent, sizeof parent, "tests/golden/format/%.*s", (int)strcspn(q + 11, "\""), q + 11);
        struct tilefile tf;
        struct zones_file file = {.name = parent, .tf = &tf};
        CHECK(tilefile_open(parent, &tf) == TILEFILE_OK);
        CHECK((tilefile_header_fingerprint(&tf, &file.fp1, &file.fp2) == 0) == (tf.format == TILEFILE_FORMAT_V2));
        unsigned char *data = read_golden(name, &len);
        FILE *f = tmpfile();
        CHECK(data != NULL && f != NULL && fwrite(data, 1u, len, f) == len && fflush(f) == 0);
        struct ztable *t = NULL;
        const enum ztable_status status = ztable_open(dup(fileno(f)), len, 1, &t);
        const int open = strncmp(kind, "open_", 5) != 0;
        CHECK(status == ZTABLE_OK || (status == ZTABLE_NOT_ONE && !open));
        CHECK(status == ZTABLE_NOT_ONE || (ztable_unfit(t, &file, t) == NULL) == open);
        broken += status == ZTABLE_NOT_ONE;
        unfit += status == ZTABLE_OK && !open;
        if (!open) {
            ztable_close(t);
        } else {
            const struct ztable *const tables[1] = {t};
            const struct zonal_ask ask = {.every = t->step};
            struct text out = {0}, shapes = {0};
            CHECK(zonal_answer(tables, 1u, "d", "s", &ask, &out) == (strncmp(kind, "use_", 4) == 0 ? ZONAL_CORRUPT : ZONAL_OK));
            CHECK(ztable_zones(t, &shapes) == (strncmp(kind, "shapes_", 7) == 0 ? ZONAL_CORRUPT : ZONAL_OK));
            if (strncmp(kind, "of_", 3) == 0) { /* the answer is the one that tools/format_ref.py gives */
                CHECK(answer != NULL && answer < end);
                CHECK_EQ_U64(strtoull(answer + 16, NULL, 10), crc32(0u, (const unsigned char *)out.data, (uInt)out.length));
                CHECK(table_is_right(t, &file));
                right++;
            } else if (strncmp(kind, "verify_", 7) == 0) {
                CHECK(!table_is_right(t, &file));
                wrong++;
            } else {
                damaged++;
            }
            free(out.data);
            free(shapes.data);
            ztable_close(t);
        }
        tilefile_close(&tf);
        fclose(f);
        free(data);
    }
    free(list);
    CHECK_EQ_U64(3u, zones);
    CHECK_EQ_U64(7u, right);
    CHECK_EQ_U64(59u, refused);
    CHECK_EQ_U64(40u, broken);
    CHECK_EQ_U64(9u, unfit);
    CHECK_EQ_U64(31u, damaged);
    CHECK_EQ_U64(8u, wrong);
}

const struct check_case format_golden_cases[] = {
    {"golden_pts_vectors_match_format_spec",
     "production C .pts reader (build_add_mode) disagreeing with docs/FORMAT.md golden vectors on untimed/timed auto-detect, bad magic/version/CRC/reserved/ts, or decoded codes (step 32)",
     golden_pts_vectors_match_format_spec},
    {"golden_gpt_v1_vectors_match_format_spec",
     "C v1 .gpt verifier accepting bad magic/version/stats/unsorted files or returning wrong decoded codes on golden .gpt fixtures (step 32)",
     golden_gpt_v1_vectors_match_format_spec},
    {"golden_gpt2_vectors_match_format_spec",
     "C v2 .gpt2 verifier accepting invalid headers, epoch-slot fields, directory/superblock/FOR-64/pyramid/WM defects, or returning wrong decoded codes/WM buckets on all golden fixtures, or a file refused by verify but opened by everything else (steps 32, 38, 41)",
     golden_gpt2_vectors_match_format_spec},
    {"golden_values_match_format_spec",
     "a .gpt2 or .pts with values that breaks one rule of docs/FORMAT.md 2.3 or 4.10 and is used all the same, or other values than those that the generator wrote (step 50)",
     golden_values_match_format_spec},
    {"golden_tracks_match_format_spec",
     "a .gpt2 with tracks that breaks one rule of docs/FORMAT.md 4.11 and that verify, or the program that opens it, takes for right (step 51)",
     golden_tracks_match_format_spec},
    {"golden_counts_vectors_match_format_spec",
     "C GPSCNT1 .counts encoder/decoder disagreeing with docs/FORMAT.md golden vectors C1-C6 or accepting N1-N11 corruptions (step 33)",
     golden_counts_vectors_match_format_spec},
    {"golden_sums_in_tiles_match_format_spec",
     "sums of the points' values in .counts put behind the wrong pixels, or a tile believed that breaks one rule of docs/FORMAT.md 5.3 (step 50)",
     golden_sums_in_tiles_match_format_spec},
    {"golden_manifest_vectors_match_format_spec",
     "C GPSMAN1 .gpsm wire parser/encoder disagreeing with docs/FORMAT.md golden vectors or accepting any of the 44 negative manifest corruptions (steps 38, 41)",
     golden_manifest_vectors_match_format_spec},
    {"golden_zones_and_tables_match_format_spec",
     "the program accepting a .gpzone or .gpzt that breaks one rule of docs/FORMAT.md 8 or 9, answering from a damaged part of a table, or `verify` missing a number that the points don't give (step 48)",
     golden_zones_and_tables_match_format_spec},
};
const size_t format_golden_cases_count = sizeof format_golden_cases / sizeof format_golden_cases[0];
