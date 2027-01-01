/* Unit tests for GPSCNT1 counts wire codec, .counts & TileJSON routing, ETag separation, and
 * --allow-frame-origin CSP validation (step 33). */
#include "suites.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "countswire.h"
#include "server.h"

static char g_poly_text[SERVER_TEXTS]; /* where server_route() puts a decoded ?poly= and ?where= */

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
    w = make_custom_wire(0u, 0u, 0u, 0u, 4u, 0, 0, 0u, 0u, empty_tok, 3u, empty_tok, 3u, &wlen);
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

/* Pixels with sums: every fourth has points, or all; many points and large sums among them. */
static void sums_come_back(void)
{
    enum { LAST = COUNTSWIRE_PIXELS };
    uint64_t *counts = calloc(LAST, 8u), *sums = calloc(LAST, 8u), *counts2 = calloc(LAST, 8u), *sums2 = calloc(LAST, 8u);
    CHECK(counts != NULL && sums != NULL && counts2 != NULL && sums2 != NULL);
    for (unsigned round = 0u; round < 40u; round++) {
        const unsigned sparse = round % 4u; /* 0: every pixel has points, 3: none */
        uint64_t points = 0u;
        for (size_t i = 0u; i < LAST; i++) {
            const uint64_t r = check_rand(), n = 1u + (r >> 8 & ((UINT64_C(1) << (r % 24u)) - 1u));
            counts[i] = sparse == 3u || (sparse != 0u && (r >> 40) % (sparse == 1u ? 4u : 5000u) != 0u) ? 0u : n;
            const uint64_t most = n * COUNTSWIRE_MAX_VALUE;
            sums[i] = (r >> 60) == 0u ? most : (r >> 60) == 1u ? 0u : check_rand() % (most >> (r >> 32 & 31u)); /* also where there are no points: nobody may read it */
            points += counts[i];
        }
        const struct countswire_sums with = {sums, round % 8u == 0u ? COUNTSWIRE_MAX_BASE : round % 8u == 1u ? -COUNTSWIRE_MAX_BASE : (int64_t)(check_rand() >> (1u + round % 3u * 31u)) - (INT64_C(1) << (62u - round % 3u * 31u)),
                                             (uint32_t)(check_rand() % 10u)};
        const int timed = (int)(round / 4u % 2u);
        unsigned char *file = NULL;
        size_t size = 0u;
        struct countswire_header h;
        CHECK(counts_wire_encode_sums(counts, &with, 7u, 100u, 27u, timed, timed ? -5 : 0, timed ? 99 : 0, &file, &size) == 0);
        CHECK(counts_wire_decode_sums(file, size, &h, counts2, sums2) == 0);
        CHECK(h.flags == (COUNTSWIRE_FLAG_SUMS | (timed ? COUNTSWIRE_FLAG_TIME : 0u)) && h.points == points && h.base == with.base && h.decimals == with.decimals);
        for (size_t i = 0u; i < LAST; i++)
            CHECK(counts2[i] == counts[i] && sums2[i] == (counts[i] != 0u ? sums[i] : 0u));
        CHECK(counts_wire_decode(file, size, &h, counts2) == 0 && counts_wire_decode_sums(file, size, NULL, NULL, NULL) == 0);
        CHECK(counts_wire_decode_sums(file, size - 1u, &h, counts2, sums2) == -1);
        free(file);
        /* The same counts without sums: they are said to be zero. */
        CHECK(counts_wire_encode(counts, 7u, 100u, 27u, 0, 0, 0, &file, &size) == 0);
        CHECK(counts_wire_decode_sums(file, size, &h, counts2, sums2) == 0 && h.flags == 0u && h.base == 0 && h.decimals == 0u);
        for (size_t i = 0u; i < LAST; i++)
            CHECK(counts2[i] == counts[i] && sums2[i] == 0u);
        free(file);
    }
    /* The largest numbers: counts of 47 bits and sums of 64. That takes more bytes than counts alone may have. */
    uint64_t points = 0u;
    for (size_t i = 0u; i < LAST; i++) {
        counts[i] = (UINT64_C(1) << 46) + (check_rand() >> 18);
        sums[i] = check_rand() | UINT64_C(1) << 63;
        points += counts[i];
    }
    unsigned char *file = NULL;
    size_t size = 0u;
    struct countswire_header h;
    const struct countswire_sums with = {sums, -1, 9u};
    CHECK(counts_wire_encode_sums(counts, &with, 0u, 0u, 0u, 0, 0, 0, &file, &size) == 0);
    CHECK(counts_wire_decode_sums(file, size, &h, counts2, sums2) == 0 && h.points == points && h.raw_len == LAST * 17u && h.raw_len > COUNTSWIRE_MAX_RAW);
    CHECK(memcmp(counts, counts2, LAST * 8u) == 0 && memcmp(sums, sums2, LAST * 8u) == 0);
    free(file);
    /* No file says what can't be: more than its points can add up to. */
    counts[5] = 3u;
    sums[5] = UINT64_C(3) * COUNTSWIRE_MAX_VALUE + 1u;
    CHECK(counts_wire_encode_sums(counts, &with, 0u, 0u, 0u, 0, 0, 0, &file, &size) == -1);
    sums[5]--;
    CHECK(counts_wire_encode_sums(counts, &with, 0u, 0u, 0u, 0, 0, 0, &file, &size) == 0 && counts_wire_decode_sums(file, size, &h, counts2, sums2) == 0 && sums2[5] == sums[5]);
    free(file);
    free(counts);
    free(sums);
    free(counts2);
    free(sums2);
}

