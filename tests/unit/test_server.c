/* Unit tests for src/server.c ETag computation and RFC 9110 If-None-Match matching (TESTING.md §9, step 22). */
#define _POSIX_C_SOURCE 200809L
#include "suites.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "geo.h"
#include "gpt2.h"
#include "import.h"
#include "server.h"
#include "unpack.h"
#include "wm.h"

static char g_poly_text[SERVER_TEXTS]; /* where server_route() puts a decoded ?poly= and ?where= */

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

static void whoever_takes_long_waits_behind_the_others(void)
{
    static struct server_api_queue q;
    int slots[10];

    /* Who goes first, if nobody may count and no place for a long answer is free; if somebody may count, but not for long; if there is a place, but not for those who count; if that isn't free either,
     * but they may count; and if everything is there. */
    static const enum server_kind kinds[] = {SERVER_LONG_COUNT, SERVER_LONG_ONE, SERVER_COUNT, SERVER_QUICK, SERVER_COUNT, SERVER_QUICK, SERVER_LONG_COUNT, SERVER_LONG_ONE};
    enum { ALL = sizeof kinds / sizeof *kinds, QUICK = 1u << SERVER_QUICK, COUNT = 1u << SERVER_COUNT, LONG_ONE = 1u << SERVER_LONG_ONE, LONG_COUNT = 1u << SERVER_LONG_COUNT };
    static const struct {
        unsigned kinds, order[ALL];
        size_t n;
    } allowed[] = {{QUICK, {3, 5}, 2u}, {QUICK | COUNT, {2, 3, 4, 5}, 4u}, {QUICK | LONG_ONE, {1, 3, 5, 7}, 4u}, {QUICK | COUNT | LONG_ONE, {1, 2, 3, 4, 5, 7}, 6u},
                   {QUICK | COUNT | LONG_ONE | LONG_COUNT, {0, 1, 2, 3, 4, 5, 6, 7}, ALL}};
    for (size_t k = 0u; k < sizeof allowed / sizeof *allowed; k++) {
        memset(&q, 0, sizeof q);
        for (size_t i = 0u; i < ALL; i++)
            server_apiq_push(&q, &slots[i], kinds[i]);
        CHECK(q.count == ALL && q.waiting_counts == 4u && q.waiting_longs == 4u);
        for (size_t i = 0u; i < allowed[k].n; i++)
            CHECK(server_apiq_pop(&q, allowed[k].kinds) == &slots[allowed[k].order[i]]);
        CHECK(server_apiq_pop(&q, allowed[k].kinds) == NULL && q.count == ALL - allowed[k].n);
    }

    /* A client has gone. */
    memset(&q, 0, sizeof q);
    for (size_t i = 0u; i < ALL; i++)
        server_apiq_push(&q, &slots[i], kinds[i]);
    server_apiq_remove(&q, &slots[2]);
    server_apiq_remove(&q, &slots[5]);
    server_apiq_remove(&q, &slots[7]);
    server_apiq_remove(&q, &slots[9]); /* who never waited */
    CHECK(q.count == 5u && q.waiting_counts == 3u && q.waiting_longs == 3u);
    CHECK(server_apiq_pop(&q, QUICK | COUNT) == &slots[3] && server_apiq_pop(&q, QUICK | COUNT) == &slots[4] && server_apiq_pop(&q, QUICK | COUNT) == NULL);
    CHECK(server_apiq_pop(&q, LONG_COUNT) == &slots[0] && server_apiq_pop(&q, LONG_COUNT) == &slots[6] && server_apiq_pop(&q, LONG_ONE) == &slots[1]);
    CHECK(q.count == 0u && q.waiting_counts == 0u && q.waiting_longs == 0u);

    /* All connections may wait at the same time. */
    static int everybody[SERVER_MAX_CONNECTIONS];
    for (unsigned i = 0u; i < SERVER_MAX_CONNECTIONS; i++)
        server_apiq_push(&q, &everybody[i], (enum server_kind)(i % 4u));
    CHECK(q.count == SERVER_MAX_CONNECTIONS && q.waiting_counts == SERVER_MAX_CONNECTIONS / 2u && q.waiting_longs == SERVER_MAX_CONNECTIONS / 2u);
    for (unsigned i = 0u; i < SERVER_MAX_CONNECTIONS; i++)
        CHECK(server_apiq_pop(&q, QUICK | COUNT | LONG_ONE | LONG_COUNT) == &everybody[i]);
    CHECK(q.count == 0u && q.waiting_counts == 0u && q.waiting_longs == 0u);

    /* With as many counts as there may be, exports beside them, and as many workers as there can be, a few connections are left even with the fewest. */
    for (size_t room = SERVER_MIN_CONNECTIONS; room <= SERVER_MAX_CONNECTIONS; room++)
        CHECK(SERVER_COUNTS(room) > SERVER_COUNTING(SERVER_MOST_WORKERS) && SERVER_COUNTS(room) + SERVER_MAX_EXPORTS + SERVER_EXPORT_QUEUE + 16u < room);
    /* If the system has no files for more connections than these few, whoever is there may count; from four on, one of them has to do something else. */
    for (size_t room = 1u; room < SERVER_MIN_CONNECTIONS; room++)
        CHECK(SERVER_COUNTS(room) >= 1u && 4u * SERVER_COUNTS(room) >= 3u * room && (SERVER_COUNTS(room) < room || room < 4u));
    CHECK(SERVER_COUNTS(SERVER_MIN_CONNECTIONS) == 96u && SERVER_COUNTS(SERVER_MAX_CONNECTIONS) == 768u);
    /* There is always a place for a count that takes long, another one for a tile that takes long, and somebody is left for the others, for a short count, too; unless there are only two workers. */
    for (unsigned workers = 2u; workers <= SERVER_MOST_WORKERS; workers++) {
        const unsigned all = SERVER_LONG(workers), counts = SERVER_LONG_COUNTS(workers), counting = SERVER_COUNTING(workers);
        CHECK(counts >= 1u && counts < all && all <= workers && counting >= counts && counting < workers);
        CHECK(workers == 2u || (all < workers && counts < counting));
    }
    CHECK(SERVER_LONG(8u) == 7u && SERVER_LONG(20u) == 16u && SERVER_LONG(64u) == 52u && SERVER_COUNTING(20u) == 15u);
}

