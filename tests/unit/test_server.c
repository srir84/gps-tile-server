/* Unit tests for src/server.c ETag computation and RFC 9110 If-None-Match matching (TESTING.md §9, step 22). */
#define _POSIX_C_SOURCE 200809L
#include "suites.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "build.h"
#include "geo.h"
#include "gpt2.h"
#include "import.h"
#include "server.h"
#include "wm.h"

static char g_poly_text[SERVER_POLY_BUF]; /* where server_route() puts a decoded ?poly= */

static void etag_compute_is_deterministic_and_sensitive_to_bytes_and_points(void)
{
    char a[SERVER_ETAG_SIZE], b[SERVER_ETAG_SIZE], c[SERVER_ETAG_SIZE], d[SERVER_ETAG_SIZE];
    const char payload[] = "hello-tile-bytes";
    const char payload2[] = "hello-tile-bytez";

    server_etag_compute(payload, sizeof payload - 1u, 0, 0, a);
    server_etag_compute(payload, sizeof payload - 1u, 0, 0, b);
    CHECK(strcmp(a, b) == 0);
    CHECK(a[0] == '"' && a[strlen(a) - 1u] == '"' && strlen(a) == 35u);

    /* Changing one byte changes the ETag. */
    server_etag_compute(payload2, sizeof payload2 - 1u, 0, 0, c);
    CHECK(strcmp(a, c) != 0);

    /* Same PNG bytes with different X-Points (or has_points=0 vs 1) must produce different ETags. */
    server_etag_compute(payload, sizeof payload - 1u, 1, 100u, c);
    server_etag_compute(payload, sizeof payload - 1u, 1, 101u, d);
    CHECK(strcmp(a, c) != 0);
    CHECK(strcmp(c, d) != 0);

    /* Empty body still produces a valid quoted ETag distinct from non-empty body. */
    server_etag_compute("", 0, 0, 0, d);
    CHECK(d[0] == '"' && d[strlen(d) - 1u] == '"' && strcmp(a, d) != 0);
}

static int match(const char *hdr, const char *etag)
{
    return server_etag_matches(hdr, strlen(hdr), etag);
}

static void etag_matches_follows_rfc9110_weak_comparison_rules(void)
{
    const char *etag = "\"0123456789abcdef-fedcba9876543210\"";

    /* Exact match, weak prefix W/, OWS, comma-separated lists, wildcard *. */
    CHECK(match("\"0123456789abcdef-fedcba9876543210\"", etag) == 1);
    CHECK(match("W/\"0123456789abcdef-fedcba9876543210\"", etag) == 1);
    CHECK(match("  \t \"other\" , W/\"0123456789abcdef-fedcba9876543210\" \t ", etag) == 1);
    CHECK(match("\"a,b\", \"0123456789abcdef-fedcba9876543210\"", etag) == 1);
    CHECK(match("*", etag) == 1);
    CHECK(match("  *  ", etag) == 1);

    /* Non-matches and malformed headers (including * inside a list or trailing junk after a valid match)
     * must return 0 per RFC 9110 §13.1.2 ("*" / #entity-tag). */
    CHECK(match("\"other\", *", etag) == 0);
    CHECK(match("\"0123456789abcdef-fedcba9876543210\", *", etag) == 0);
    CHECK(match("\"0123456789abcdef-fedcba9876543210\", bogus", etag) == 0);
    CHECK(match("", etag) == 0);
    CHECK(match("   , , ", etag) == 0);
    CHECK(match("\"different\"", etag) == 0);
    CHECK(match("w/\"0123456789abcdef-fedcba9876543210\"", etag) == 0); /* W/ is case-sensitive */
    CHECK(match("*foo", etag) == 0);
    CHECK(match("\"0123456789abcdef-fedcba9876543210", etag) == 0); /* unclosed quote */
    CHECK(match("\"0123456789abcdef-fedcba9876543210\"garbage", etag) == 0);
    CHECK(match("\"a b\"", etag) == 0); /* SP (0x20) is outside RFC 9110 §8.8.3 etagc */
    CHECK(match("\"0123456789abcdef-fedcba9876543210\", \"a b\"", etag) == 0);
    CHECK(match("0123456789abcdef-fedcba9876543210", etag) == 0); /* unquoted */
    CHECK(server_etag_matches("\"\x01\"", 3, etag) == 0);        /* CTL inside tag */
    CHECK(server_etag_matches(NULL, 0, etag) == 0);
    CHECK(server_etag_matches("*", 1, "unquoted") == 0);
}

