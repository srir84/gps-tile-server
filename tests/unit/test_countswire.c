/* Unit tests for GPSCNT1 counts wire codec, .counts & TileJSON routing, ETag separation, and
 * --allow-frame-origin CSP validation (step 33). */
#include "suites.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "countswire.h"
#include "server.h"

static char g_poly_text[SERVER_MAX_POLY_TEXT + 1]; /* where server_route() puts a decoded ?poly= */

static void put_le32_t(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

static void put_le64_t(unsigned char *p, uint64_t v)
{
    for (unsigned k = 0u; k < 8u; k++)
        p[k] = (unsigned char)(v >> (8u * k));
}

static void repair_hdr_crc_t(unsigned char *buf)
{
    put_le32_t(buf + 76u, (uint32_t)crc32(0u, buf, 76u));
}

static unsigned char *make_custom_wire(uint8_t codec, uint8_t z, uint32_t x, uint32_t y, uint8_t flags, int64_t t0,
                                       int64_t t1, uint64_t points, uint64_t max_cell, const unsigned char *raw,
                                       uint32_t raw_len, const unsigned char *body, uint32_t body_len, size_t *out_len)
{
    unsigned char *buf = calloc(1u, COUNTSWIRE_HEADER_SIZE + (size_t)body_len);
    if (buf == NULL)
        return NULL;
    memcpy(buf, COUNTSWIRE_MAGIC, 8u);
    buf[8] = (unsigned char)COUNTSWIRE_HEADER_SIZE;
    buf[10] = COUNTSWIRE_CELL_ORDER_MORTON;
    buf[11] = codec;
    buf[12] = z;
    buf[13] = flags;
    put_le32_t(buf + 16u, x);
    put_le32_t(buf + 20u, y);
    put_le64_t(buf + 24u, (uint64_t)t0);
    put_le64_t(buf + 32u, (uint64_t)t1);
    put_le64_t(buf + 40u, points);
    put_le64_t(buf + 48u, max_cell);
    put_le32_t(buf + 56u, raw_len);
    put_le32_t(buf + 60u, raw != NULL ? (uint32_t)crc32(0u, raw, (uInt)raw_len) : 0u);
    put_le32_t(buf + 64u, body_len);
    if (body_len > 0u && body != NULL)
        memcpy(buf + COUNTSWIRE_HEADER_SIZE, body, body_len);
    repair_hdr_crc_t(buf);
    *out_len = COUNTSWIRE_HEADER_SIZE + (size_t)body_len;
    return buf;
}

static void countswire_roundtrip_threshold_and_bounds(void)
{
    uint64_t *grid = calloc(COUNTSWIRE_PIXELS, sizeof *grid);
    uint64_t *dec = calloc(COUNTSWIRE_PIXELS, sizeof *dec);
    CHECK(grid != NULL && dec != NULL);

    /* Exact deterministic codec threshold boundary: raw_len == 64 -> codec=0; raw_len == 65 -> codec=1!
     * Put N single-byte counts (value 1 -> token 0x02, 1 byte) at Morton cells 0..N-1 followed by
     * one 3-byte trailing zero-run ((65536 - N) << 1 | 1, which is 3 bytes for N <= 57343):
     * raw_len = N + 3. So N = 61 gives raw_len = 64 (codec 0), N = 62 gives raw_len = 65 (codec 1)! */
    for (unsigned n = 61u; n <= 62u; n++) {
        memset(grid, 0, COUNTSWIRE_PIXELS * sizeof *grid);
        for (uint32_t c = 0u; c < n; c++) {
            uint32_t x = c & 0x5555u;
            x = (x | (x >> 1)) & 0x3333u;
            x = (x | (x >> 2)) & 0x0F0Fu;
            x = (x | (x >> 4)) & 0x00FFu;
            uint32_t y = (c >> 1) & 0x5555u;
            y = (y | (y >> 1)) & 0x3333u;
            y = (y | (y >> 2)) & 0x0F0Fu;
            y = (y | (y >> 4)) & 0x00FFu;
            grid[y * 256u + x] = 1u;
        }
        unsigned char *wire = NULL;
        size_t wlen = 0u;
        CHECK(counts_wire_encode(grid, 5u, 11u, 19u, 0, 0, 0, &wire, &wlen) == 0);
        struct countswire_header hdr;
        CHECK(counts_wire_decode(wire, wlen, &hdr, dec) == 0);
        CHECK(hdr.raw_len == n + 3u);
        CHECK(hdr.codec == (n == 61u ? 0u : 1u));
        CHECK_EQ_U64(n, hdr.points);
        CHECK_EQ_U64(1u, hdr.max_cell);
        CHECK(memcmp(grid, dec, COUNTSWIRE_PIXELS * sizeof *grid) == 0);
        free(wire);
    }

    /* Dense 65,536-pixel tile with varied counts + timed bounds. */
    uint64_t sum = 0u, mx = 0u;
    for (size_t i = 0u; i < COUNTSWIRE_PIXELS; i++) {
        uint64_t v = (uint64_t)((i * 37u) % 5000u) + 1u;
        grid[i] = v;
        sum += v;
        if (v > mx)
            mx = v;
    }
    unsigned char *dense = NULL;
    size_t dlen = 0u;
    CHECK(counts_wire_encode(grid, 24u, 16777215u, 0u, 1, INT64_MIN, INT64_MAX, &dense, &dlen) == 0);
    struct countswire_header dhdr;
    CHECK(counts_wire_decode(dense, dlen, &dhdr, dec) == 0);
    CHECK(dhdr.codec == 1u && dhdr.z == 24u && dhdr.x == 16777215u && dhdr.y == 0u);
    CHECK(dhdr.flags == 1u && dhdr.t0 == INT64_MIN && dhdr.t1 == INT64_MAX);
    CHECK_EQ_U64(sum, dhdr.points);
    CHECK_EQ_U64(mx, dhdr.max_cell);
    CHECK(memcmp(grid, dec, COUNTSWIRE_PIXELS * sizeof *grid) == 0);
    free(dense);

    /* Reject invalid geometry, t0 > t1, cell value > (UINT64_MAX >> 1), and uint64 sum overflow. */
    memset(grid, 0, COUNTSWIRE_PIXELS * sizeof *grid);
    unsigned char *bad = NULL;
    size_t blen = 0u;
    CHECK(counts_wire_encode(grid, 25u, 0u, 0u, 0, 0, 0, &bad, &blen) == -1);
    CHECK(counts_wire_encode(grid, 2u, 4u, 0u, 0, 0, 0, &bad, &blen) == -1);
    CHECK(counts_wire_encode(grid, 2u, 0u, 4u, 0, 0, 0, &bad, &blen) == -1);
    CHECK(counts_wire_encode(grid, 0u, 0u, 0u, 1, 100, 50, &bad, &blen) == -1);
    grid[0] = (UINT64_MAX >> 1) + 1u;
    CHECK(counts_wire_encode(grid, 0u, 0u, 0u, 0, 0, 0, &bad, &blen) == -1);
    grid[0] = UINT64_C(1) << 62;
    grid[1] = UINT64_C(1) << 62;
    grid[2] = UINT64_C(1) << 62;
    grid[3] = UINT64_C(1) << 62; /* sum == 2^64 overflows uint64_t */
    CHECK(counts_wire_encode(grid, 0u, 0u, 0u, 0, 0, 0, &bad, &blen) == -1);

    free(grid);
    free(dec);
}

static void countswire_decode_rejects_all_invalid_wire_cases(void)
{
    static const unsigned char empty_tok[3] = {0x81u, 0x80u, 0x08u};
    static const unsigned char one_tok[4] = {0x02u, 0xFFu, 0xFFu, 0x07u};
    struct countswire_header hdr;
    size_t wlen = 0u;
    unsigned char *w = NULL;

    /* 1. points mismatch & max_cell mismatch */
    w = make_custom_wire(0u, 0u, 0u, 0u, 0u, 0, 0, 2u, 1u, one_tok, 4u, one_tok, 4u, &wlen);
    CHECK(w != NULL && counts_wire_decode(w, wlen, &hdr, NULL) == -1);
    free(w);
    w = make_custom_wire(0u, 0u, 0u, 0u, 0u, 0, 0, 1u, 2u, one_tok, 4u, one_tok, 4u, &wlen);
    CHECK(w != NULL && counts_wire_decode(w, wlen, &hdr, NULL) == -1);
    free(w);

    /* 2. z > 24, x >= 2^z, y >= 2^z */
    w = make_custom_wire(0u, 25u, 0u, 0u, 0u, 0, 0, 0u, 0u, empty_tok, 3u, empty_tok, 3u, &wlen);
    CHECK(w != NULL && counts_wire_decode(w, wlen, &hdr, NULL) == -1);
    free(w);
    w = make_custom_wire(0u, 2u, 4u, 0u, 0u, 0, 0, 0u, 0u, empty_tok, 3u, empty_tok, 3u, &wlen);
    CHECK(w != NULL && counts_wire_decode(w, wlen, &hdr, NULL) == -1);
    free(w);
    w = make_custom_wire(0u, 2u, 0u, 4u, 0u, 0, 0, 0u, 0u, empty_tok, 3u, empty_tok, 3u, &wlen);
    CHECK(w != NULL && counts_wire_decode(w, wlen, &hdr, NULL) == -1);
    free(w);

    /* 3. Unknown flag bits, untimed non-zero t0/t1, timed t0 > t1 */
    w = make_custom_wire(0u, 0u, 0u, 0u, 2u, 0, 0, 0u, 0u, empty_tok, 3u, empty_tok, 3u, &wlen);
    CHECK(w != NULL && counts_wire_decode(w, wlen, &hdr, NULL) == -1);
    free(w);
    w = make_custom_wire(0u, 0u, 0u, 0u, 0u, 1, 0, 0u, 0u, empty_tok, 3u, empty_tok, 3u, &wlen);
    CHECK(w != NULL && counts_wire_decode(w, wlen, &hdr, NULL) == -1);
    free(w);
    w = make_custom_wire(0u, 0u, 0u, 0u, 0u, 0, 1, 0u, 0u, empty_tok, 3u, empty_tok, 3u, &wlen);
    CHECK(w != NULL && counts_wire_decode(w, wlen, &hdr, NULL) == -1);
    free(w);
    w = make_custom_wire(0u, 0u, 0u, 0u, 1u, 50, 49, 0u, 0u, empty_tok, 3u, empty_tok, 3u, &wlen);
    CHECK(w != NULL && counts_wire_decode(w, wlen, &hdr, NULL) == -1);
    free(w);

    /* 4. 10-byte LEB128 overflow (10th byte > 1), zero-run > 65536, count token at cell 65536 */
    static const unsigned char leb_ovf[13] = {0x80u, 0x80u, 0x80u, 0x80u, 0x80u, 0x80u, 0x80u,
                                              0x80u, 0x80u, 0x02u, 0xFFu, 0xFFu, 0x07u};
    w = make_custom_wire(0u, 0u, 0u, 0u, 0u, 0, 0, 0u, 0u, leb_ovf, 13u, leb_ovf, 13u, &wlen);
    CHECK(w != NULL && counts_wire_decode(w, wlen, &hdr, NULL) == -1);
    free(w);
    static const unsigned char zrun_ovf[3] = {0x83u, 0x80u, 0x08u}; /* (65537 << 1) | 1 */
    w = make_custom_wire(0u, 0u, 0u, 0u, 0u, 0, 0, 0u, 0u, zrun_ovf, 3u, zrun_ovf, 3u, &wlen);
    CHECK(w != NULL && counts_wire_decode(w, wlen, &hdr, NULL) == -1);
    free(w);
    static const unsigned char extra_cnt[4] = {0x81u, 0x80u, 0x08u, 0x02u}; /* 65536 zeros + count at cell 65536 */
    w = make_custom_wire(0u, 0u, 0u, 0u, 0u, 0, 0, 1u, 1u, extra_cnt, 4u, extra_cnt, 4u, &wlen);
    CHECK(w != NULL && counts_wire_decode(w, wlen, &hdr, NULL) == -1);
    free(w);

    /* 5. raw_len < 3, raw_len > 655360, body_len > COUNTSWIRE_MAX_BODY */
    static const unsigned char two_b[2] = {0x02u, 0x02u};
    w = make_custom_wire(0u, 0u, 0u, 0u, 0u, 0, 0, 2u, 1u, two_b, 2u, two_b, 2u, &wlen);
    CHECK(w != NULL && counts_wire_decode(w, wlen, &hdr, NULL) == -1);
    free(w);
    w = make_custom_wire(1u, 0u, 0u, 0u, 0u, 0, 0, 0u, 0u, NULL, COUNTSWIRE_MAX_RAW + 1u, empty_tok, 3u, &wlen);
    CHECK(w != NULL && counts_wire_decode(w, wlen, &hdr, NULL) == -1);
    free(w);
    unsigned char *big_body = calloc(1u, COUNTSWIRE_MAX_BODY + 1u);
    CHECK(big_body != NULL);
    w = make_custom_wire(1u, 0u, 0u, 0u, 0u, 0, 0, 0u, 0u, NULL, 65u, big_body, COUNTSWIRE_MAX_BODY + 1u, &wlen);
    free(big_body);
    CHECK(w != NULL && counts_wire_decode(w, wlen, &hdr, NULL) == -1);
    free(w);

    /* 6. Non-canonical tokens INSIDE a valid codec=1 zlib body (overlong LEB128 + adjacent zero-run) */
    unsigned char bad_zraw[70];
    for (size_t i = 0u; i < 62u; i++)
        bad_zraw[i] = 0x02u; /* 62 cells of count 1 */
    bad_zraw[62] = 0x82u;
    bad_zraw[63] = 0x00u; /* overlong LEB128 for cell 62 (count 1) */
    /* trailing zero-run for 65536 - 63 = 65473 -> (65473 << 1) | 1 = 130947 = 0x1FF83 -> 83 ff 07 */
    bad_zraw[64] = 0x83u;
    bad_zraw[65] = 0xFFu;
    bad_zraw[66] = 0x07u;
    uLongf clen = compressBound(67u);
    unsigned char *cbuf = malloc(clen);
    CHECK(cbuf != NULL && compress2(cbuf, &clen, bad_zraw, 67u, 6) == Z_OK);
    w = make_custom_wire(1u, 0u, 0u, 0u, 0u, 0, 0, 63u, 1u, bad_zraw, 67u, cbuf, (uint32_t)clen, &wlen);
    free(cbuf);
    CHECK(w != NULL && counts_wire_decode(w, wlen, &hdr, NULL) == -1);
    free(w);

    /* 7. Valid codec=1 zlib stream for a 66-byte raw stream padded via Z_SYNC_FLUSH (> compressBound(66),
     *    still <= 1 MiB) MUST BE ACCEPTED uniformly by C and Python (spec fixed 1 MiB cap)! */
    unsigned char raw65[66];
    for (size_t i = 0u; i < 63u; i++)
        raw65[i] = 0x02u;
    raw65[63] = 0x83u;
    raw65[64] = 0xFFu;
    raw65[65] = 0x07u; /* 65473 zeros -> total 65536 cells, raw_len=66 > 64 -> codec=1 */
    unsigned char *padded_z = malloc(16384u);
    CHECK(padded_z != NULL);
    z_stream zs;
    memset(&zs, 0, sizeof zs);
    CHECK(deflateInit(&zs, 0) == Z_OK);
    zs.next_out = padded_z;
    zs.avail_out = 16384u;
    for (size_t i = 0u; i < 66u; i++) {
        zs.next_in = &raw65[i];
        zs.avail_in = 1u;
        CHECK(deflate(&zs, i == 65u ? Z_FINISH : Z_SYNC_FLUSH) != Z_STREAM_ERROR);
    }
    uint32_t pz_len = (uint32_t)zs.total_out;
    deflateEnd(&zs);
    CHECK(pz_len > (uint32_t)compressBound(66u) && pz_len <= COUNTSWIRE_MAX_BODY);
    w = make_custom_wire(1u, 0u, 0u, 0u, 0u, 0, 0, 63u, 1u, raw65, 66u, padded_z, pz_len, &wlen);
    free(padded_z);
    CHECK(w != NULL && counts_wire_decode(w, wlen, &hdr, NULL) == 0 && hdr.points == 63u && hdr.max_cell == 1u);
    free(w);
}

static void counts_tilejson_routing_etag_and_frame_origin(void)
{
    struct dataset ds[1];
    memset(ds, 0, sizeof ds);
    strcpy(ds[0].id, "demo");
    ds[0].file.format = TILEFILE_FORMAT_V2;

    /* .png vs .counts routing and query allowlist */
    struct route rp = server_route("GET", "/tiles/demo/3/4/5.png?max=100", ds, 1u, g_poly_text);
    CHECK(rp.kind == ROUTE_TILE && rp.tile_fmt == 0u && rp.has_max == 1 && rp.max_scale == 100u);

    struct route rc = server_route("GET", "/tiles/demo/3/4/5.counts?v=0123456789abcdef0123456789abcdef", ds, 1u, g_poly_text);
    CHECK(rc.kind == ROUTE_TILE && rc.tile_fmt == 1u && rc.zoom == 3u && rc.x == 4u && rc.y == 5u && rc.has_v == 1);

    struct route rbad_max = server_route("GET", "/tiles/demo/3/4/5.counts?max=10", ds, 1u, g_poly_text);
    CHECK(rbad_max.kind == ROUTE_BAD_REQUEST);
    struct route rbad_diff = server_route("GET", "/tiles/demo/3/4/5.counts?t0=1&t1=2&t0b=3&t1b=4", ds, 1u, g_poly_text);
    CHECK(rbad_diff.kind == ROUTE_BAD_REQUEST);

    /* TileJSON routing: clean OK, any query string (even bare '?') -> 400, unknown id -> 404 */
    struct route tj = server_route("GET", "/api/datasets/demo/tilejson.json", ds, 1u, g_poly_text);
    CHECK(tj.kind == ROUTE_TILEJSON && tj.dataset == &ds[0]);
    CHECK(server_route("HEAD", "/api/datasets/demo/tilejson.json", ds, 1u, g_poly_text).kind == ROUTE_TILEJSON);
    CHECK(server_route("GET", "/api/datasets/demo/tilejson.json?foo=1", ds, 1u, g_poly_text).kind == ROUTE_BAD_REQUEST);
    CHECK(server_route("GET", "/api/datasets/demo/tilejson.json?", ds, 1u, g_poly_text).kind == ROUTE_BAD_REQUEST);
    CHECK(server_route("GET", "/api/datasets/nope/tilejson.json", ds, 1u, g_poly_text).kind == ROUTE_NOT_FOUND);

    /* ETag separation: PNG 'T' stays byte-identical to server_tile_etag_ex; counts 'C' is distinct */
    char et_old[SERVER_ETAG_SIZE], et_png[SERVER_ETAG_SIZE], et_cnt[SERVER_ETAG_SIZE];
    uint64_t h1a = 0u, h2a = 0u, h1b = 0u, h2b = 0u, h1c = 0u, h2c = 0u;
    server_tile_etag_ex("demo", 0x1111u, 0x2222u, 0x3333u, 0x4444u, 4u, 7u, 9u, 1, 100, 200, 0, 0u, et_old, &h1a, &h2a);
    server_tile_etag_fmt("demo", 0x1111u, 0x2222u, 0x3333u, 0x4444u, 0u, 4u, 7u, 9u, 1, 100, 200, 0, 0u, et_png, &h1b,
                         &h2b);
    server_tile_etag_fmt("demo", 0x1111u, 0x2222u, 0x3333u, 0x4444u, 1u, 4u, 7u, 9u, 1, 100, 200, 0, 0u, et_cnt, &h1c,
                         &h2c);
    CHECK(strcmp(et_old, et_png) == 0 && h1a == h1b && h2a == h2b);
    CHECK(strcmp(et_png, et_cnt) != 0 && (h1b != h1c || h2b != h2c));

    /* --allow-frame-origin strict CSP3 host-source validation (no bracketed IPv6, no leading-zero ports) */
    CHECK(server_valid_frame_origin("http://127.0.0.1:8888") == 1);
    CHECK(server_valid_frame_origin("http://localhost:8888") == 1);
    CHECK(server_valid_frame_origin("https://notebooks.example.com") == 1);
    CHECK(server_valid_frame_origin("http://localhost") == 1);
    CHECK(server_valid_frame_origin("http://[::1]:8888") == 0);
    CHECK(server_valid_frame_origin("http://[:]") == 0);
    CHECK(server_valid_frame_origin("http://localhost:00080") == 0);
    CHECK(server_valid_frame_origin("*") == 0);
    CHECK(server_valid_frame_origin("'self'") == 0);
    CHECK(server_valid_frame_origin("http://localhost:8888/") == 0);
    CHECK(server_valid_frame_origin("http://localhost:8888; script-src *") == 0);
    CHECK(server_valid_frame_origin("http://localhost:0") == 0);
    CHECK(server_valid_frame_origin("http://localhost:70000") == 0);
    CHECK(server_valid_frame_origin("javascript:alert(1)") == 0);
    CHECK(server_valid_frame_origin("ftp://example.com") == 0);
    CHECK(server_valid_frame_origin("http://") == 0);
    CHECK(server_valid_frame_origin("") == 0);
    CHECK(server_valid_frame_origin(NULL) == 0);

    /* Host header port range check (rejects :99999 and :00080 -> HTTP 403) */
    {
        static const char *const bad_hosts[] = {"127.0.0.1:99999", "127.0.0.1:00080", "localhost:0"};
        for (size_t i = 0u; i < sizeof bad_hosts / sizeof bad_hosts[0]; i++) {
            char req[256];
            int rn = snprintf(req, sizeof req, "GET /api/datasets/demo/tilejson.json HTTP/1.1\r\nHost: %s\r\n\r\n",
                              bad_hosts[i]);
            CHECK(rn > 0);
            struct server_head_state st = {.used = (size_t)rn};
            struct server_head_decision dec;
            server_head_decide(req, &st, ds, 1u, &dec);
            CHECK(dec.status == SERVER_HEAD_ERROR && dec.error_code == 403);
        }
    }

    /* Mid-render ctime downgrade preserves .counts Content-Type on 200 and downgrades Cache-Control on 200 & 304 */
    {
        char out[1024];
        size_t n200 = server_tile_downgrade_headers_ct(200, "application/vnd.gpstiles.counts",
                                                       "Thu, 01 Jan 1970 00:00:00 GMT", "Connection: keep-alive\r\n",
                                                       42u, 128u, "\"abc-def\"", out, sizeof out);
        CHECK(n200 > 0u);
        CHECK(strstr(out, "Content-Type: application/vnd.gpstiles.counts\r\n") != NULL);
        CHECK(strstr(out, "Cache-Control: private, no-cache\r\n") != NULL);
        CHECK(strstr(out, "X-Points: 42\r\n") != NULL);
        CHECK(strstr(out, "Content-Length: 128\r\n") != NULL);

        size_t n304 = server_tile_downgrade_headers_ct(304, "application/vnd.gpstiles.counts",
                                                       "Thu, 01 Jan 1970 00:00:00 GMT", "Connection: keep-alive\r\n",
                                                       42u, 128u, "\"abc-def\"", out, sizeof out);
        CHECK(n304 > 0u);
        CHECK(strstr(out, "HTTP/1.1 304 Not Modified\r\n") != NULL);
        CHECK(strstr(out, "Cache-Control: private, no-cache\r\n") != NULL);
        CHECK(strstr(out, "ETag: \"abc-def\"\r\n") != NULL);
    }
}

const struct check_case countswire_cases[] = {
    {"countswire_roundtrip_threshold_and_bounds",
     "GPSCNT1 encoder/decoder breaking the 64/65-byte deterministic zlib boundary, dense Morton permutation, 64-bit overflow guards, or int64 time bounds (step 33)",
     countswire_roundtrip_threshold_and_bounds},
    {"countswire_decode_rejects_all_invalid_wire_cases",
     "counts_wire_decode accepting points/max mismatches, bad geometry/flags/time, LEB128/zrun/cell overflows, raw/body caps, or non-canonical tokens inside zlib (step 33)",
     countswire_decode_rejects_all_invalid_wire_cases},
    {"counts_tilejson_routing_etag_and_frame_origin",
     "server_route accepting max/diff on .counts or query params on tilejson.json, PNG vs counts ETag colliding, Host port >65535 passing, ctime downgrade losing .counts MIME, or --allow-frame-origin accepting CSP injection (step 33)",
     counts_tilejson_routing_etag_and_frame_origin},
};
const size_t countswire_cases_count = sizeof countswire_cases / sizeof countswire_cases[0];