static void who_has_to_hurry(void)
{
    enum { ALL = 12000000, TIME = 600000, SMALL = 600000 }; /* ten minutes for twelve megabytes */
    CHECK_EQ_U64(0u, server_hurry(ALL, ALL, TIME - 1u, TIME, SMALL));
    CHECK_EQ_U64(0u, server_hurry(ALL, ALL, 588000u, TIME, SMALL)); /* a fiftieth of the time has passed, and nothing has come */
    CHECK_EQ_U64(12244897u, server_hurry(ALL, ALL, 587999u, TIME, SMALL));
    CHECK_EQ_U64(0u, server_hurry(ALL, ALL, 545454u, TIME, ALL)); /* for a new one that is as large only if it has to be read a tenth faster */
    CHECK_EQ_U64(13200013u, server_hurry(ALL, ALL, 545453u, TIME, ALL));
    for (unsigned part = 1u; part <= 1000u; part++) /* always as fast as it has to be */
        CHECK_EQ_U64(0u, server_hurry(ALL / 1000u * part, ALL, TIME / 1000u * part, TIME, 1u));
    CHECK_EQ_U64(14999937u, server_hurry(6000000u, ALL, 240000u, TIME, ALL)); /* half of it is left for two fifths of the time */
    CHECK_EQ_U64(600000000000u, server_hurry(1000000u, ALL, 0u, TIME, ALL));  /* there is no time left */
    CHECK_EQ_U64(0u, server_hurry(0u, ALL, 0u, TIME, 0u));
}