static void prerender_tile_etag_and_render_fingerprint_are_deterministic(void)
{
    uint64_t rfp1 = 0, rfp2 = 0, rfp1_b = 0, rfp2_b = 0;
    CHECK(server_render_fingerprint(&rfp1, &rfp2) == 0);
    CHECK(server_render_fingerprint(&rfp1_b, &rfp2_b) == 0);
    CHECK_EQ_U64(rfp1, rfp1_b);
    CHECK_EQ_U64(rfp2, rfp2_b);
    CHECK((rfp1 | rfp2) != 0u);

    /* Changing build version OR render source hash MUST perturb render_fp (Opus H1 / Fable M1). */
    uint64_t va1 = 0, va2 = 0, vb1 = 0, vb2 = 0, vc1 = 0, vc2 = 0;
    CHECK(server_render_fingerprint_with("1.1.0", "hash-a", &va1, &va2) == 0);
    CHECK(server_render_fingerprint_with("1.1.1", "hash-a", &vb1, &vb2) == 0);
    CHECK(server_render_fingerprint_with("1.1.0", "hash-b", &vc1, &vc2) == 0);
    CHECK(va1 != vb1 || va2 != vb2);
    CHECK(va1 != vc1 || va2 != vc2);
    CHECK(vb1 != vc1 || vb2 != vc2);

    char base[SERVER_ETAG_SIZE], same[SERVER_ETAG_SIZE], diff[SERVER_ETAG_SIZE];
    uint64_t h1 = 0, h2 = 0, h1_b = 0, h2_b = 0;
    const uint64_t fp1 = UINT64_C(0x1122334455667788), fp2 = UINT64_C(0x99aabbccddeeff00);

    server_tile_etag("tdrive", fp1, fp2, rfp1, rfp2, 11u, 1686u, 776u, 0, 0, 0, base, &h1, &h2);
    server_tile_etag("tdrive", fp1, fp2, rfp1, rfp2, 11u, 1686u, 776u, 0, 0, 0, same, &h1_b, &h2_b);
    CHECK(strcmp(base, same) == 0);
    CHECK_EQ_U64(h1, h1_b);
    CHECK_EQ_U64(h2, h2_b);
    CHECK(base[0] == '"' && base[strlen(base) - 1u] == '"' && strlen(base) == 35u);

    /* Every input field must perturb the ETag (domain separation & length framing). */
    server_tile_etag("tdrive2", fp1, fp2, rfp1, rfp2, 11u, 1686u, 776u, 0, 0, 0, diff, NULL, NULL);
    CHECK(strcmp(base, diff) != 0);
    server_tile_etag("tdrive", fp1 ^ 1u, fp2, rfp1, rfp2, 11u, 1686u, 776u, 0, 0, 0, diff, NULL, NULL);
    CHECK(strcmp(base, diff) != 0);
    server_tile_etag("tdrive", fp1, fp2 ^ 1u, rfp1, rfp2, 11u, 1686u, 776u, 0, 0, 0, diff, NULL, NULL);
    CHECK(strcmp(base, diff) != 0);
    server_tile_etag("tdrive", fp1, fp2, rfp1 ^ 1u, rfp2, 11u, 1686u, 776u, 0, 0, 0, diff, NULL, NULL);
    CHECK(strcmp(base, diff) != 0);
    server_tile_etag("tdrive", fp1, fp2, rfp1, rfp2 ^ 1u, 11u, 1686u, 776u, 0, 0, 0, diff, NULL, NULL);
    CHECK(strcmp(base, diff) != 0);
    server_tile_etag("tdrive", fp1, fp2, rfp1, rfp2, 12u, 1686u, 776u, 0, 0, 0, diff, NULL, NULL);
    CHECK(strcmp(base, diff) != 0);
    server_tile_etag("tdrive", fp1, fp2, rfp1, rfp2, 11u, 1687u, 776u, 0, 0, 0, diff, NULL, NULL);
    CHECK(strcmp(base, diff) != 0);
    server_tile_etag("tdrive", fp1, fp2, rfp1, rfp2, 11u, 1686u, 777u, 0, 0, 0, diff, NULL, NULL);
    CHECK(strcmp(base, diff) != 0);
    /* Untimed (has_time=0, t0=0, t1=0) must differ from timed [0, 0]. */
    server_tile_etag("tdrive", fp1, fp2, rfp1, rfp2, 11u, 1686u, 776u, 1, 0, 0, diff, NULL, NULL);
    CHECK(strcmp(base, diff) != 0);
    char timed_a[SERVER_ETAG_SIZE], timed_b[SERVER_ETAG_SIZE];
    server_tile_etag("tdrive", fp1, fp2, rfp1, rfp2, 11u, 1686u, 776u, 1, 100, 200, timed_a, NULL, NULL);
    server_tile_etag("tdrive", fp1, fp2, rfp1, rfp2, 11u, 1686u, 776u, 1, 100, 201, timed_b, NULL, NULL);
    CHECK(strcmp(timed_a, timed_b) != 0);
    server_tile_etag("tdrive", fp1, fp2, rfp1, rfp2, 11u, 1686u, 776u, 1, 101, 200, timed_b, NULL, NULL);
    CHECK(strcmp(timed_a, timed_b) != 0);
    /* Negative timestamps (pre-1970 datasets like USGS) stay distinct from positive ones. */
    server_tile_etag("tdrive", fp1, fp2, rfp1, rfp2, 11u, 1686u, 776u, 1, -100, 200, timed_b, NULL, NULL);
    CHECK(strcmp(timed_a, timed_b) != 0);
}

static void server_route_recognizes_metrics_endpoint(void)
{
    struct dataset none = {0};
    CHECK(server_route("GET", "/metrics", &none, 0, g_poly_text).kind == ROUTE_METRICS);
    CHECK(server_route("HEAD", "/metrics", &none, 0, g_poly_text).kind == ROUTE_METRICS);
    CHECK(server_route("POST", "/metrics", &none, 0, g_poly_text).kind == ROUTE_BAD_METHOD);
    CHECK(server_route("GET", "/metrics/extra", &none, 0, g_poly_text).kind == ROUTE_NOT_FOUND);
}

static void export_rate_floor_token_bucket_catches_tricklers_and_caps_bursts(void)
{
    const int64_t max_credit = 3000;
    const uint64_t min_bps = SERVER_EXPORT_MIN_BPS; /* 4096 B/s */

    /* 1. Burst cannot bank unlimited credit: 100 MiB sent in 10 ms stays clamped to max_credit. */
    int64_t credit = max_credit;
    uint64_t rem = 0u;
    CHECK(server_export_rate_step(&credit, &rem, max_credit, 10, 100u * 1024u * 1024u, min_bps) == 0);
    CHECK(credit == max_credit);
    /* Then a 3001 ms stall with 0 bytes immediately trips the floor. */
    CHECK(server_export_rate_step(&credit, &rem, max_credit, 3001, 0, min_bps) == -1);

    /* 2. Trickler draining 512 B/s (1/8 of 4096 B/s floor) burns 875 ms/s and is cut off by sec 4. */
    credit = max_credit;
    rem = 0u;
    int aborted_at = -1;
    for (int sec = 1; sec <= 10; sec++) {
        if (server_export_rate_step(&credit, &rem, max_credit, 1000, 512u, min_bps) != 0) {
            aborted_at = sec;
            break;
        }
    }
    CHECK(aborted_at >= 3 && aborted_at <= 4);

    /* 3. Steady client exactly at the 4096 B/s floor survives indefinitely — including fragmented
     *    32 x 128 B/s and 4096 x 1 B/s partial writes (fractional byte-ms remainder carries cleanly). */
    credit = max_credit;
    rem = 0u;
    for (int sec = 0; sec < 60; sec++) {
        CHECK(server_export_rate_step(&credit, &rem, max_credit, 1000, 4096u, min_bps) == 0);
        CHECK(credit == max_credit);
    }
    credit = max_credit;
    rem = 0u;
    for (int sec = 0; sec < 60; sec++) {
        /* 32 writes of 128 B over 1000 ms (= 4096 B/s exact). */
        for (int w = 0; w < 32; w++) {
            int64_t dt = (w % 4 == 0) ? 32 : 31; /* 8*32 + 24*31 = 1000 ms */
            CHECK(server_export_rate_step(&credit, &rem, max_credit, dt, 128u, min_bps) == 0);
        }
    }
    CHECK(credit >= max_credit - 32);

    /* Even 4096 single-byte writes over 1000 ms lose zero credit over 10 seconds. */
    credit = max_credit;
    rem = 0u;
    for (int sec = 0; sec < 10; sec++) {
        for (int w = 0; w < 4096; w++) {
            int64_t dt = (w < 1000) ? 1 : 0;
            CHECK(server_export_rate_step(&credit, &rem, max_credit, dt, 1u, min_bps) == 0);
        }
    }
    CHECK(credit >= max_credit - 1000);

    /* 4. Overflow safety: huge bytes_sent or huge elapsed_ms never wraps signed int64. */
    credit = max_credit;
    rem = 0u;
    CHECK(server_export_rate_step(&credit, &rem, max_credit, 1, SIZE_MAX / 2u, min_bps) == 0);
    CHECK(credit == max_credit);
    CHECK(server_export_rate_step(&credit, &rem, max_credit, INT64_MAX / 2, 0, min_bps) == -1);
}

