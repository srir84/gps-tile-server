/* Unit tests for src/server.c ETag computation and RFC 9110 If-None-Match matching (TESTING.md §9, step 22). */
#include "suites.h"

#include <string.h>

#include "server.h"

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
    CHECK(server_route("GET", "/metrics", &none, 0).kind == ROUTE_METRICS);
    CHECK(server_route("HEAD", "/metrics", &none, 0).kind == ROUTE_METRICS);
    CHECK(server_route("POST", "/metrics", &none, 0).kind == ROUTE_BAD_METHOD);
    CHECK(server_route("GET", "/metrics/extra", &none, 0).kind == ROUTE_NOT_FOUND);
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
};
const size_t server_cases_count = sizeof server_cases / sizeof server_cases[0];
