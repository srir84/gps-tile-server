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

const struct check_case server_cases[] = {
    {"etag_compute_is_deterministic_and_sensitive_to_bytes_and_points",
     "non-deterministic ETag, missing byte sensitivity, or identical PNG bytes with different X-Points sharing an ETag (step 22)",
     etag_compute_is_deterministic_and_sensitive_to_bytes_and_points},
    {"etag_matches_follows_rfc9110_weak_comparison_rules",
     "broken If-None-Match parsing on W/ weak tags, comma lists, quoted commas, *, case-sensitive W/, or malformed headers (step 22)",
     etag_matches_follows_rfc9110_weak_comparison_rules},
};
const size_t server_cases_count = sizeof server_cases / sizeof server_cases[0];