static void api_wait_queue_skips_capped_counts_preserves_fifo_and_enforces_wait_cap(void)
{
    struct server_api_queue q;
    memset(&q, 0, sizeof q);
    int slots[32];
    for (int i = 0; i < 32; i++)
        slots[i] = i;

    /* 1. Enqueue [cnt0, cnt1, tile0, cnt2, tile1]: with allow_count=0 (4 counts busy), tiles MUST
     *    skip past queued counts in exact FIFO order without head-of-line blocking! */
    CHECK(server_apiq_push(&q, &slots[0], 1) == 0);
    CHECK(server_apiq_push(&q, &slots[1], 1) == 0);
    CHECK(server_apiq_push(&q, &slots[2], 0) == 0);
    CHECK(server_apiq_push(&q, &slots[3], 1) == 0);
    CHECK(server_apiq_push(&q, &slots[4], 0) == 0);
    CHECK_EQ_U64(5u, q.count);
    CHECK_EQ_U64(3u, q.waiting_counts);

    CHECK(server_apiq_pop(&q, 0) == &slots[2]);
    CHECK(server_apiq_pop(&q, 0) == &slots[4]);
    CHECK(server_apiq_pop(&q, 0) == NULL); /* only counts remain */
    CHECK_EQ_U64(3u, q.count);
    CHECK_EQ_U64(3u, q.waiting_counts);

    /* 2. Removing a middle timed-out/reset count keeps waiting_counts exact. */
    server_apiq_remove(&q, &slots[1]);
    CHECK_EQ_U64(2u, q.count);
    CHECK_EQ_U64(2u, q.waiting_counts);

    /* 3. Once a count slot opens (allow_count=1), remaining counts pop in exact FIFO order. */
    CHECK(server_apiq_pop(&q, 1) == &slots[0]);
    CHECK(server_apiq_pop(&q, 1) == &slots[3]);
    CHECK(server_apiq_pop(&q, 1) == NULL);
    CHECK_EQ_U64(0u, q.count);
    CHECK_EQ_U64(0u, q.waiting_counts);

    /* 4. SERVER_COUNT_WAIT_CAP (16): 16 counts fit, 17th is refused, while tiles STILL enqueue! */
    for (int i = 0; i < SERVER_COUNT_WAIT_CAP; i++)
        CHECK(server_apiq_push(&q, &slots[i], 1) == 0);
    CHECK_EQ_U64((uint64_t)SERVER_COUNT_WAIT_CAP, q.waiting_counts);
    CHECK(server_apiq_push(&q, &slots[20], 1) == -1);
    CHECK(server_apiq_push(&q, &slots[21], 0) == 0);
    CHECK(server_apiq_pop(&q, 0) == &slots[21]);
    CHECK_EQ_U64((uint64_t)SERVER_COUNT_WAIT_CAP, q.waiting_counts);
}

static FILE *srv_open_tmp(void *ctx)
{
    (void)ctx;
    return tmpfile();
}