static void as_many_workers_as_the_processors_keep_busy(void)
{
    static const struct {
        unsigned processors, workers, limited;
    } right[] = {{1u, 8u, 2u}, {2u, 8u, 3u}, {3u, 8u, 4u}, {7u, 8u, 8u}, {8u, 10u, 9u}, {16u, 20u, 17u}, {51u, 63u, 52u}, {52u, 64u, 53u}, {63u, 64u, 64u}, {64u, 64u, 64u}, {65536u, 64u, 64u}};
    for (size_t i = 0u; i < sizeof right / sizeof *right; i++)
        CHECK(server_workers(right[i].processors, 0) == right[i].workers && server_workers(right[i].processors, 1) == right[i].limited);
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
    struct wm_params wp = {1700000000, 1700000060, 1700000000, 60u, 1u, 1u, 0};
    struct wm_tmp_factory tf = {srv_open_tmp, NULL};
    struct gpt2_writer *w = NULL;
    if (gpt2_writer_start_timed(f, 2u, 0u, &wp, &tf, 1u << 20, &w) != BUILD_OK) {
        fclose(f);
        return NULL;
    }
    if (gpt2_writer_push_timed(w, geo_code(100u, 100u), wp.t_min) != BUILD_OK ||
        gpt2_writer_push_timed(w, geo_code(200u, 200u), wp.t_max) != BUILD_OK) {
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

    /* 4. server_tile_should_downgrade & server_head_downgrade: mid-render ctime-only downgrade. */
    CHECK(server_tile_should_downgrade(1, 200, 1u, 2u, 0, 0) == 1);
    CHECK(server_tile_should_downgrade(1, 304, 1u, 2u, 0, 0) == 1);
    CHECK(server_tile_should_downgrade(0, 200, 1u, 2u, 0, 0) == 0); /* not immutable */
    CHECK(server_tile_should_downgrade(1, 500, 1u, 2u, 0, 0) == 0); /* error response */
    CHECK(server_tile_should_downgrade(1, 200, 2u, 2u, 0, 0) == 0); /* same generation */
    CHECK(server_tile_should_downgrade(1, 200, 1u, 2u, 1, 0) == 0); /* corrupt fails closed to 500 instead */
    CHECK(server_tile_should_downgrade(1, 200, 1u, 2u, 0, 1) == 0); /* mutated fails closed to 500 instead */

    /* Of a head that is taken back, only Cache-Control changes: every other byte stays, wherever that line is. */
    static const char *const firsts[] = {"HTTP/1.1 304 Not Modified\r\nDate: Fri, 18 Dec 2026 12:00:00 GMT\r\n",
                                         "HTTP/1.1 200 OK\r\nDate: Fri, 18 Dec 2026 12:00:00 GMT\r\nContent-Type: image/png\r\nContent-Length: 4321\r\n"
                                         "Connection: keep-alive\r\nKeep-Alive: timeout=2, max=99\r\nX-Points: 98765\r\n"
                                         "ETag: \"0123456789abcdef-fedcba9876543210\"\r\n"};
    static const char *const lasts[] = {"\r\n", "Server-Timing: q;dur=0.123, reads;desc=\"7\"\r\nX-Snapshot: 0123\r\n\r\n"};
    static const char *const kept[] = {"private, max-age=31536000, immutable", "public, max-age=31536000, immutable"};
    for (unsigned i = 0u; i < 8u; i++) {
        const char *const first = firsts[i & 1u], *const last = lasts[i >> 1 & 1u];
        char hdr[512], want[512];
        const int before = snprintf(hdr, sizeof hdr, "%sCache-Control: %s\r\n%s", first, kept[i >> 2], last);
        const int after = snprintf(want, sizeof want, "%sCache-Control: private, no-cache\r\n%s", first, last);
        CHECK(before > 0 && before < (int)sizeof hdr && after > 0 && after < before);
        CHECK_EQ_U64((uint64_t)after, server_head_downgrade(hdr, (size_t)before));
        CHECK(memcmp(hdr, want, (size_t)after) == 0);
        /* What is short already isn't made longer: the head is changed where it lies. */
        CHECK_EQ_U64((uint64_t)after, server_head_downgrade(hdr, (size_t)after));
        CHECK(memcmp(hdr, want, (size_t)after) == 0);
    }

    /* A head without such a line stays as it is, also one that ends in the middle of it. */
    static const char *const others[] = {"HTTP/1.1 200 OK\r\nX-Points: 1\r\n\r\n", "HTTP/1.1 409 Conflict\r\nCache-Control: no-store\r\n\r\n", "HTTP/1.1 200 OK\r\nCache-Control: ",
                                         "HTTP/1.1 200 OK\r\nCache-Control: private, max-age=31536000, immutable", "\r\n", ""};
    for (size_t i = 0u; i < sizeof others / sizeof others[0]; i++) {
        const size_t n = strlen(others[i]);
        char *const hdr = malloc(n + 1u); /* exactly as large, so that ASan sees a look beyond its end */
        CHECK(hdr != NULL);
        memcpy(hdr, others[i], n);
        const size_t left = server_head_downgrade(hdr, n);
        const int same = left == n && memcmp(hdr, others[i], n) == 0;
        free(hdr);
        CHECK(same);
    }
}

static void the_page_and_the_help_come_out_of_the_program(void)
{
    char *all = unpack(www_packed, www_packed_size, www_size);
    CHECK(all != NULL && strlen(all) == www_size); /* only text */
    size_t at = www_help_size, seen = 0u;
    for (size_t i = 0u; i < www_file_count; i++) {
        const struct www_file *f = &www_files[i];
        CHECK(f->at == at && f->size > 1000u && f->etag[0] == '"' && f->etag[strlen(f->etag) - 1u] == '"');
        at += f->size;
        if (strcmp(f->path, "/") == 0) {
            const char *script = strstr(all + f->at, "src=\"/app.js\"");
            CHECK(strncmp(all + f->at, "<!doctype html>", 15) == 0 && script != NULL && script < all + at);
            seen++;
        }
    }
    CHECK(at == www_size && seen == 1u && www_help_size > 5000u);

    /* The help alone, which `gpstiles help` takes out: the same beginning, and it ends there. */
    char *help = unpack(www_packed, www_packed_size, www_help_size);
    CHECK(help != NULL && strlen(help) == www_help_size && memcmp(help, all, www_help_size) == 0);
    free(help);

    /* Damaged or cut, it gives other bytes, but reads and writes nothing else. */
    unsigned char *wrong = malloc(www_packed_size);
    CHECK(wrong != NULL);
    memcpy(wrong, www_packed, www_packed_size);
    wrong[10] ^= 1u;
    for (size_t size = 0u; size <= www_packed_size; size = size * 40u + 3u) {
        unsigned char *cut = malloc(size + 1u); /* nothing behind its last byte is ours, so that a sanitizer sees who reads on */
        CHECK(cut != NULL);
        memcpy(cut + 1, wrong, size);
        char *text = unpack(cut + 1, size, 20000u);
        CHECK(text != NULL && text[20000] == '\0' && memcmp(text, all, 20000u) != 0);
        free(text);
        free(cut);
    }
    free(wrong);
    free(all);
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

/* ?where=, ?of=, ?by=, ?every= and ?include_values=: what a route holds of them, and what is wrong with a request. */
static void server_route_reads_questions_about_values(void)
{
    size_t size = 0u;
    unsigned char *const bytes = srv_make_timed_ds(&size);
    CHECK(bytes != NULL);
    struct dataset ds[2];
    memset(ds, 0, sizeof ds);
    strcpy(ds[0].id, "timed");
    CHECK(tilefile_check(bytes, size, &ds[0].file) == TILEFILE_OK);
    unsigned char v1[BUILD_HEADER_SIZE + 8] = {0};
    struct build_header h;
    memset(&h, 0, sizeof h);
    h.count = 1u;
    h.max_x = h.max_y = h.view_max_x = h.view_max_y = UINT32_MAX;
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++)
        h.max_pixel_count[z] = 1u;
    build_encode_header(&h, v1);
    strcpy(ds[1].id, "untimed");
    CHECK(tilefile_check(v1, sizeof v1, &ds[1].file) == TILEFILE_OK);

#define API "/api/datasets/timed/"
    static const struct {
        const char *target;
        enum route_kind kind;
        const char *where, *of, *by;
        uint64_t every;
        int csv, everywhere;
    } good[] = {
        {API "values", ROUTE_VALUES, NULL, "", "", 0u, 0, 1},
        {API "values?of=speed", ROUTE_VALUES, NULL, "speed", "", 0u, 0, 1},
        {API "values?of=speed&by=type&format=csv", ROUTE_VALUES, NULL, "speed", "type", 0u, 1, 1},
        {API "values?every=86400&t0=1&t1=2&format=json", ROUTE_VALUES, NULL, "", "", 86400u, 0, 1},
        {API "values?bbox=0,0,1,1&where=type:Tanker,Cargo%3Bspeed:0.5..12", ROUTE_VALUES, "type:Tanker,Cargo;speed:0.5..12", "", "", 0u, 0, 0},
        {API "count?bbox=0,0,1,1&where=type:Pilot%2C+small%2B", ROUTE_COUNT, "type:Pilot, small+", "", "", 0u, 0, 0},
        {API "count?bbox=0,0,1,1&where=", ROUTE_COUNT, "", "", "", 0u, 0, 0},
        {API "export.csv?bbox=0,0,1,1&where=a:1&include_values=1", ROUTE_EXPORT, "a:1", "", "", 0u, 0, 0},
        {"/tiles/timed/0/0/0.png?where=a:1&max=9", ROUTE_TILE, "a:1", "", "", 0u, 0, 0},
        {"/tiles/timed/0/0/0.counts?where=a:1&of=an_average_name_of_32_characters", ROUTE_TILE, "a:1", "an_average_name_of_32_characters", "", 0u, 0, 0},
    };
    for (size_t i = 0u; i < sizeof good / sizeof *good; i++) {
        const struct route r = server_route("GET", good[i].target, ds, 2, g_poly_text);
        CHECK(r.kind == good[i].kind && r.dataset == &ds[0]);
        CHECK((r.where == NULL) == (good[i].where == NULL) && (r.where == NULL || strcmp(r.where, good[i].where) == 0));
        CHECK(strcmp(r.of, good[i].of) == 0 && strcmp(r.by, good[i].by) == 0 && r.every == good[i].every);
        CHECK((r.format == ZONAL_CSV) == good[i].csv && r.include_values == (r.kind == ROUTE_EXPORT));
        CHECK(!good[i].everywhere || (r.has_poly == 0 && r.box.x0 == 0u && r.box.y0 == 0u && r.box.x1 == UINT32_MAX && r.box.y1 == UINT32_MAX));
    }

    /* A polygon and conditions don't take each other's room. */
    struct route r = server_route("GET", API "count?where=type:Tanker&poly=-1,0,1,0,0,1", ds, 2, g_poly_text);
    CHECK(r.kind == ROUTE_COUNT && r.has_poly == 1 && strcmp(r.poly_text, "-1,0,1,0,0,1") == 0 && strcmp(r.where, "type:Tanker") == 0);

    static const struct {
        const char *target, *message;
    } bad[] = {
        {API "values?bins=64", "unknown parameter: values takes bbox or poly, of, by, limit or every, where, t0, t1, format, snapshot"},
        {API "values?of=", "of and by must each be one column's name"},
        {API "values?by=", "of and by must each be one column's name"},
        {API "values?of=a&of=b", "of and by must each be one column's name"},
        {API "values?by=a&by=b", "of and by must each be one column's name"},
        {API "values?of=an_average_name_of_33_characters_", "of and by must each be one column's name"},
        {API "values?by=an_average_name_of_33_characters_", "of and by must each be one column's name"},
        {API "values?every=0", "every must be a whole number of seconds"},
        {API "values?every=1&every=1", "every must be a whole number of seconds"},
        {API "values?format=gpzone", "format must be json or csv"},
        {API "values?format=csv&format=csv", "format must be json or csv"},
        {API "values?bbox=0,0,1,1&poly=0,0,1,0,0,1", "specify only one of bbox or poly"},
        {API "values?t0=1", "t0 and t1 must both be set"},
        {API "values?snapshot=", "snapshot must be a version (v) from /api/datasets"},
        {API "count?bbox=0,0,1,1&where=a:1&where=a:1", "where is given more than once"},
        {API "count?bbox=0,0,1,1&where=%4", "where has a bad %-escape"},
        {API "count?bbox=0,0,1,1&of=a", "unknown parameter: count takes bbox or poly and optional t0, t1, where, snapshot"},
        {API "count?bbox=0,0,1,1&wher=a:1", "unknown parameter: count takes bbox or poly and optional t0, t1, where, snapshot"}, /* nearly right, and the answer would be that for all points */
        {API "count?bbox=0,0,1,1&wheres=a:1", "unknown parameter: count takes bbox or poly and optional t0, t1, where, snapshot"},
        {API "export.csv?bbox=0,0,1,1&include_values=2", "include_values must be 0 or 1"},
        {API "export.csv?bbox=0,0,1,1&include_values=1&include_values=1", "include_values is given more than once"},
        {API "export.csv?bbox=0,0,1,1&include_values=%1", "include_values has a bad %-escape"},
        {"/tiles/timed/0/0/0.png?of=a", "unknown parameter: tile takes optional t0, t1, t0b, t1b, max, where, v"},
        {"/tiles/timed/0/0/0.counts?by=a", "counts tiles take optional t0, t1, where, of, v"},
        {"/tiles/timed/0/0/0.counts?of=", "of and by must each be one column's name"},
        {"/api/datasets/untimed/values?every=60", "dataset has no time index"},
        {"/api/datasets/untimed/values?snapshot=1", "dataset has no version (v)"},
    };
    for (size_t i = 0u; i < sizeof bad / sizeof *bad; i++) {
        r = server_route("GET", bad[i].target, ds, 2, g_poly_text);
        CHECK(r.kind == ROUTE_BAD_REQUEST && strcmp(r.message, bad[i].message) == 0);
    }
    CHECK(server_route("GET", API "histogram?bbox=0,0,1,1&bins=64&where=a:1", ds, 2, g_poly_text).kind == ROUTE_BAD_REQUEST);
    CHECK(server_route("GET", API "count?bbox=0,0,1,1&where=a:1", ds, 2, NULL).kind == ROUTE_BAD_REQUEST);
    CHECK(server_route("POST", API "values", ds, 2, g_poly_text).kind == ROUTE_BAD_METHOD);

    /* 1000 bytes, decoded, are taken, and one more isn't. */
    static char url[4096];
    const size_t at = (size_t)snprintf(url, sizeof url, API "count?bbox=0,0,1,1&where=");
    for (size_t i = 0u; i < 1000u; i++)
        memcpy(url + at + 3u * i, "%61", 4u);
    r = server_route("GET", url, ds, 2, g_poly_text);
    CHECK(r.kind == ROUTE_COUNT && strlen(r.where) == 1000u && strspn(r.where, "a") == 1000u);
    memcpy(url + at + 3000u, "a", 2u);
    r = server_route("GET", url, ds, 2, g_poly_text);
    CHECK(r.kind == ROUTE_BAD_REQUEST && strcmp(r.message, "where is too long (1000 bytes at most)") == 0);
#undef API
    tilefile_close(&ds[0].file);
    tilefile_close(&ds[1].file);
    free(bytes);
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
    {"whoever_takes_long_waits_behind_the_others",
     "tiles that wait behind counts although nobody may count now, short counts behind long ones, a number of waiting counts that is wrong after one of them has gone, or a count that takes all places that there are for what takes long, so that no tile gets one (steps 27 and 52)",
     whoever_takes_long_waits_behind_the_others},
    {"who_has_to_hurry",
     "an answer that counts as unread when it has only just begun, or although its client reads as fast as it has to; one that doesn't count although its client is far behind; or a place that is given to whoever asks for the same once more (step 52)", who_has_to_hurry},
    {"as_many_workers_as_the_processors_keep_busy",
     "eight workers on a machine with 64 processors, more of them than there is room for, or as many as the machine has processors in a container that may use only a few (step 52)",
     as_many_workers_as_the_processors_keep_busy},
    {"server_route_histogram_parser_validates_bbox_bins_and_rejects_time",
     "/histogram accepting unsupported/missing/duplicate bins, unknown t0/t1/limit params, untimed datasets, or POST (step 28)",
     server_route_histogram_parser_validates_bbox_bins_and_rejects_time},
    {"server_route_tile_parser_validates_max_v_and_rejects_unknown_params",
     "/tiles accepting invalid ?max=0/overflow/non-canonical or invalid ?v= or silently ignoring unknown params like ?mx=5 (step 28)",
     server_route_tile_parser_validates_max_v_and_rejects_unknown_params},
    {"tile_etag_ex_and_dataset_vtag_fold_max_and_rotate_deterministically",
     "server_tile_etag_ex drifting from Step 27 when has_max=0, omitting ?max=N from ETag, or server_dataset_vtag failing format/rotation checks (step 28)",
     tile_etag_ex_and_dataset_vtag_fold_max_and_rotate_deterministically},
    {"the_page_and_the_help_come_out_of_the_program",
     "a page or a help that comes out of the program's packed bytes cut, shifted or mixed up, or an unpacker that reads or writes outside when they are damaged (step 48)",
     the_page_and_the_help_come_out_of_the_program},
    {"server_route_poly_selection_and_422_size_cap",
     "?poly= accepted with bbox, duplicate poly, encoded NUL, >3199B returning 400 instead of 422, poly accepted on hotspots/tiles, or POST bypassing 405 (step 37)",
     server_route_poly_selection_and_422_size_cap},
    {"server_route_reads_questions_about_values",
     "a condition cut off, mixed up with the polygon's text, or left out without a word; a column's name that is taken for another one; /values that means only a part of the world (step 50)",
     server_route_reads_questions_about_values},
};
const size_t server_cases_count = sizeof server_cases / sizeof server_cases[0];