/* A small file with sums, with a base and decimals. */
static int says_of_sums(const unsigned char *raw, uint32_t size, uint8_t flags, uint8_t decimals, uint64_t base, uint64_t points, uint64_t most)
{
    size_t n = 0u;
    unsigned char *w = make_custom_wire(0u, 0u, 0u, 0u, flags, 0, 0, points, most, raw, size, raw, size, &n);
    if (w == NULL)
        return -9;
    w[14] = decimals;
    put_le32_t(w + 68u, (uint32_t)base);
    put_le32_t(w + 72u, (uint32_t)(base >> 32));
    repair_hdr_crc_t(w);
    const int rc = counts_wire_decode_sums(w, n, NULL, NULL, NULL);
    free(w);
    return rc;
}

static void wrong_sums_are_refused(void)
{
    /* Pixel 0 has one point, pixel 1 two, all others none: 02 04, then 65,534 zeros as 131,069 = fd ff 07. */
    static const unsigned char none[] = {0x02, 0x04, 0xfd, 0xff, 0x07}, one[] = {0x02, 0x04, 0xfd, 0xff, 0x07, 0x05},
        right[] = {0x02, 0x04, 0xfd, 0xff, 0x07, 0x05, 0x00}, three[] = {0x02, 0x04, 0xfd, 0xff, 0x07, 0x05, 0x00, 0x00},
        overlong[] = {0x02, 0x04, 0xfd, 0xff, 0x07, 0x85, 0x00, 0x00}, most[] = {0x02, 0x04, 0xfd, 0xff, 0x07, 0xfe, 0xff, 0xff, 0xff, 0x0f, 0xfc, 0xff, 0xff, 0xff, 0x1f},
        more1[] = {0x02, 0x04, 0xfd, 0xff, 0x07, 0xff, 0xff, 0xff, 0xff, 0x0f, 0x00}, more2[] = {0x02, 0x04, 0xfd, 0xff, 0x07, 0x00, 0xfd, 0xff, 0xff, 0xff, 0x1f},
        endless[] = {0x02, 0x04, 0xfd, 0xff, 0x07, 0x00, 0x80}, empty[] = {0x81, 0x80, 0x08}, empty1[] = {0x81, 0x80, 0x08, 0x00};
    CHECK(says_of_sums(right, sizeof right, 2u, 0u, 0u, 3u, 2u) == 0);
    CHECK(says_of_sums(right, sizeof right, 2u, 9u, (uint64_t)-COUNTSWIRE_MAX_BASE, 3u, 2u) == 0);
    CHECK(says_of_sums(most, sizeof most, 2u, 0u, (uint64_t)COUNTSWIRE_MAX_BASE, 3u, 2u) == 0);
    CHECK(says_of_sums(empty, sizeof empty, 2u, 1u, 5u, 0u, 0u) == 0);
    /* a sum too few or too many, or written in too many bytes; more than so many points can have */
    CHECK(says_of_sums(none, sizeof none, 2u, 0u, 0u, 3u, 2u) == -1 && says_of_sums(one, sizeof one, 2u, 0u, 0u, 3u, 2u) == -1);
    CHECK(says_of_sums(three, sizeof three, 2u, 0u, 0u, 3u, 2u) == -1 && says_of_sums(empty1, sizeof empty1, 2u, 0u, 0u, 0u, 0u) == -1);
    CHECK(says_of_sums(overlong, sizeof overlong, 2u, 0u, 0u, 3u, 2u) == -1 && says_of_sums(endless, sizeof endless, 2u, 0u, 0u, 3u, 2u) == -1);
    CHECK(says_of_sums(more1, sizeof more1, 2u, 0u, 0u, 3u, 2u) == -1 && says_of_sums(more2, sizeof more2, 2u, 0u, 0u, 3u, 2u) == -1);
    /* what stands in the header: the points, the largest pixel, decimals, base; and all of it without the flag */
    CHECK(says_of_sums(right, sizeof right, 2u, 0u, 0u, 4u, 2u) == -1 && says_of_sums(right, sizeof right, 2u, 0u, 0u, 3u, 1u) == -1);
    CHECK(says_of_sums(right, sizeof right, 2u, 10u, 0u, 3u, 2u) == -1 && says_of_sums(right, sizeof right, 2u, 0u, (uint64_t)COUNTSWIRE_MAX_BASE + 1u, 3u, 2u) == -1 &&
          says_of_sums(right, sizeof right, 2u, 0u, (uint64_t)-COUNTSWIRE_MAX_BASE - 1u, 3u, 2u) == -1);
    CHECK(says_of_sums(right, sizeof right, 0u, 0u, 0u, 3u, 2u) == -1 && says_of_sums(none, sizeof none, 0u, 0u, 0u, 3u, 2u) == 0);
    CHECK(says_of_sums(none, sizeof none, 0u, 1u, 0u, 3u, 2u) == -1 && says_of_sums(none, sizeof none, 0u, 0u, 1u, 3u, 2u) == -1 && says_of_sums(none, sizeof none, 0u, 0u, UINT64_C(1) << 40, 3u, 2u) == -1);
    /* the reserved byte stays zero, with sums and without */
    for (uint8_t flags = 0u; flags <= 2u; flags = (uint8_t)(flags + 2u)) {
        const unsigned char *const raw = flags != 0u ? right : none;
        const uint32_t size = flags != 0u ? sizeof right : sizeof none;
        size_t n = 0u;
        unsigned char *w = make_custom_wire(0u, 0u, 0u, 0u, flags, 0, 0, 3u, 2u, raw, size, raw, size, &n);
        CHECK(w != NULL && counts_wire_decode_sums(w, n, NULL, NULL, NULL) == 0);
        w[15] = 1u;
        repair_hdr_crc_t(w);
        CHECK(counts_wire_decode_sums(w, n, NULL, NULL, NULL) == -1);
        free(w);
    }
    /* So many points could have sums of more than 64 bits. None is written, and none is read: 2^32 + 5 points in pixel 0, then 65,535 zeros, then the sum. */
    unsigned char wide_sum[] = {0x8a, 0x80, 0x80, 0x80, 0x20, 0xff, 0xff, 0x07, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01};
    const uint64_t many = (UINT64_C(1) << 32) + 5u;
    CHECK(says_of_sums(wide_sum, sizeof wide_sum, 2u, 0u, 0u, many, many) == 0);
    memset(wide_sum + 8, 0x80, 9u);
    wide_sum[17] = 0x02;
    CHECK(says_of_sums(wide_sum, sizeof wide_sum, 2u, 0u, 0u, many, many) == -1);
    /* Only a file with sums may have twice as many bytes: all pixels 1 point, their sums written in ten bytes each would be one, but no sum is so large. */
    for (uint8_t flags = 0u; flags <= 2u; flags = (uint8_t)(flags + 2u)) {
        const uint32_t bytes = COUNTSWIRE_MAX_RAW + 1u;
        unsigned char *raw = malloc(bytes), *z = malloc(compressBound(bytes));
        CHECK(raw != NULL && z != NULL);
        memset(raw, 0x02, bytes); /* 65,536 pixels with a point, then sums of 2: far too many of them */
        uLongf size = compressBound(bytes);
        CHECK(compress2(z, &size, raw, bytes, 1) == Z_OK);
        size_t n = 0u;
        unsigned char *w = make_custom_wire(1u, 0u, 0u, 0u, flags, 0, 0, COUNTSWIRE_PIXELS, 1u, raw, bytes, z, (uint32_t)size, &n);
        CHECK(w != NULL && counts_wire_decode_sums(w, n, NULL, NULL, NULL) == -1);
        free(w);
        size = compressBound(bytes);
        CHECK(compress2(z, &size, raw, COUNTSWIRE_PIXELS * 2u, 1) == Z_OK);
        w = make_custom_wire(1u, 0u, 0u, 0u, flags, 0, 0, COUNTSWIRE_PIXELS, 1u, raw, COUNTSWIRE_PIXELS * 2u, z, (uint32_t)size, &n);
        CHECK(w != NULL && counts_wire_decode_sums(w, n, NULL, NULL, NULL) == (flags == 2u ? 0 : -1));
        free(w);
        free(raw);
        free(z);
    }
}