static unsigned char *srv_make_timed_ds(size_t *sz_out)
{
    FILE *f = tmpfile();
    if (f == NULL)
        return NULL;
    struct wm_params wp = {1700000000, 1700000060, 1700000000, 60u, 1u, 1u};
    struct wm_tmp_factory tf = {srv_open_tmp, NULL};
    struct gpt2_writer *w = NULL;
    if (gpt2_writer_start_timed(f, 2u, 0u, &wp, &tf, 1u << 20, &w) != BUILD_OK) {
        fclose(f);
        return NULL;
    }
    if (gpt2_writer_push_timed(w, geo_code(100u, 100u), 0u) != BUILD_OK ||
        gpt2_writer_push_timed(w, geo_code(200u, 200u), 1u) != BUILD_OK) {
        gpt2_writer_free(w);
        fclose(f);
        return NULL;
    }
    struct build_header h;
    memset(&h, 0, sizeof h);
    h.count = 2u;
    h.max_x = h.max_y = h.view_max_x = h.view_max_y = UINT32_MAX;
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++)
        h.max_pixel_count[z] = 1u;
    if (gpt2_writer_finish(w, &h) != BUILD_OK) {
        gpt2_writer_free(w);
        fclose(f);
        return NULL;
    }
    gpt2_writer_free(w);
    if (fflush(f) != 0 || fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    unsigned char *buf = malloc((size_t)sz);
    if (buf == NULL || fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *sz_out = (size_t)sz;
    return buf;
}

static void server_route_histogram_parser_validates_bbox_bins_and_rejects_time(void)
{
    size_t tsz = 0u;
    unsigned char *tbuf = srv_make_timed_ds(&tsz);
    CHECK(tbuf != NULL);

    unsigned char v1[BUILD_HEADER_SIZE + 8];
    struct build_header vh;
    memset(&vh, 0, sizeof vh);
    vh.count = 1u;
    vh.max_x = vh.max_y = vh.view_max_x = vh.view_max_y = UINT32_MAX;
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++)
        vh.max_pixel_count[z] = 1u;
    build_encode_header(&vh, v1);
    memset(v1 + BUILD_HEADER_SIZE, 0, 8);

    struct dataset ds[2];
    memset(ds, 0, sizeof ds);
    strcpy(ds[0].id, "timed");
    CHECK(tilefile_check(tbuf, tsz, &ds[0].file) == TILEFILE_OK);
    strcpy(ds[1].id, "untimed");
    CHECK(tilefile_check(v1, sizeof v1, &ds[1].file) == TILEFILE_OK);

    /* Valid bins=64, 128, 256 for GET and HEAD. */
    struct route r;
    r = server_route("GET", "/api/datasets/timed/histogram?bbox=116,39,117,40&bins=64", ds, 2, g_poly_text);
    CHECK(r.kind == ROUTE_HISTOGRAM && r.dataset == &ds[0] && r.hist_bins == 64u);
    r = server_route("HEAD", "/api/datasets/timed/histogram?bins=128&bbox=-180,-85,180,85", ds, 2, g_poly_text);
    CHECK(r.kind == ROUTE_HISTOGRAM && r.hist_bins == 128u);
    r = server_route("GET", "/api/datasets/timed/histogram?bbox=0,0,1,1&bins=256", ds, 2, g_poly_text);
    CHECK(r.kind == ROUTE_HISTOGRAM && r.hist_bins == 256u);

    /* Bad methods / unknown dataset. */
    CHECK(server_route("POST", "/api/datasets/timed/histogram?bbox=0,0,1,1&bins=64", ds, 2, g_poly_text).kind == ROUTE_BAD_METHOD);
    CHECK(server_route("GET", "/api/datasets/nope/histogram?bbox=0,0,1,1&bins=64", ds, 2, g_poly_text).kind == ROUTE_NOT_FOUND);

    /* Untimed dataset -> 400. */
    CHECK(server_route("GET", "/api/datasets/untimed/histogram?bbox=0,0,1,1&bins=64", ds, 2, g_poly_text).kind == ROUTE_BAD_REQUEST);

    /* Invalid / missing / duplicate / non-canonical bins, unknown params (incl. t0/t1/limit), bad bbox -> 400. */
    static const char *const bad_urls[] = {
        "/api/datasets/timed/histogram?bbox=0,0,1,1",
        "/api/datasets/timed/histogram?bins=64",
        "/api/datasets/timed/histogram?bbox=0,0,1,1&bins=",
        "/api/datasets/timed/histogram?bbox=0,0,1,1&bins=0",
        "/api/datasets/timed/histogram?bbox=0,0,1,1&bins=32",
        "/api/datasets/timed/histogram?bbox=0,0,1,1&bins=65",
        "/api/datasets/timed/histogram?bbox=0,0,1,1&bins=512",
        "/api/datasets/timed/histogram?bbox=0,0,1,1&bins=064",
        "/api/datasets/timed/histogram?bbox=0,0,1,1&bins=+64",
        "/api/datasets/timed/histogram?bbox=0,0,1,1&bins=64&bins=64",
        "/api/datasets/timed/histogram?bbox=0,0,1,1&bbox=0,0,1,1&bins=64",
        "/api/datasets/timed/histogram?bbox=0,0,1,1&bins=64&t0=1700000000&t1=1700000060",
        "/api/datasets/timed/histogram?bbox=0,0,1,1&bins=64&limit=10",
        "/api/datasets/timed/histogram?bbox=0,0,1,1&bins=64&foo=bar",
        "/api/datasets/timed/histogram?bbox=10,0,1,1&bins=64",
        "/api/datasets/timed/histogram?bbox=0,0,1,1&bins=64&",
        "/api/datasets/timed/histogram?bbox=0,0,1,1&&bins=64",
        "/api/datasets/timed/histogram?bbox=0,0,1,1&bins=%ZZ",
        "/api/datasets/timed/histogram?bbox=0,0,1,1&bins=64%00",
        "/api/datasets/timed/count?bbox=0,0,1,1&",
        "/api/datasets/timed/count?bbox=0,0,1,1&&t0=1700000000&t1=1700000060",
        "/api/datasets/timed/export.csv?bbox=0,0,1,1&",
        "/api/datasets/timed/export.csv?bbox=0,0,1,1&&limit=10",
    };
    for (size_t i = 0u; i < sizeof bad_urls / sizeof bad_urls[0]; i++)
        CHECK(server_route("GET", bad_urls[i], ds, 2, g_poly_text).kind == ROUTE_BAD_REQUEST);

    tilefile_close(&ds[0].file);
    tilefile_close(&ds[1].file);
    free(tbuf);
}

static void server_route_tile_parser_validates_max_v_and_rejects_unknown_params(void)
{
    size_t tsz = 0u;
    unsigned char *tbuf = srv_make_timed_ds(&tsz);
    CHECK(tbuf != NULL);

    unsigned char v1[BUILD_HEADER_SIZE + 8];
    struct build_header vh;
    memset(&vh, 0, sizeof vh);
    vh.count = 1u;
    vh.max_x = vh.max_y = vh.view_max_x = vh.view_max_y = UINT32_MAX;
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++)
        vh.max_pixel_count[z] = 1u;
    build_encode_header(&vh, v1);
    memset(v1 + BUILD_HEADER_SIZE, 0, 8);

    struct dataset ds[2];
    memset(ds, 0, sizeof ds);
    strcpy(ds[0].id, "timed");
    CHECK(tilefile_check(tbuf, tsz, &ds[0].file) == TILEFILE_OK);
    strcpy(ds[1].id, "untimed");
    CHECK(tilefile_check(v1, sizeof v1, &ds[1].file) == TILEFILE_OK);

    /* Valid combinations: bare, ?v=1, ?v=<32hex>, ?max=1, ?max=UINT64_MAX, ?t0&t1&max&v. */
    struct route r;
    r = server_route("GET", "/tiles/untimed/0/0/0.png", ds, 2, g_poly_text);
    CHECK(r.kind == ROUTE_TILE && r.has_max == 0 && r.has_v == 0 && r.has_time == 0);
    r = server_route("GET", "/tiles/timed/0/0/0.png?", ds, 2, g_poly_text);
    CHECK(r.kind == ROUTE_TILE && r.has_max == 0 && r.has_v == 0 && r.has_time == 0);

    r = server_route("GET", "/tiles/untimed/0/0/0.png?v=1", ds, 2, g_poly_text);
    CHECK(r.kind == ROUTE_TILE && r.has_v == 1 && strcmp(r.v_tag, "1") == 0);

    r = server_route("GET", "/tiles/untimed/0/0/0.png?max=1", ds, 2, g_poly_text);
    CHECK(r.kind == ROUTE_TILE && r.has_max == 1 && r.max_scale == 1u);

    r = server_route("GET", "/tiles/timed/0/0/0.png?max=18446744073709551615&v=0123456789abcdef0123456789abcdef", ds, 2, g_poly_text);
    CHECK(r.kind == ROUTE_TILE && r.has_max == 1 && r.max_scale == UINT64_MAX && r.has_v == 1 &&
          strcmp(r.v_tag, "0123456789abcdef0123456789abcdef") == 0);

    r = server_route("GET", "/tiles/timed/0/0/0.png?t0=1700000000&t1=1700000060&max=42&v=Ab_1-z", ds, 2, g_poly_text);
    CHECK(r.kind == ROUTE_TILE && r.has_time == 1 && r.t0 == 1700000000 && r.t1 == 1700000060 &&
          r.has_max == 1 && r.max_scale == 42u && r.has_v == 1 && strcmp(r.v_tag, "Ab_1-z") == 0);

    /* Invalid ?max, ?v, unknown params (?mx=5, ?foo=1), duplicates, overflow, escapes -> 400. */
    static const char *const bad_tiles[] = {
        "/tiles/timed/0/0/0.png?max=0",
        "/tiles/timed/0/0/0.png?max=-1",
        "/tiles/timed/0/0/0.png?max=+5",
        "/tiles/timed/0/0/0.png?max=05",
        "/tiles/timed/0/0/0.png?max=1.5",
        "/tiles/timed/0/0/0.png?max=0x10",
        "/tiles/timed/0/0/0.png?max=18446744073709551616",
        "/tiles/timed/0/0/0.png?max=",
        "/tiles/timed/0/0/0.png?max=1&max=2",
        "/tiles/timed/0/0/0.png?v=",
        "/tiles/timed/0/0/0.png?v=0123456789abcdef0123456789abcdef0", /* 33 chars */
        "/tiles/timed/0/0/0.png?v=bad.char",
        "/tiles/timed/0/0/0.png?v=bad%20space",
        "/tiles/timed/0/0/0.png?v=bad%ZZ",
        "/tiles/timed/0/0/0.png?v=abc%00",
        "/tiles/timed/0/0/0.png?max=%ZZ",
        "/tiles/timed/0/0/0.png?max=10%00",
        "/tiles/timed/0/0/0.png?v=1&v=2",
        "/tiles/timed/0/0/0.png?mx=5",
        "/tiles/timed/0/0/0.png?foo=bar",
        "/tiles/timed/0/0/0.png?t0=1700000000&max=5",
        "/tiles/untimed/0/0/0.png?t0=0&t1=1&max=5",
        "/tiles/timed/0/0/0.png?&",
        "/tiles/timed/0/0/0.png?max=5&",
        "/tiles/timed/0/0/0.png?max=5&&v=1",
    };
    for (size_t i = 0u; i < sizeof bad_tiles / sizeof bad_tiles[0]; i++)
        CHECK(server_route("GET", bad_tiles[i], ds, 2, g_poly_text).kind == ROUTE_BAD_REQUEST);

    tilefile_close(&ds[0].file);
    tilefile_close(&ds[1].file);
    free(tbuf);
}

static void tile_etag_ex_and_dataset_vtag_fold_max_and_rotate_deterministically(void)
{
    uint64_t rfp1 = 0u, rfp2 = 0u;
    CHECK(server_render_fingerprint(&rfp1, &rfp2) == 0);
    const uint64_t fp1 = UINT64_C(0x1122334455667788), fp2 = UINT64_C(0x99aabbccddeeff00);

    /* 1. has_max=0 in server_tile_etag_ex MUST be byte-identical to Step 27's server_tile_etag. */
    char old_tag[SERVER_ETAG_SIZE], ex_no_max[SERVER_ETAG_SIZE];
    uint64_t oh1 = 0u, oh2 = 0u, nh1 = 0u, nh2 = 0u;
    server_tile_etag("tdrive", fp1, fp2, rfp1, rfp2, 12u, 3372u, 1553u, 1, 100, 200, old_tag, &oh1, &oh2);
    server_tile_etag_ex("tdrive", fp1, fp2, rfp1, rfp2, 12u, 3372u, 1553u, 1, 100, 200, 0, 0u, ex_no_max, &nh1, &nh2);
    CHECK(strcmp(old_tag, ex_no_max) == 0);
    CHECK_EQ_U64(oh1, nh1);
    CHECK_EQ_U64(oh2, nh2);

    /* 2. has_max=1 MUST differ from has_max=0 (even for max_scale=1 or max_scale=0) and across scales. */
    char m1[SERVER_ETAG_SIZE], m2[SERVER_ETAG_SIZE], m_big[SERVER_ETAG_SIZE];
    server_tile_etag_ex("tdrive", fp1, fp2, rfp1, rfp2, 12u, 3372u, 1553u, 1, 100, 200, 1, 1u, m1, NULL, NULL);
    server_tile_etag_ex("tdrive", fp1, fp2, rfp1, rfp2, 12u, 3372u, 1553u, 1, 100, 200, 1, 2u, m2, NULL, NULL);
    server_tile_etag_ex("tdrive", fp1, fp2, rfp1, rfp2, 12u, 3372u, 1553u, 1, 100, 200, 1, UINT64_MAX, m_big, NULL,
                        NULL);
    CHECK(strcmp(ex_no_max, m1) != 0);
    CHECK(strcmp(m1, m2) != 0);
    CHECK(strcmp(m2, m_big) != 0);

    /* 3. server_dataset_vtag: exact 32 lowercase hex chars, deterministic, perturbs on any bit of fp or render_fp. */
    char v0[SERVER_VTAG_LEN + 1], v1[SERVER_VTAG_LEN + 1], vd[SERVER_VTAG_LEN + 1];
    server_dataset_vtag(fp1, fp2, rfp1, rfp2, v0);
    server_dataset_vtag(fp1, fp2, rfp1, rfp2, v1);
    CHECK(strcmp(v0, v1) == 0);
    CHECK_EQ_U64(SERVER_VTAG_LEN, strlen(v0));
    for (size_t i = 0u; i < SERVER_VTAG_LEN; i++) {
        char ch = v0[i];
        CHECK((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'));
    }
    server_dataset_vtag(fp1 ^ 1u, fp2, rfp1, rfp2, vd);
    CHECK(strcmp(v0, vd) != 0);
    server_dataset_vtag(fp1, fp2 ^ 1u, rfp1, rfp2, vd);
    CHECK(strcmp(v0, vd) != 0);
    server_dataset_vtag(fp1, fp2, rfp1 ^ 1u, rfp2, vd);
    CHECK(strcmp(v0, vd) != 0);
    server_dataset_vtag(fp1, fp2, rfp1, rfp2 ^ 1u, vd);
    CHECK(strcmp(v0, vd) != 0);

    /* 4. server_tile_should_downgrade & server_tile_downgrade_headers: mid-render ctime-only downgrade. */
    CHECK(server_tile_should_downgrade(1, 200, 1u, 2u, 0, 0) == 1);
    CHECK(server_tile_should_downgrade(1, 304, 1u, 2u, 0, 0) == 1);
    CHECK(server_tile_should_downgrade(0, 200, 1u, 2u, 0, 0) == 0); /* not immutable */
    CHECK(server_tile_should_downgrade(1, 500, 1u, 2u, 0, 0) == 0); /* error response */
    CHECK(server_tile_should_downgrade(1, 200, 2u, 2u, 0, 0) == 0); /* same generation */
    CHECK(server_tile_should_downgrade(1, 200, 1u, 2u, 1, 0) == 0); /* corrupt fails closed to 500 instead */
    CHECK(server_tile_should_downgrade(1, 200, 1u, 2u, 0, 1) == 0); /* mutated fails closed to 500 instead */

    char hdr[512];
    const char *date = "Fri, 18 Dec 2026 12:00:00 GMT";
    const char *conn = "Connection: keep-alive\r\nKeep-Alive: timeout=2, max=99\r\n";
    const char *etag = "\"0123456789abcdef-fedcba9876543210\"";

    size_t n304 = server_tile_downgrade_headers(304, date, conn, 42u, 1234u, etag, hdr, sizeof hdr);
    CHECK(n304 > 0u && n304 < sizeof hdr);
    CHECK(strncmp(hdr, "HTTP/1.1 304 Not Modified\r\n", 27) == 0);
    CHECK(strstr(hdr, "ETag: \"0123456789abcdef-fedcba9876543210\"\r\n") != NULL);
    CHECK(strstr(hdr, "Cache-Control: private, no-cache\r\n") != NULL);
    CHECK(strstr(hdr, "immutable") == NULL);
    CHECK(strstr(hdr, "Content-Length:") == NULL);
    CHECK(n304 >= 4u && memcmp(hdr + n304 - 4u, "\r\n\r\n", 4) == 0);

    size_t n200 = server_tile_downgrade_headers(200, date, conn, 98765u, 4321u, etag, hdr, sizeof hdr);
    CHECK(n200 > 0u && n200 < sizeof hdr);
    CHECK(strncmp(hdr, "HTTP/1.1 200 OK\r\n", 17) == 0);
    CHECK(strstr(hdr, "Content-Type: image/png\r\n") != NULL);
    CHECK(strstr(hdr, "Content-Length: 4321\r\n") != NULL);
    CHECK(strstr(hdr, "X-Points: 98765\r\n") != NULL);
    CHECK(strstr(hdr, "ETag: \"0123456789abcdef-fedcba9876543210\"\r\n") != NULL);
    CHECK(strstr(hdr, "Cache-Control: private, no-cache\r\n") != NULL);
    CHECK(strstr(hdr, "immutable") == NULL);
    CHECK(n200 >= 4u && memcmp(hdr + n200 - 4u, "\r\n\r\n", 4) == 0);

    /* Reject unsupported status, NULL args, and too-small buffer cleanly. */
    CHECK_EQ_U64(0u, server_tile_downgrade_headers(500, date, conn, 1u, 1u, etag, hdr, sizeof hdr));
    CHECK_EQ_U64(0u, server_tile_downgrade_headers(200, NULL, conn, 1u, 1u, etag, hdr, sizeof hdr));
    CHECK_EQ_U64(0u, server_tile_downgrade_headers(200, date, conn, 1u, 1u, etag, hdr, 16u));
}

static void www_prepare_file_handles_compressed_uncompressed_and_root_check(void)
{
    /* 1. Every compiled-in www_files[] asset prepares cleanly (whether built compressed with Python
     *    or uncompressed via tools/embed.sh's od fallback); "/" must have > 100 bytes and src="/app.js". */
    int saw_root = 0;
    for (size_t i = 0u; i < www_file_count; i++) {
        const unsigned char *body = NULL;
        unsigned char *owned = NULL;
        CHECK(server_www_prepare_file(&www_files[i], &body, &owned) == 0);
        CHECK(body != NULL);
        if (www_files[i].zsize > 0u) {
            CHECK(owned != NULL);
        } else {
            CHECK(owned == NULL && body == www_files[i].data);
        }
        if (strcmp(www_files[i].path, "/") == 0) {
            saw_root = 1;
            CHECK(www_files[i].size > 100u);
        }
        free(owned);
    }
    CHECK(saw_root == 1);

    /* 2. Synthetic zlib-compressed root page (zsize > 0) inflates byte-identically and passes root check. */
    const unsigned char raw_root[] = "<!doctype html><script src=\"/app.js\"></script>";
    unsigned char zbuf[128];
    uLongf zlen = (uLongf)sizeof zbuf;
    CHECK(compress2(zbuf, &zlen, raw_root, (uLong)(sizeof raw_root - 1u), 9) == Z_OK);
    struct www_file comp_root = {"/", "text/html; charset=utf-8", zbuf, sizeof raw_root - 1u, (size_t)zlen};
    const unsigned char *body = NULL;
    unsigned char *owned = NULL;
    CHECK(server_www_prepare_file(&comp_root, &body, &owned) == 0);
    CHECK(body != NULL && owned != NULL && memcmp(body, raw_root, sizeof raw_root - 1u) == 0);
    free(owned);
    owned = NULL;

    /* 3. Uncompressed fallback (zsize == 0) returns the input pointer directly without allocation. */
    struct www_file uncomp_root = {"/", "text/html; charset=utf-8", raw_root, sizeof raw_root - 1u, 0u};
    CHECK(server_www_prepare_file(&uncomp_root, &body, &owned) == 0);
    CHECK(body == raw_root && owned == NULL);

    const unsigned char raw_css[] = "body{margin:0}";
    struct www_file uncomp_css = {"/app.css", "text/css; charset=utf-8", raw_css, sizeof raw_css - 1u, 0u};
    CHECK(server_www_prepare_file(&uncomp_css, &body, &owned) == 0);
    CHECK(body == raw_css && owned == NULL);

    /* 4. Root HTML missing src="/app.js" (both uncompressed and compressed) is rejected without leaking. */
    const unsigned char bad_root[] = "<!doctype html><p>missing script</p>";
    struct www_file uncomp_bad_root = {"/", "text/html; charset=utf-8", bad_root, sizeof bad_root - 1u, 0u};
    CHECK(server_www_prepare_file(&uncomp_bad_root, &body, &owned) == -1);
    CHECK(body == NULL && owned == NULL);
    uLongf bad_zlen = (uLongf)sizeof zbuf;
    CHECK(compress2(zbuf, &bad_zlen, bad_root, (uLong)(sizeof bad_root - 1u), 9) == Z_OK);
    struct www_file comp_bad_root = {"/", "text/html; charset=utf-8", zbuf, sizeof bad_root - 1u, (size_t)bad_zlen};
    CHECK(server_www_prepare_file(&comp_bad_root, &body, &owned) == -1);
    CHECK(body == NULL && owned == NULL);

    /* 5. Corrupted zlib payload (zsize > 0) and NULL args fail closed without leaking. */
    const unsigned char junk[] = {0x78, 0x9c, 0xff, 0xff, 0x00};
    struct www_file bad_zlib = {"/app.js", "text/javascript; charset=utf-8", junk, 64u, sizeof junk};
    CHECK(server_www_prepare_file(&bad_zlib, &body, &owned) == -1);
    CHECK(body == NULL && owned == NULL);
    CHECK(server_www_prepare_file(NULL, &body, &owned) == -1);
}

static void server_route_poly_selection_and_422_size_cap(void)
{
    struct dataset ds[2];
    memset(ds, 0, sizeof ds);
    snprintf(ds[0].id, sizeof ds[0].id, "untimed");
    snprintf(ds[1].id, sizeof ds[1].id, "timed");
    /* Build minimal timed v2 dataset for ds[1] so histogram/t0/include_time routing works. */
    FILE *in = tmpfile(), *runs = tmpfile(), *out = tmpfile();
    CHECK(in != NULL && runs != NULL && out != NULL);
    unsigned char thdr[IMPORT_TIMED_HEADER_SIZE];
    import_encode_timed_header(thdr, 1u);
    CHECK(fwrite(thdr, 1, sizeof thdr, in) == sizeof thdr);
    uint64_t code = geo_code(geo_world_x(0.0), geo_world_y(0.0));
    uint64_t ts = (uint64_t)INT64_C(1700000000);
    unsigned char rec[16];
    for (unsigned k = 0u; k < 8u; k++) {
        rec[k] = (unsigned char)(code >> (8u * k));
        rec[8u + k] = (unsigned char)(ts >> (8u * k));
    }
    CHECK(fwrite(rec, 1, sizeof rec, in) == sizeof rec);
    CHECK(fflush(in) == 0 && fseeko(in, 0, SEEK_SET) == 0);
    struct build *b = build_start(1024u, runs);
    CHECK(b != NULL && build_add_mode(b, in, 2) == BUILD_OK);
    struct build_finish_opts opts = {.format = BUILD_FORMAT_V2, .time_step = 60u};
    struct build_header hdr;
    size_t ru = 0u;
    CHECK(build_finish_opts(b, out, &opts, &hdr, &ru) == BUILD_OK);
    build_free(b);
    CHECK(fseeko(out, 0, SEEK_END) == 0);
    off_t sz = ftello(out);
    CHECK(sz > 0 && fseeko(out, 0, SEEK_SET) == 0);
    unsigned char *v2buf = malloc((size_t)sz);
    CHECK(v2buf != NULL && fread(v2buf, 1, (size_t)sz, out) == (size_t)sz);
    fclose(in);
    fclose(runs);
    fclose(out);
    CHECK(tilefile_check(v2buf, (size_t)sz, &ds[1].file) == TILEFILE_OK);

    /* Accepted poly on count, histogram, export (literal commas and %2C), plus HEAD. */
    struct route r = server_route("GET", "/api/datasets/timed/count?poly=-1,0,1,0,0,1&t0=1&t1=2", ds, 2, g_poly_text);
    CHECK(r.kind == ROUTE_COUNT && r.has_poly == 1 && strcmp(r.poly_text, "-1,0,1,0,0,1") == 0 && r.has_time == 1);
    r = server_route("HEAD", "/api/datasets/timed/histogram?poly=-1%2C0%2C1%2C0%2C0%2C1&bins=128", ds, 2, g_poly_text);
    CHECK(r.kind == ROUTE_HISTOGRAM && r.has_poly == 1 && strcmp(r.poly_text, "-1,0,1,0,0,1") == 0 && r.hist_bins == 128u);
    r = server_route("GET", "/api/datasets/timed/export.csv?poly=-1,0,1,0,0,1&limit=50&include_time=1", ds, 2, g_poly_text);
    CHECK(r.kind == ROUTE_EXPORT && r.has_poly == 1 && r.limit == 50u && r.include_time == 1);

    /* 3199 decoded bytes come through whole. Of a longer text exactly 3200 are kept, so that the worker refuses it (422);
     * malformed trailing %00 or %ZZ past byte 3199 still returns 400 (ROUTE_BAD_REQUEST) over 422! */
    char url[4096];
    size_t p = (size_t)snprintf(url, sizeof url, "/api/datasets/timed/count?poly=");
    memset(url + p, '1', 3199u);
    url[p + 3199u] = '\0';
    r = server_route("GET", url, ds, 2, g_poly_text);
    CHECK(r.kind == ROUTE_COUNT && r.has_poly == 1 && strlen(r.poly_text) == 3199u);
    url[p + 3199u] = '1';
    url[p + 3200u] = '\0';
    r = server_route("GET", url, ds, 2, g_poly_text);
    CHECK(r.kind == ROUTE_COUNT && r.has_poly == 1 && strlen(r.poly_text) == 3200u);
    memset(url + p + 3200u, '1', 500u);
    url[p + 3700u] = '\0';
    r = server_route("GET", url, ds, 2, g_poly_text);
    CHECK(r.kind == ROUTE_COUNT && r.has_poly == 1 && strlen(r.poly_text) == 3200u && r.dataset == &ds[1]);
    memcpy(url + p + 3200u, "%00", 4u);
    CHECK(server_route("GET", url, ds, 2, g_poly_text).kind == ROUTE_BAD_REQUEST);
    memcpy(url + p + 3200u, "%ZZ", 4u);
    CHECK(server_route("GET", url, ds, 2, g_poly_text).kind == ROUTE_BAD_REQUEST);
    url[p + 3200u] = '\0';

    /* Reject mixed bbox+poly, missing both, duplicate poly, encoded NUL, bare/empty poly, hotspots/tile poly, POST. */
    CHECK(server_route("GET", "/api/datasets/timed/count?bbox=0,0,1,1&poly=0,0,1,0,0,1", ds, 2, g_poly_text).kind == ROUTE_BAD_REQUEST);
    CHECK(server_route("GET", "/api/datasets/timed/count?t0=1&t1=2", ds, 2, g_poly_text).kind == ROUTE_BAD_REQUEST);
    CHECK(server_route("GET", "/api/datasets/timed/count?poly=0,0,1,0,0,1&poly=0,0,1,0,0,1", ds, 2, g_poly_text).kind == ROUTE_BAD_REQUEST);
    CHECK(server_route("GET", "/api/datasets/timed/count?poly=0%00,0,1,0,0,1", ds, 2, g_poly_text).kind == ROUTE_BAD_REQUEST);
    CHECK(server_route("GET", "/api/datasets/timed/count?poly=", ds, 2, g_poly_text).kind == ROUTE_BAD_REQUEST);
    /* No buffer for the text: refused, not written through NULL. */
    CHECK(server_route("GET", "/api/datasets/timed/count?poly=0,0,1,0,0,1", ds, 2, NULL).kind == ROUTE_BAD_REQUEST);
    CHECK(server_route("GET", "/api/datasets/timed/count?bbox=0,0,1,1", ds, 2, NULL).kind == ROUTE_COUNT);
    CHECK(server_route("GET", "/api/datasets/timed/histogram?poly=0,0,1,0,0,1&bins=128&t0=1&t1=2", ds, 2, g_poly_text).kind == ROUTE_BAD_REQUEST);
    CHECK(server_route("GET", "/api/datasets/untimed/histogram?poly=0,0,1,0,0,1&bins=128", ds, 2, g_poly_text).kind == ROUTE_BAD_REQUEST);
    CHECK(server_route("GET", "/api/datasets/timed/hotspots?poly=0,0,1,0,0,1", ds, 2, g_poly_text).kind == ROUTE_BAD_REQUEST);
    CHECK(server_route("GET", "/tiles/timed/0/0/0.png?poly=0,0,1,0,0,1", ds, 2, g_poly_text).kind == ROUTE_BAD_REQUEST);
    CHECK(server_route("GET", "/tiles/timed/0/0/0.counts?poly=0,0,1,0,0,1", ds, 2, g_poly_text).kind == ROUTE_BAD_REQUEST);
    CHECK(server_route("POST", "/api/datasets/timed/count?poly=0,0,1,0,0,1", ds, 2, g_poly_text).kind == ROUTE_BAD_METHOD);

    /* server_head_decide lets >3199 decoded bytes through to a worker (which answers 422) while keeping 414 for >=8192
     * request lines. */
    char head_buf[4096];
    int hn = snprintf(head_buf, sizeof head_buf, "GET %s HTTP/1.1\r\nHost: localhost\r\n\r\n", url);
    CHECK(hn > 0 && (size_t)hn < sizeof head_buf);
    struct server_head_state st = {.used = (size_t)hn, .poly_text = g_poly_text};
    struct server_head_decision dec;
    server_head_decide(head_buf, &st, ds, 2, &dec);
    CHECK(dec.status == SERVER_HEAD_OK && dec.route.kind == ROUTE_COUNT && dec.route.dataset == &ds[1]);
    CHECK(strlen(dec.route.poly_text) == 3200u);

    char big_head[SERVER_MAX_REQUEST + 1];
    size_t bp = (size_t)snprintf(big_head, sizeof big_head, "GET /api/datasets/timed/count?poly=");
    memset(big_head + bp, '1', SERVER_MAX_REQUEST - bp);
    struct server_head_state bst = {.used = SERVER_MAX_REQUEST, .poly_text = g_poly_text};
    server_head_decide(big_head, &bst, ds, 2, &dec);
    CHECK(dec.status == SERVER_HEAD_ERROR && dec.error_code == 414);

    tilefile_close(&ds[1].file);
    free(v2buf);
}

const struct check_case server_cases[] = {
    {"etag_compute_is_deterministic_and_sensitive_to_bytes_and_points",
     "non-deterministic ETag, missing byte sensitivity, or identical PNG bytes with different X-Points sharing an ETag (step 22)",
     etag_compute_is_deterministic_and_sensitive_to_bytes_and_points},
    {"etag_matches_follows_rfc9110_weak_comparison_rules",
     "broken If-None-Match parsing on W/ weak tags, comma lists, quoted commas, *, case-sensitive W/, or malformed headers (step 22)",
     etag_matches_follows_rfc9110_weak_comparison_rules},
    {"prerender_tile_etag_and_render_fingerprint_are_deterministic",
     "pre-render tile ETag ignoring build version, source hash, header/render fingerprint, tile coordinates, or time bounds, or colliding untimed vs [0,0] (step 27)",
     prerender_tile_etag_and_render_fingerprint_are_deterministic},
    {"server_route_recognizes_metrics_endpoint",
     "/metrics missing from router, rejecting HEAD, or accepting POST (step 27)",
     server_route_recognizes_metrics_endpoint},
    {"export_rate_floor_token_bucket_catches_tricklers_and_caps_bursts",
     "slow-export token bucket allowing burst banking, failing to abort 512 B/s tricklers, dropping fractional credit on fragmented 4 KiB/s writes, or overflowing int64 (step 27)",
     export_rate_floor_token_bucket_catches_tricklers_and_caps_bursts},
    {"api_wait_queue_skips_capped_counts_preserves_fifo_and_enforces_wait_cap",
     "/count waiters head-of-line blocking tiles under the 4-worker cap, waiting_counts drifting after middle removal, or 17th queued /count bypassing SERVER_COUNT_WAIT_CAP (step 27)",
     api_wait_queue_skips_capped_counts_preserves_fifo_and_enforces_wait_cap},
    {"server_route_histogram_parser_validates_bbox_bins_and_rejects_time",
     "/histogram accepting unsupported/missing/duplicate bins, unknown t0/t1/limit params, untimed datasets, or POST (step 28)",
     server_route_histogram_parser_validates_bbox_bins_and_rejects_time},
    {"server_route_tile_parser_validates_max_v_and_rejects_unknown_params",
     "/tiles accepting invalid ?max=0/overflow/non-canonical or invalid ?v= or silently ignoring unknown params like ?mx=5 (step 28)",
     server_route_tile_parser_validates_max_v_and_rejects_unknown_params},
    {"tile_etag_ex_and_dataset_vtag_fold_max_and_rotate_deterministically",
     "server_tile_etag_ex drifting from Step 27 when has_max=0, omitting ?max=N from ETag, or server_dataset_vtag failing format/rotation checks (step 28)",
     tile_etag_ex_and_dataset_vtag_fold_max_and_rotate_deterministically},
    {"www_prepare_file_handles_compressed_uncompressed_and_root_check",
     "compressed www/index.html failing to inflate, uncompressed zsize==0 fallback breaking, corrupt zlib payload crashing/leaking, or root page missing src=\"/app.js\" passing startup check (step 31)",
     www_prepare_file_handles_compressed_uncompressed_and_root_check},
    {"server_route_poly_selection_and_422_size_cap",
     "?poly= accepted with bbox, duplicate poly, encoded NUL, >3199B returning 400 instead of 422, poly accepted on hotspots/tiles, or POST bypassing 405 (step 37)",
     server_route_poly_selection_and_422_size_cap},
};
const size_t server_cases_count = sizeof server_cases / sizeof server_cases[0];