/* A right tile whose body was made longer by empty blocks, five bytes each: up to 1 MiB, or 2 MiB with sums. */
static void bodies_have_a_limit(void)
{
    static const unsigned char empty_block[5] = {0x00u, 0x00u, 0x00u, 0xffu, 0xffu};
    for (uint8_t flags = 0u; flags <= COUNTSWIRE_FLAG_SUMS; flags = (uint8_t)(flags + COUNTSWIRE_FLAG_SUMS)) {
        const uint32_t most = COUNTSWIRE_MAX_BODY * (flags != 0u ? 2u : 1u);
        for (uint32_t body = most - 1u; body <= most + 1u; body++) {
            unsigned char raw[200];
            uint32_t points = 64u, n = 0u; /* so many pixels with one point, then none, then a 1 for each sum */
            do {
                points++;
                n = points * (flags != 0u ? 2u : 1u) + 3u;
            } while ((body - 11u - n) % 5u != 0u);
            const uint32_t gap = 2u * (COUNTSWIRE_PIXELS - points) + 1u;
            memset(raw, 0x02, sizeof raw);
            raw[points] = (unsigned char)(gap | 0x80u);
            raw[points + 1u] = (unsigned char)(gap >> 7 | 0x80u);
            raw[points + 2u] = (unsigned char)(gap >> 14);
            if (flags != 0u)
                memset(raw + points + 3u, 0x01, points);
            unsigned char *const z = malloc(body);
            CHECK(z != NULL && gap >> 14 != 0u && gap >> 21 == 0u);
            const uint32_t adler = (uint32_t)adler32(1u, raw, (uInt)n);
            uint32_t at = 2u;
            z[0] = 0x78u;
            z[1] = 0x01u;
            for (; at + 9u + n < body; at += 5u)
                memcpy(z + at, empty_block, 5u);
            const unsigned char last[5] = {0x01u, (unsigned char)n, 0x00u, (unsigned char)~n, 0xffu};
            memcpy(z + at, last, 5u);
            memcpy(z + at + 5u, raw, n);
            for (uint32_t k = 0u; k < 4u; k++)
                z[at + 5u + n + k] = (unsigned char)(adler >> (24u - 8u * k));
            CHECK_EQ_U64(body, at + 9u + n);
            size_t size = 0u;
            unsigned char *const w = make_custom_wire(1u, 0u, 0u, 0u, flags, 0, 0, points, 1u, raw, n, z, body, &size);
            free(z);
            struct countswire_header h;
            CHECK(w != NULL && counts_wire_decode_sums(w, size, &h, NULL, NULL) == (body <= most ? 0 : -1));
            CHECK(body > most || (h.points == points && h.body_len == body));
            free(w);
        }
    }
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
    server_tile_etag_fmt("demo", 0x1111u, 0x2222u, 0x3333u, 0x4444u, 0u, 4u, 7u, 9u, 1, 100, 200, 0, 0u, NULL, NULL,
                         et_png, &h1b, &h2b);
    server_tile_etag_fmt("demo", 0x1111u, 0x2222u, 0x3333u, 0x4444u, 1u, 4u, 7u, 9u, 1, 100, 200, 0, 0u, NULL, "",
                         et_cnt, &h1c, &h2c);
    CHECK(strcmp(et_old, et_png) == 0 && h1a == h1b && h2a == h2b);
    CHECK(strcmp(et_png, et_cnt) != 0 && (h1b != h1c || h2b != h2c));

    /* Tiles of other conditions or another column are other tiles, and a column's name isn't a condition */
    static const char *const asked[][2] = {{NULL, NULL}, {"", NULL}, {"a", NULL}, {"b", NULL}, {NULL, "a"}, {"a", "a"}, {"a", "b"}, {"aa", NULL}};
    char tags[sizeof asked / sizeof *asked][SERVER_ETAG_SIZE];
    for (size_t i = 0u; i < sizeof asked / sizeof *asked; i++) {
        server_tile_etag_fmt("demo", 0x1111u, 0x2222u, 0x3333u, 0x4444u, 1u, 4u, 7u, 9u, 1, 100, 200, 0, 0u, asked[i][0], asked[i][1], tags[i], NULL, NULL);
        for (size_t k = 0u; k < i; k++)
            CHECK(strcmp(tags[i], tags[k]) != 0);
    }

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
        const int n = snprintf(out, sizeof out,
                               "HTTP/1.1 200 OK\r\nDate: Thu, 01 Jan 1970 00:00:00 GMT\r\nContent-Type: application/vnd.gpstiles.counts\r\nContent-Length: 128\r\n"
                               "X-Points: 42\r\nETag: \"abc-def\"\r\nCache-Control: private, max-age=31536000, immutable\r\n\r\n");
        CHECK(n > 0 && n < (int)sizeof out);
        const size_t n200 = server_head_downgrade(out, (size_t)n);
        CHECK(n200 > 0u && n200 < (size_t)n);
        out[n200] = '\0';
        CHECK(strstr(out, "Content-Type: application/vnd.gpstiles.counts\r\n") != NULL);
        CHECK(strstr(out, "Cache-Control: private, no-cache\r\n") != NULL);
        CHECK(strstr(out, "X-Points: 42\r\n") != NULL);
        CHECK(strstr(out, "Content-Length: 128\r\n") != NULL);
        CHECK(strstr(out, "immutable") == NULL);

        const int m = snprintf(out, sizeof out,
                               "HTTP/1.1 304 Not Modified\r\nDate: Thu, 01 Jan 1970 00:00:00 GMT\r\nETag: \"abc-def\"\r\nCache-Control: public, max-age=31536000, immutable\r\n\r\n");
        CHECK(m > 0 && m < (int)sizeof out);
        const size_t n304 = server_head_downgrade(out, (size_t)m);
        CHECK(n304 > 0u && n304 < (size_t)m);
        out[n304] = '\0';
        CHECK(strstr(out, "HTTP/1.1 304 Not Modified\r\n") != NULL);
        CHECK(strstr(out, "Cache-Control: private, no-cache\r\n") != NULL);
        CHECK(strstr(out, "ETag: \"abc-def\"\r\n") != NULL);
        CHECK(strstr(out, "immutable") == NULL);
    }
}

const struct check_case countswire_cases[] = {
    {"countswire_roundtrip_threshold_and_bounds",
     "GPSCNT1 encoder/decoder breaking the 64/65-byte deterministic zlib boundary, dense Morton permutation, 64-bit overflow guards, or int64 time bounds (step 33)",
     countswire_roundtrip_threshold_and_bounds},
    {"countswire_decode_rejects_all_invalid_wire_cases",
     "counts_wire_decode accepting points/max mismatches, bad geometry/flags/time, LEB128/zrun/cell overflows, raw/body caps, or non-canonical tokens inside zlib (step 33)",
     countswire_decode_rejects_all_invalid_wire_cases},
    {"sums_come_back", "the sums of values in .counts put behind the wrong pixels, cut off, given for pixels without points, or lost in the largest file (step 50)", sums_come_back},
    {"wrong_sums_are_refused", "a .counts file believed that has a sum too few or too many, one that so many points can't have, or fields of sums without the flag (step 50)", wrong_sums_are_refused},
    {"bodies_have_a_limit", "a .counts file with a body of more than 1 MiB (with sums 2 MiB) read, or one of just that size refused (step 50)", bodies_have_a_limit},
    {"counts_tilejson_routing_etag_and_frame_origin",
     "server_route accepting max/diff on .counts or query params on tilejson.json, ETags of PNG and counts or of different conditions colliding, Host port >65535 passing, ctime downgrade losing .counts MIME, or --allow-frame-origin accepting CSP injection (step 33)",
     counts_tilejson_routing_etag_and_frame_origin},
};
const size_t countswire_cases_count = sizeof countswire_cases / sizeof countswire_cases[0];
