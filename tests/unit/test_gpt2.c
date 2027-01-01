/* Unit and random tests for src/gpt2.c and v2 tilefile integration (TESTING.md §9, step 20):
 * .gpt2 parity against brute-force and v1, sparse Morton pyramid exactness, multi-run determinism,
 * zero-mmap check, limit-stop boundary, and CRC-valid structural/corruption rejections. */
#define _POSIX_C_SOURCE 200809L /* mkstemp, unlink, close with -std=c11 */
#include "suites.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>

#include "area.h"
#include "build.h"
#include "cache.h"
#include "geo.h"
#include "gpt2.h"
#include "render.h"
#include "rows_in_box.h"
#include "tilefile.h"

static uint32_t le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t le64(const unsigned char *p)
{
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

static void put_le32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

static void put_le64(unsigned char *p, uint64_t v)
{
    put_le32(p, (uint32_t)v);
    put_le32(p + 4, (uint32_t)(v >> 32));
}

static void recompute_hdr_crc(unsigned char *buf)
{
    memset(buf + 16, 0, 4);
    uint32_t c = (uint32_t)crc32(0, buf, GPT2_HEADER_SIZE);
    put_le32(buf + 16, c);
}

static void recompute_dir_and_hdr(unsigned char *buf)
{
    uint64_t dir_off = le64(buf + 312);
    uint64_t pidx_off = le64(buf + 320);
    uint32_t dc = (uint32_t)crc32(0, buf + dir_off, (uInt)(pidx_off - dir_off));
    put_le32(buf + 336, dc);
    recompute_hdr_crc(buf);
}

static void recompute_pidx_and_hdr(unsigned char *buf)
{
    uint64_t pidx_off = le64(buf + 320);
    uint64_t pidx_cnt = le64(buf + 288);
    uint32_t pc = (uint32_t)crc32(0, buf + pidx_off, (uInt)(pidx_cnt * GPT2_PENTRY_WIRE_SIZE));
    put_le32(buf + 340, pc);
    recompute_hdr_crc(buf);
}

/* Builds raw bytes of a v1 .gpt or v2 .gpt2 from `values[0..n)` using `chunk` codes per run. */
static unsigned char *build_bytes(const uint64_t *values, size_t n, size_t chunk, enum build_format fmt,
                                  uint64_t pyr_thresh, size_t *size_out, struct build_header *hdr_out)
{
    FILE *in = tmpfile();
    FILE *runs = tmpfile();
    FILE *out = tmpfile();
    if (in == NULL || runs == NULL || out == NULL) {
        if (in != NULL)
            fclose(in);
        if (runs != NULL)
            fclose(runs);
        if (out != NULL)
            fclose(out);
        return NULL;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char b[8];
        put_le64(b, values[i]);
        if (fwrite(b, 1, 8, in) != 8) {
            fclose(in);
            fclose(runs);
            fclose(out);
            return NULL;
        }
    }
    rewind(in);

    struct build *b = build_start(chunk, runs);
    struct build_header hdr;
    size_t runs_used = 0;
    enum build_status st = b != NULL ? build_add(b, in) : BUILD_NO_MEMORY;
    if (st == BUILD_OK)
        st = build_finish_format(b, out, fmt, pyr_thresh, &hdr, &runs_used);
    build_free(b);
    fclose(in);
    fclose(runs);
    if (st != BUILD_OK) {
        fclose(out);
        return NULL;
    }
    if (fseeko(out, 0, SEEK_END) != 0) {
        fclose(out);
        return NULL;
    }
    off_t end = ftello(out);
    if (end < 0 || fseeko(out, 0, SEEK_SET) != 0) {
        fclose(out);
        return NULL;
    }
    unsigned char *buf = malloc((size_t)end);
    if (buf == NULL || fread(buf, 1, (size_t)end, out) != (size_t)end) {
        free(buf);
        fclose(out);
        return NULL;
    }
    fclose(out);
    *size_out = (size_t)end;
    if (hdr_out != NULL)
        *hdr_out = hdr;
    return buf;
}

static int write_temp_file(const unsigned char *buf, size_t len, char path_out[64])
{
    strcpy(path_out, "/tmp/gpstiles-test-gpt2-XXXXXX");
    int fd = mkstemp(path_out);
    if (fd < 0)
        return -1;
    size_t done = 0;
    while (done < len) {
        ssize_t w = write(fd, buf + done, len - done);
        if (w <= 0) {
            close(fd);
            unlink(path_out);
            return -1;
        }
        done += (size_t)w;
    }
    close(fd);
    return 0;
}

/* Independent brute-force pixel tally directly from unsorted raw input codes (no v1, no gpt2). */
static uint64_t brute_tile_pixels(const uint64_t *raw_vals, size_t n, unsigned z, uint32_t tx, uint32_t ty,
                                  uint64_t counts[RENDER_PIXELS])
{
    memset(counts, 0, RENDER_PIXELS * sizeof counts[0]);
    uint64_t low = z == 0u ? 0u : geo_code((uint32_t)((uint64_t)tx << (32u - z)),
                                           (uint32_t)((uint64_t)ty << (32u - z)));
    uint64_t high = z == 0u ? UINT64_MAX : (low | (UINT64_MAX >> (2u * z)));
    unsigned shift = 24u - z;
    uint64_t total = 0;
    for (size_t i = 0; i < n; i++) {
        uint64_t c = raw_vals[i];
        if (c < low || c > high)
            continue;
        uint32_t wx = 0, wy = 0;
        geo_split(c, &wx, &wy);
        counts[(((wy >> shift) & 0xFFu) << 8) | ((wx >> shift) & 0xFFu)]++;
        total++;
    }
    return total;
}

struct collect_ctx {
    uint64_t *codes;
    size_t len;
    size_t cap;
};

static int collect_emit(const struct area_row *row, void *uctx)
{
    struct collect_ctx *c = uctx;
    if (c->len < c->cap)
        c->codes[c->len] = geo_code(row->x, row->y);
    c->len++;
    return 0;
}

static void gpt2_empty_boundaries_and_limit_stop(void)
{
    static const size_t sizes[] = {0u, 1u, 63u, 64u, 65u, 4095u, 4096u, 4097u, 8193u};
    for (size_t si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
        size_t n = sizes[si];
        uint64_t *vals = n > 0 ? malloc(n * sizeof *vals) : NULL;
        if (n > 0) {
            CHECK(vals != NULL);
            for (size_t i = 0; i < n; i++)
                vals[i] = check_rand();
            vals[0] = 0u;
            if (n > 1u)
                vals[n - 1u] = UINT64_MAX;
        }

        size_t sz1 = 0, sz2 = 0;
        struct build_header h1, h2;
        unsigned char *b1 = build_bytes(vals, n, 1024, BUILD_FORMAT_V1, 0, &sz1, &h1);
        unsigned char *b2 = build_bytes(vals, n, 1024, BUILD_FORMAT_V2, 0, &sz2, &h2);
        CHECK(b1 != NULL && b2 != NULL);
        CHECK(memcmp(&h1, &h2, sizeof h1) == 0);

        char path[64];
        CHECK(write_temp_file(b2, sz2, path) == 0);
        struct tilefile tf1, tf2;
        CHECK(tilefile_check(b1, sz1, &tf1) == TILEFILE_OK);
        CHECK(tilefile_open(path, &tf2) == TILEFILE_OK);
        CHECK(tf2.format == TILEFILE_FORMAT_V2);
        CHECK(tf2.map == NULL && tf2.points == NULL && tf2.v2 != NULL);
        CHECK_EQ_U64(sz2, tf2.size);
        CHECK(memcmp(&tf1.header, &tf2.header, sizeof tf1.header) == 0);

        for (size_t k = 0; k < 16u && n > 0; k++) {
            uint64_t idx = (uint64_t)(check_rand() % n);
            uint64_t c2 = 0;
            CHECK(tilefile_read_code(&tf2, idx, &c2) == 0);
            CHECK_EQ_U64(tilefile_code(&tf1, idx), c2);

            uint64_t lo = (uint64_t)(check_rand() % (n + 1u));
            uint64_t hi = (uint64_t)(check_rand() % (n + 1u));
            if (lo > hi) {
                uint64_t t = lo;
                lo = hi;
                hi = t;
            }
            uint64_t target = k % 2u ? tilefile_code(&tf1, idx) : check_rand();
            uint64_t got_lb = 0;
            CHECK(tilefile_find_lower_bound(&tf2, lo, hi, target, &got_lb, NULL) == 0);
            CHECK_EQ_U64(tilefile_lower_bound(&tf1, lo, hi, target), got_lb);
        }

        uint64_t f1 = 0, e1 = 0, f2 = 0, e2 = 0;
        CHECK(tilefile_find_tile(&tf1, 0, 0, 0, &f1, &e1) == 0);
        CHECK(tilefile_find_tile(&tf2, 0, 0, 0, &f2, &e2) == 0);
        CHECK_EQ_U64(f1, f2);
        CHECK_EQ_U64(e1, e2);

        struct area_box world = {0, 0, UINT32_MAX, UINT32_MAX, -180.0, -85.0, 180.0, 85.0};
        uint64_t ac2 = 0;
        CHECK(area_count_checked(&tf2, &world, &ac2, NULL) == AREA_OK);
        CHECK_EQ_U64(n, ac2);

        tilefile_close(&tf2);
        tilefile_close(&tf1);
        unlink(path);
        free(b1);
        free(b2);
        free(vals);
    }

    /* Duplicate run straddling 3 superblocks (10,000 equal keys between neighbors). */
    size_t n = 10020u;
    uint64_t *dups = malloc(n * sizeof *dups);
    CHECK(dups != NULL);
    uint64_t mid_key = geo_code(1000000u, 2000000u);
    for (size_t i = 0; i < 10u; i++)
        dups[i] = mid_key - 10u + i;
    for (size_t i = 10u; i < 10010u; i++)
        dups[i] = mid_key;
    for (size_t i = 10010u; i < n; i++)
        dups[i] = mid_key + 1u + (i - 10010u);

    size_t sz = 0;
    unsigned char *buf = build_bytes(dups, n, 4096, BUILD_FORMAT_V2, 131072, &sz, NULL);
    CHECK(buf != NULL);
    struct tilefile tf;
    CHECK(tilefile_check(buf, sz, &tf) == TILEFILE_OK);
    uint64_t lb = 0;
    CHECK(tilefile_find_lower_bound(&tf, 0, n, mid_key, &lb, NULL) == 0);
    CHECK_EQ_U64(10u, lb);
    CHECK(tilefile_find_lower_bound(&tf, 5, 9000, mid_key, &lb, NULL) == 0);
    CHECK_EQ_U64(10u, lb);
    CHECK(tilefile_find_lower_bound(&tf, 0, n, mid_key + 1u, &lb, NULL) == 0);
    CHECK_EQ_U64(10010u, lb);
    tilefile_close(&tf);

    /* Limit == 4096 (exact end of superblock 0) must stop immediately without touching corrupt SB 1. */
    uint64_t dir_off = le64(buf + 312);
    uint64_t sb1_off = le64(buf + dir_off + 3u * 8u + 8u); /* block_offs[1] */
    buf[sb1_off + 10u] ^= 0xFFu; /* corrupt superblock 1 */
    CHECK(tilefile_check(buf, sz, &tf) == TILEFILE_OK);
    struct area_box world = {0, 0, UINT32_MAX, UINT32_MAX, -180.0, -85.0, 180.0, 85.0};
    struct collect_ctx cc = {NULL, 0, 0};
    uint64_t emitted = 0;
    CHECK(rows_in_box(&tf, NULL, &world, 0, 0, 0, 0, FOR64_SUPER, collect_emit, &cc, &emitted) == AREA_OK);
    CHECK_EQ_U64(FOR64_SUPER, emitted);
    /* Requesting 4097 DOES touch corrupt SB 1 and MUST fail with DATA_ERROR. */
    cc.len = 0;
    CHECK(rows_in_box(&tf, NULL, &world, 0, 0, 0, 0, FOR64_SUPER + 1u, collect_emit, &cc, &emitted) == AREA_DATA_ERROR);
    tilefile_close(&tf);
    free(buf);
    free(dups);
}

static void gpt2_sparse_pyramid_matches_brute_force_and_v1(void)
{
    /* Threshold boundary check with GPT2_MIN_PYR_THRESH (4096): N = 4095 -> P=0; 4096/4097 -> P>=1. */
    uint64_t thresh = GPT2_MIN_PYR_THRESH;
    uint64_t *edge = malloc((thresh + 1u) * sizeof *edge);
    CHECK(edge != NULL);
    for (size_t i = 0; i <= thresh; i++)
        edge[i] = geo_code((uint32_t)(i * 100000u), (uint32_t)(i * 200000u));
    for (size_t n = thresh - 1u; n <= thresh + 1u; n++) {
        size_t sz = 0;
        unsigned char *buf = build_bytes(edge, n, 2048, BUILD_FORMAT_V2, thresh, &sz, NULL);
        CHECK(buf != NULL);
        struct tilefile tf;
        CHECK(tilefile_check(buf, sz, &tf) == TILEFILE_OK);
        if (n < thresh)
            CHECK_EQ_U64(0u, tilefile_pyramid_tiles(&tf));
        else
            CHECK(tilefile_pyramid_tiles(&tf) >= 1u);
        tilefile_close(&tf);
        free(buf);
    }
    free(edge);

    /* 15,000 clustered points (4,200 at one z=24 spot + 8,000 Beijing cluster + 2,800 global)
     * built with pyr_thresh=4096 so dense pyramid spans zooms 0..24. Verify pixel counts directly
     * against independent brute_tile_pixels() AND byte-for-byte PNGs against v1 AND determinism
     * across 1-run vs 30-run builds! */
    size_t n = 15000u;
    uint64_t *vals = malloc(n * sizeof *vals);
    CHECK(vals != NULL);
    uint32_t base_x = geo_world_x(116.391), base_y = geo_world_y(39.907);
    for (size_t i = 0; i < n; i++) {
        if (i < 4200u) {
            vals[i] = geo_code(base_x, base_y); /* dense all the way to z=24 */
        } else if (i < 12200u) {
            uint32_t dx = (uint32_t)(check_rand() & 0xFFFFFu);
            uint32_t dy = (uint32_t)(check_rand() & 0xFFFFFu);
            vals[i] = geo_code(base_x ^ dx, base_y ^ dy);
        } else {
            vals[i] = check_rand();
        }
    }

    size_t sz1 = 0, sz2_one = 0, sz2_many = 0, sz2_default = 0;
    unsigned char *v1 = build_bytes(vals, n, n, BUILD_FORMAT_V1, 0, &sz1, NULL);
    unsigned char *v2_one = build_bytes(vals, n, n, BUILD_FORMAT_V2, thresh, &sz2_one, NULL);
    unsigned char *v2_many = build_bytes(vals, n, 500, BUILD_FORMAT_V2, thresh, &sz2_many, NULL);
    unsigned char *v2_default = build_bytes(vals, n, n, BUILD_FORMAT_V2, 0, &sz2_default, NULL);
    CHECK(v1 != NULL && v2_one != NULL && v2_many != NULL && v2_default != NULL);
    CHECK_EQ_U64(sz2_one, sz2_many);
    CHECK(memcmp(v2_one, v2_many, sz2_one) == 0);
    CHECK(le64(v2_one + 304) - GPT2_HEADER_SIZE < n * 8u);
    CHECK(sz2_default < sz1);
    free(v2_default);

    struct tilefile tf1, tf2;
    CHECK(tilefile_check(v1, sz1, &tf1) == TILEFILE_OK);
    CHECK(tilefile_check(v2_one, sz2_one, &tf2) == TILEFILE_OK);
    CHECK(tilefile_pyramid_tiles(&tf2) >= 25u); /* z=0..24 all have >= 1 dense tile */

    uint64_t *c_brute = malloc(RENDER_PIXELS * sizeof *c_brute);
    uint64_t *c_v2 = malloc(RENDER_PIXELS * sizeof *c_v2);
    CHECK(c_brute != NULL && c_v2 != NULL);
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++) {
        /* 1. Dense hotspot tile (pyramid hit at every zoom 0..24): compare against independent brute force! */
        struct geo_tile hot = geo_tile_of(geo_code(base_x, base_y), z);
        uint64_t pb = brute_tile_pixels(vals, n, z, hot.x, hot.y, c_brute);
        uint64_t p2 = 0;
        CHECK(render_count_checked(&tf2, z, hot.x, hot.y, c_v2, &p2) == RENDER_OK);
        CHECK_EQ_U64(pb, p2);
        CHECK(memcmp(c_brute, c_v2, RENDER_PIXELS * sizeof *c_brute) == 0);

        /* 2. Non-hotspot populated tile (sparse miss at high zooms): brute force + v1 PNG parity. */
        uint64_t sample_code = vals[4200u + (z * 317u) % 8000u];
        struct geo_tile t = geo_tile_of(sample_code, z);
        pb = brute_tile_pixels(vals, n, z, t.x, t.y, c_brute);
        CHECK(render_count_checked(&tf2, z, t.x, t.y, c_v2, &p2) == RENDER_OK);
        CHECK_EQ_U64(pb, p2);
        CHECK(memcmp(c_brute, c_v2, RENDER_PIXELS * sizeof *c_brute) == 0);

        unsigned char *png1 = NULL, *png2 = NULL;
        size_t ps1 = 0, ps2 = 0;
        uint64_t p1 = 0;
        CHECK(render_tile(&tf1, z, t.x, t.y, &png1, &ps1, &p1) == RENDER_OK);
        CHECK(render_tile(&tf2, z, t.x, t.y, &png2, &ps2, &p2) == RENDER_OK);
        CHECK_EQ_U64(pb, p1);
        CHECK_EQ_U64(pb, p2);
        CHECK_EQ_U64(ps1, ps2);
        CHECK(memcmp(png1, png2, ps1) == 0);
        free(png1);
        free(png2);
    }

    /* Compare 25 random boxes against independent brute-force scan + v1 export parity. */
    uint64_t *e1_buf = malloc(n * sizeof *e1_buf);
    uint64_t *e2_buf = malloc(n * sizeof *e2_buf);
    CHECK(e1_buf != NULL && e2_buf != NULL);
    for (unsigned k = 0; k < 25u; k++) {
        uint32_t x0 = (uint32_t)check_rand(), x1 = (uint32_t)check_rand();
        uint32_t y0 = (uint32_t)check_rand(), y1 = (uint32_t)check_rand();
        if (k < 10u) {
            x0 = base_x - (uint32_t)(check_rand() & 0x7FFFFFu);
            x1 = base_x + (uint32_t)(check_rand() & 0x7FFFFFu);
            y0 = base_y - (uint32_t)(check_rand() & 0x7FFFFFu);
            y1 = base_y + (uint32_t)(check_rand() & 0x7FFFFFu);
        }
        if (x0 > x1) { uint32_t tmp = x0; x0 = x1; x1 = tmp; }
        if (y0 > y1) { uint32_t tmp = y0; y0 = y1; y1 = tmp; }
        struct area_box box = {x0, y0, x1, y1, 0, 0, 0, 0};

        uint64_t brute_cnt = 0;
        for (size_t i = 0; i < n; i++) {
            uint32_t wx = 0, wy = 0;
            geo_split(vals[i], &wx, &wy);
            if (wx >= x0 && wx <= x1 && wy >= y0 && wy <= y1)
                brute_cnt++;
        }
        uint64_t cnt2 = 0;
        CHECK(area_count_checked(&tf2, &box, &cnt2, NULL) == AREA_OK);
        CHECK_EQ_U64(brute_cnt, cnt2);

        struct collect_ctx cc1 = {e1_buf, 0, n}, cc2 = {e2_buf, 0, n};
        uint64_t got1 = 0, got2 = 0;
        CHECK(rows_in_box(&tf1, NULL, &box, 0, 0, 0, 0, 500, collect_emit, &cc1, &got1) == AREA_OK);
        CHECK(rows_in_box(&tf2, NULL, &box, 0, 0, 0, 0, 500, collect_emit, &cc2, &got2) == AREA_OK);
        CHECK_EQ_U64(got1, got2);
        CHECK_EQ_U64(cc1.len, cc2.len);
        CHECK(memcmp(e1_buf, e2_buf, cc1.len * sizeof *e1_buf) == 0);
    }

    free(e1_buf);
    free(e2_buf);
    free(c_brute);
    free(c_v2);
    tilefile_close(&tf2);
    tilefile_close(&tf1);
    free(v1);
    free(v2_one);
    free(v2_many);
    free(vals);
}

static void gpt2_rejects_corrupt_crc_and_crc_valid_structural_violations(void)
{
    size_t n = 9000u; /* 3 superblocks; 5000 in Beijing cluster (>= 4096), 4000 scattered */
    uint64_t *vals = malloc(n * sizeof *vals);
    CHECK(vals != NULL);
    uint32_t bx = geo_world_x(116.391), by = geo_world_y(39.907);
    for (size_t i = 0; i < n; i++) {
        if (i < 5000u)
            vals[i] = geo_code(bx ^ (uint32_t)(check_rand() & 0x3FFFFu), by ^ (uint32_t)(check_rand() & 0x3FFFFu));
        else
            vals[i] = geo_code(geo_world_x(-74.0) ^ (uint32_t)(check_rand() & 0xFFFFFFu),
                               geo_world_y(40.7) ^ (uint32_t)(check_rand() & 0xFFFFFFu));
    }

    size_t sz = 0;
    unsigned char *good = build_bytes(vals, n, n, BUILD_FORMAT_V2, GPT2_MIN_PYR_THRESH, &sz, NULL);
    CHECK(good != NULL);

    uint64_t sb_off = le64(good + 296);
    uint64_t pyr_off = le64(good + 304);
    uint64_t dir_off = le64(good + 312);
    uint64_t pidx_off = le64(good + 320);
    uint64_t block_cnt = le64(good + 280);
    uint64_t pidx_cnt = le64(good + 288);
    CHECK(sb_off == GPT2_HEADER_SIZE && pyr_off > sb_off && dir_off > pyr_off && block_cnt == 3u && pidx_cnt >= 3u);

    unsigned char *mut = malloc(sz + 64u);
    CHECK(mut != NULL);
    struct tilefile tf;
    uint64_t code = 0, cnt = 0, pts = 0;
    unsigned char *png = NULL;
    size_t png_sz = 0;

    /* ---- Part A: Header / CRC / truncation rejections ---- */
    memcpy(mut, good, sz);
    put_le32(mut + 8, 0u);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_UNFINISHED);

    memcpy(mut, good, sz);
    put_le32(mut + 8, 3u);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_BAD_VERSION);

    CHECK(tilefile_check(good, 100u, &tf) == TILEFILE_CUT_SHORT);
    CHECK(tilefile_check(good, sz - 1u, &tf) == TILEFILE_SIZE_MISMATCH);

    memcpy(mut, good, sz);
    mut[24] ^= 0x01u;
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_CORRUPT);

    /* Reserved byte non-zero and any flag bit != 0 (including bit 0 in Step 20) rejected. */
    memcpy(mut, good, sz);
    mut[400] = 1u;
    recompute_hdr_crc(mut);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_BAD_HEADER);

    memcpy(mut, good, sz);
    put_le32(mut + 20, 1u);
    recompute_hdr_crc(mut);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_BAD_HEADER);

    /* pyr_thresh outside [4096, 131072] rejected. */
    memcpy(mut, good, sz);
    put_le64(mut + 272, 64u);
    recompute_hdr_crc(mut);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_BAD_HEADER);
    memcpy(mut, good, sz);
    put_le64(mut + 272, 262144u);
    recompute_hdr_crc(mut);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_BAD_HEADER);

    /* Directory and pidx CRC flips rejected on open. */
    memcpy(mut, good, sz);
    mut[dir_off] ^= 0x01u;
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_CORRUPT);

    memcpy(mut, good, sz);
    mut[pidx_off] ^= 0x01u;
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_CORRUPT);

    /* ---- Part B: Sparse-file DoS bounds (checked before allocation!) ---- */
    /* B1. Exact-extent pidx_count = max_pidx + 1 (all section offsets, file_size, and pyr_len >= pidx_count
     * match!) so ONLY the header's 25 * floor(N / T) bound rejects it before allocation. */
    {
        uint64_t max_pidx = (GEO_MAX_ZOOM + 1u) * (n / GPT2_MIN_PYR_THRESH); /* 25 * 2 = 50 */
        uint64_t bad_pidx = max_pidx + 1u;                                   /* 51 */
        uint64_t dir_bytes = block_cnt * 20u + 8u;
        uint64_t fake_pyr_len = bad_pidx + 16u; /* >= bad_pidx so pyr_len check passes too */
        uint64_t fake_dir_off = pyr_off + fake_pyr_len;
        uint64_t fake_pidx_off = fake_dir_off + dir_bytes;
        size_t fake_sz = (size_t)(fake_pidx_off + bad_pidx * GPT2_PENTRY_WIRE_SIZE);
        unsigned char *fbuf = calloc(1, fake_sz);
        CHECK(fbuf != NULL);
        memcpy(fbuf, good, GPT2_HEADER_SIZE);
        put_le64(fbuf + 288u, bad_pidx);
        put_le64(fbuf + 312u, fake_dir_off);
        put_le64(fbuf + 320u, fake_pidx_off);
        put_le64(fbuf + 328u, (uint64_t)fake_sz);
        /* Set wm_off = 1 (checked AFTER max_pidx, returning TILEFILE_BAD_HEADER) so this test
         * specifically proves decode_gpt2_header's max_pidx guard returns TILEFILE_CORRUPT first! */
        put_le64(fbuf + 344u, 1u);
        recompute_hdr_crc(fbuf);
        CHECK(tilefile_check(fbuf, fake_sz, &tf) == TILEFILE_CORRUPT);
        free(fbuf);
    }

    /* B2. Sparse-hole pidx bomb on disk: valid block_offs[0..B] + huge zeroed sparse hole for pidx
     * within header bounds (pidx_count <= max_pidx). Streaming pre-pass must reject at entry 0 BEFORE
     * allocating g->pidx. */
    {
        uint64_t b_cnt = 4000u;
        uint64_t pts_cnt = b_cnt * FOR64_SUPER; /* 16,384,000 pts -> max_pidx = 100,000 */
        uint64_t sb_len = for64_min_bytes(FOR64_SUPER);
        uint64_t s_pyr_off = GPT2_HEADER_SIZE + b_cnt * sb_len;
        uint64_t s_pidx_cnt = 100000u;
        uint64_t s_dir_off = s_pyr_off + s_pidx_cnt;
        uint64_t s_dir_bytes = b_cnt * 20u + 8u;
        uint64_t s_pidx_off = s_dir_off + s_dir_bytes;
        uint64_t s_file_sz = s_pidx_off + s_pidx_cnt * GPT2_PENTRY_WIRE_SIZE;

        unsigned char hdr[GPT2_HEADER_SIZE];
        memcpy(hdr, good, GPT2_HEADER_SIZE);
        put_le64(hdr + 24u, pts_cnt);
        put_le64(hdr + 272u, GPT2_MIN_PYR_THRESH);
        put_le64(hdr + 280u, b_cnt);
        put_le64(hdr + 288u, s_pidx_cnt);
        put_le64(hdr + 296u, GPT2_HEADER_SIZE);
        put_le64(hdr + 304u, s_pyr_off);
        put_le64(hdr + 312u, s_dir_off);
        put_le64(hdr + 320u, s_pidx_off);
        put_le64(hdr + 328u, s_file_sz);

        unsigned char *sdir = calloc(1, (size_t)s_dir_bytes);
        CHECK(sdir != NULL);
        for (uint64_t i = 0; i <= b_cnt; i++)
            put_le64(sdir + b_cnt * 8u + i * 8u, GPT2_HEADER_SIZE + i * sb_len);
        put_le32(hdr + 336u, (uint32_t)crc32(0, sdir, (uInt)s_dir_bytes));
        put_le32(hdr + 340u, 0u);
        recompute_hdr_crc(hdr);

        char spath[64] = "/tmp/gpstiles-sparse-XXXXXX";
        int sfd = mkstemp(spath);
        CHECK(sfd >= 0);
        CHECK(ftruncate(sfd, (off_t)s_file_sz) == 0);
        CHECK(pwrite(sfd, hdr, GPT2_HEADER_SIZE, 0) == (ssize_t)GPT2_HEADER_SIZE);
        CHECK(pwrite(sfd, sdir, (size_t)s_dir_bytes, (off_t)s_dir_off) == (ssize_t)s_dir_bytes);
        close(sfd);
        CHECK(tilefile_open(spath, &tf) == TILEFILE_CORRUPT);
        unlink(spath);
        free(sdir);
    }

    /* B3. Boundary-passing sparse-hole directory & pidx bombs (Codex R1 #1, R2 #14 / Opus M1):
     * Every fixture passes decode_gpt2_header() (valid pidx_count >= 1, pyr section >= pidx_count,
     * valid header_crc32) so rejection MUST occur inside load_and_validate_dir/pidx before malloc!
     * (a) block_offs[0] == 512 and block_offs[B] == pyr_off PASS naive 2-point boundary checks,
     *     while block_offs[1] == 0 -> multi-entry probe rejects before allocation.
     * (b) pidx[0] is a valid root entry while pidx[1] == 0 -> multi-entry probe rejects before allocation.
     * (c) dir_bytes > 16 MiB (900,000 blocks -> 18 MiB dir) where first 32 & last 2 block_offs[]
     *     pass stack probes while interior block_offs[33] == 0 -> streaming pre-check rejects before malloc.
     * (d) pidx[1] has an out-of-range prefix for its zoom (z=1, prefix=99) with valid pidx_crc32
     *     -> rejected by pidx_rec_basic_ok / prevalidate_pidx_streaming before allocation. */
    {
        /* B3a: valid header (pidx_count=1, 64B pyr section) + boundary-passing directory hole (block_offs[1]==0). */
        uint64_t b_cnt = 4000u;
        uint64_t pts_cnt = b_cnt * FOR64_SUPER;
        uint64_t sb_len = for64_min_bytes(FOR64_SUPER);
        uint64_t s_pyr_off = GPT2_HEADER_SIZE + b_cnt * sb_len;
        uint64_t s_dir_off = s_pyr_off + 64u;
        uint64_t s_dir_bytes = b_cnt * 20u + 8u;
        uint64_t s_pidx_off = s_dir_off + s_dir_bytes;
        uint64_t s_file_sz = s_pidx_off + GPT2_PENTRY_WIRE_SIZE;
        unsigned char hdr[GPT2_HEADER_SIZE];
        memcpy(hdr, good, GPT2_HEADER_SIZE);
        put_le64(hdr + 24u, pts_cnt);
        put_le64(hdr + 272u, GPT2_MAX_PYR_THRESH);
        put_le64(hdr + 280u, b_cnt);
        put_le64(hdr + 288u, 1u);
        put_le64(hdr + 296u, GPT2_HEADER_SIZE);
        put_le64(hdr + 304u, s_pyr_off);
        put_le64(hdr + 312u, s_dir_off);
        put_le64(hdr + 320u, s_pidx_off);
        put_le64(hdr + 328u, s_file_sz);
        put_le32(hdr + 336u, 0u);
        put_le32(hdr + 340u, 0u);
        recompute_hdr_crc(hdr);

        char spath[64] = "/tmp/gpstiles-sparse-b3a-XXXXXX";
        int sfd = mkstemp(spath);
        CHECK(sfd >= 0);
        CHECK(ftruncate(sfd, (off_t)s_file_sz) == 0);
        CHECK(pwrite(sfd, hdr, GPT2_HEADER_SIZE, 0) == (ssize_t)GPT2_HEADER_SIZE);
        unsigned char o8[8];
        put_le64(o8, GPT2_HEADER_SIZE);
        CHECK(pwrite(sfd, o8, 8u, (off_t)(s_dir_off + b_cnt * 8u)) == 8);
        put_le64(o8, s_pyr_off);
        CHECK(pwrite(sfd, o8, 8u, (off_t)(s_dir_off + b_cnt * 16u)) == 8);
        close(sfd);
        CHECK(tilefile_open(spath, &tf) == TILEFILE_CORRUPT);
        unlink(spath);

        /* B3b: valid header (pyr section >= s_pidx_cnt) + valid dir + root-valid sparse pidx bomb (pidx[1]==0). */
        uint64_t s_pidx_cnt = 100000u;
        uint64_t b3b_dir_off = s_pyr_off + s_pidx_cnt;
        uint64_t b3b_pidx_off = b3b_dir_off + s_dir_bytes;
        uint64_t b3b_file_sz = b3b_pidx_off + s_pidx_cnt * GPT2_PENTRY_WIRE_SIZE;
        unsigned char *sdir = calloc(1, (size_t)s_dir_bytes);
        CHECK(sdir != NULL);
        for (uint64_t i = 0; i <= b_cnt; i++)
            put_le64(sdir + b_cnt * 8u + i * 8u, GPT2_HEADER_SIZE + i * sb_len);
        put_le64(hdr + 272u, GPT2_MIN_PYR_THRESH);
        put_le64(hdr + 288u, s_pidx_cnt);
        put_le64(hdr + 312u, b3b_dir_off);
        put_le64(hdr + 320u, b3b_pidx_off);
        put_le64(hdr + 328u, b3b_file_sz);
        put_le32(hdr + 336u, (uint32_t)crc32(0, sdir, (uInt)s_dir_bytes));
        put_le32(hdr + 340u, 0u);
        recompute_hdr_crc(hdr);

        unsigned char root32[GPT2_PENTRY_WIRE_SIZE];
        memset(root32, 0, sizeof root32);
        put_le64(root32 + 0u, 0u);          /* root tile_key */
        put_le64(root32 + 8u, s_pyr_off);   /* valid file_off */
        put_le64(root32 + 16u, pts_cnt);    /* exact count */
        put_le32(root32 + 24u, 16u);        /* valid comp_len */

        char spath2[64] = "/tmp/gpstiles-sparse-b3b-XXXXXX";
        int sfd2 = mkstemp(spath2);
        CHECK(sfd2 >= 0);
        CHECK(ftruncate(sfd2, (off_t)b3b_file_sz) == 0);
        CHECK(pwrite(sfd2, hdr, GPT2_HEADER_SIZE, 0) == (ssize_t)GPT2_HEADER_SIZE);
        CHECK(pwrite(sfd2, sdir, (size_t)s_dir_bytes, (off_t)b3b_dir_off) == (ssize_t)s_dir_bytes);
        CHECK(pwrite(sfd2, root32, sizeof root32, (off_t)b3b_pidx_off) == (ssize_t)sizeof root32);
        close(sfd2);
        CHECK(tilefile_open(spath2, &tf) == TILEFILE_CORRUPT);
        unlink(spath2);

        /* B3d: valid header + valid dir + CRC-valid 2-entry pidx where entry 1 has out-of-range zoom prefix (z=1, prefix=99). */
        uint64_t b3d_dir_off = s_pyr_off + 64u;
        uint64_t b3d_pidx_off = b3d_dir_off + s_dir_bytes;
        uint64_t b3d_file_sz = b3d_pidx_off + 2u * GPT2_PENTRY_WIRE_SIZE;
        unsigned char bad_pidx[2u * GPT2_PENTRY_WIRE_SIZE];
        memset(bad_pidx, 0, sizeof bad_pidx);
        memcpy(bad_pidx, root32, GPT2_PENTRY_WIRE_SIZE);
        put_le64(bad_pidx + 32u + 0u, (UINT64_C(1) << 48) | 99u); /* z=1 allows prefix 0..3 only */
        put_le64(bad_pidx + 32u + 8u, s_pyr_off + 16u);
        put_le64(bad_pidx + 32u + 16u, GPT2_MIN_PYR_THRESH);
        put_le32(bad_pidx + 32u + 24u, 16u);
        put_le64(hdr + 288u, 2u);
        put_le64(hdr + 312u, b3d_dir_off);
        put_le64(hdr + 320u, b3d_pidx_off);
        put_le64(hdr + 328u, b3d_file_sz);
        put_le32(hdr + 340u, (uint32_t)crc32(0, bad_pidx, (uInt)sizeof bad_pidx));
        recompute_hdr_crc(hdr);

        char spath4[64] = "/tmp/gpstiles-sparse-b3d-XXXXXX";
        int sfd4 = mkstemp(spath4);
        CHECK(sfd4 >= 0);
        CHECK(ftruncate(sfd4, (off_t)b3d_file_sz) == 0);
        CHECK(pwrite(sfd4, hdr, GPT2_HEADER_SIZE, 0) == (ssize_t)GPT2_HEADER_SIZE);
        CHECK(pwrite(sfd4, sdir, (size_t)s_dir_bytes, (off_t)b3d_dir_off) == (ssize_t)s_dir_bytes);
        CHECK(pwrite(sfd4, bad_pidx, sizeof bad_pidx, (off_t)b3d_pidx_off) == (ssize_t)sizeof bad_pidx);
        close(sfd4);
        CHECK(tilefile_open(spath4, &tf) == TILEFILE_CORRUPT);
        unlink(spath4);
        free(sdir);

        /* B3c: valid header (pidx_count=1, 64B pyr section) + > 16 MiB directory sparse bomb where
         *      first 32 & last 2 block_offs pass stack probes, while interior block_offs[33] == 0
         *      -> offset-first streaming pre-check rejects on first 256 KiB read with zero large malloc. */
        uint64_t big_b = 900000u; /* dir_bytes = 18,000,008 > 16 MiB */
        uint64_t big_pts = big_b * FOR64_SUPER;
        uint64_t big_pyr = GPT2_HEADER_SIZE + big_b * sb_len;
        uint64_t big_dir_off = big_pyr + 64u;
        uint64_t big_dir_bytes = big_b * 20u + 8u;
        uint64_t big_pidx_off = big_dir_off + big_dir_bytes;
        uint64_t big_end = big_pidx_off + GPT2_PENTRY_WIRE_SIZE;
        memcpy(hdr, good, GPT2_HEADER_SIZE);
        put_le64(hdr + 24u, big_pts);
        put_le64(hdr + 272u, GPT2_MAX_PYR_THRESH);
        put_le64(hdr + 280u, big_b);
        put_le64(hdr + 288u, 1u);
        put_le64(hdr + 296u, GPT2_HEADER_SIZE);
        put_le64(hdr + 304u, big_pyr);
        put_le64(hdr + 312u, big_dir_off);
        put_le64(hdr + 320u, big_pidx_off);
        put_le64(hdr + 328u, big_end);
        put_le32(hdr + 336u, 0u);
        put_le32(hdr + 340u, 0u);
        recompute_hdr_crc(hdr);

        char spath3[64] = "/tmp/gpstiles-sparse-b3c-XXXXXX";
        int sfd3 = mkstemp(spath3);
        CHECK(sfd3 >= 0);
        CHECK(ftruncate(sfd3, (off_t)big_end) == 0);
        CHECK(pwrite(sfd3, hdr, GPT2_HEADER_SIZE, 0) == (ssize_t)GPT2_HEADER_SIZE);
        unsigned char first33[33u * 8u];
        for (size_t i = 0; i <= 32u; i++)
            put_le64(first33 + i * 8u, GPT2_HEADER_SIZE + (uint64_t)i * sb_len);
        CHECK(pwrite(sfd3, first33, sizeof first33, (off_t)(big_dir_off + big_b * 8u)) == (ssize_t)sizeof first33);
        unsigned char tail16[16];
        put_le64(tail16, big_pyr - sb_len);
        put_le64(tail16 + 8u, big_pyr);
        CHECK(pwrite(sfd3, tail16, sizeof tail16, (off_t)(big_dir_off + (2u * big_b - 1u) * 8u)) == 16);
        close(sfd3);
        CHECK(tilefile_open(spath3, &tf) == TILEFILE_CORRUPT);
        unlink(spath3);
    }

    /* Impossible superblock section size (< min_sb_total) rejected in header before dir allocation. */
    memcpy(mut, good, sz);
    put_le64(mut + 304, GPT2_HEADER_SIZE + 100u);
    recompute_hdr_crc(mut);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_CORRUPT);

    /* ---- Part C: CRC-VALID structural violations (recomputed CRCs so every validator runs!) ---- */

    /* C1. Non-monotonic first_keys[] with valid dir_crc32 + header_crc32 -> TILEFILE_CORRUPT. */
    memcpy(mut, good, sz);
    put_le64(mut + dir_off + 8u, le64(mut + dir_off) - 1u); /* first_keys[1] < first_keys[0] */
    recompute_dir_and_hdr(mut);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_CORRUPT);

    /* C2. Invalid block_offs[1] (length < for64_min_bytes) with valid dir_crc32 + header_crc32. */
    memcpy(mut, good, sz);
    put_le64(mut + dir_off + block_cnt * 8u + 8u, GPT2_HEADER_SIZE + 10u);
    recompute_dir_and_hdr(mut);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_CORRUPT);

    /* C3. Non-ascending pidx tile_key (swap entries 1 and 2) with valid pidx_crc32 + header_crc32. */
    memcpy(mut, good, sz);
    unsigned char swap32[GPT2_PENTRY_WIRE_SIZE];
    memcpy(swap32, mut + pidx_off + GPT2_PENTRY_WIRE_SIZE, GPT2_PENTRY_WIRE_SIZE);
    memcpy(mut + pidx_off + GPT2_PENTRY_WIRE_SIZE, mut + pidx_off + 2u * GPT2_PENTRY_WIRE_SIZE, GPT2_PENTRY_WIRE_SIZE);
    memcpy(mut + pidx_off + 2u * GPT2_PENTRY_WIRE_SIZE, swap32, GPT2_PENTRY_WIRE_SIZE);
    recompute_pidx_and_hdr(mut);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_CORRUPT);

    /* C4. Empty-sibling spoofed dense tile (move a leaf entry to a genuinely empty sibling under its
     * parent, verified empty before mutating) with valid CRCs -> rejected on open. */
    {
        struct tilefile tf_good;
        CHECK(tilefile_check(good, sz, &tf_good) == TILEFILE_OK);
        size_t leaf_i = (size_t)pidx_cnt - 1u;
        uint64_t leaf_tk = le64(good + pidx_off + leaf_i * GPT2_PENTRY_WIRE_SIZE);
        unsigned leaf_z = (unsigned)(leaf_tk >> 48);
        uint64_t leaf_pref = leaf_tk & ((UINT64_C(1) << 48) - 1u);
        uint64_t prev_tk = le64(good + pidx_off + (leaf_i - 1u) * GPT2_PENTRY_WIRE_SIZE);
        CHECK(leaf_z >= 2u);
        int checked_empty_sibling = 0;
        for (uint64_t alt = 0; alt < 4u; alt++) {
            uint64_t cand_pref = (leaf_pref & ~UINT64_C(3)) | alt;
            if (cand_pref == leaf_pref)
                continue;
            uint64_t cand_tk = ((uint64_t)leaf_z << 48) | cand_pref;
            if (cand_tk <= prev_tk)
                continue;
            uint32_t ax = 0, ay = 0;
            geo_split(cand_pref, &ax, &ay);
            uint64_t lo_i = 0, hi_i = 0;
            CHECK(tilefile_find_tile(&tf_good, leaf_z, ax, ay, &lo_i, &hi_i) == 0);
            if (hi_i != lo_i)
                continue; /* sibling isn't empty; try next */
            memcpy(mut, good, sz);
            put_le64(mut + pidx_off + leaf_i * GPT2_PENTRY_WIRE_SIZE, cand_tk);
            recompute_pidx_and_hdr(mut);
            CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_CORRUPT);
            checked_empty_sibling = 1;
            break;
        }
        CHECK(checked_empty_sibling == 1);
        tilefile_close(&tf_good);
    }

    /* C5a. tile_points exceeding first_keys[] max_possible -> rejected on open. */
    memcpy(mut, good, sz);
    put_le64(mut + pidx_off + GPT2_PENTRY_WIRE_SIZE + 16u, n);
    recompute_pidx_and_hdr(mut);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_CORRUPT);

    /* C5b. Genuine parent-child sum violation: two z=1 children each inflated WITHIN their own
     * first_keys[] slack (passing interval bounds), whose sum exceeds root tile_points -> rejected! */
    {
        size_t sn = 10000u;
        uint64_t *twoq = malloc(sn * sizeof *twoq);
        CHECK(twoq != NULL);
        uint64_t q0 = geo_code(0x10000000u, 0x10000000u); /* z=1 prefix 0 */
        uint64_t q1 = geo_code(0x90000000u, 0x10000000u); /* z=1 prefix 1 */
        for (size_t i = 0; i < 5000u; i++)
            twoq[i] = q0;
        for (size_t i = 5000u; i < sn; i++)
            twoq[i] = q1;
        size_t tsz = 0;
        unsigned char *tbuf = build_bytes(twoq, sn, sn, BUILD_FORMAT_V2, GPT2_MIN_PYR_THRESH, &tsz, NULL);
        CHECK(tbuf != NULL);
        uint64_t tpidx = le64(tbuf + 320u);
        CHECK_EQ_U64((UINT64_C(1) << 48) | 0u, le64(tbuf + tpidx + GPT2_PENTRY_WIRE_SIZE));
        CHECK_EQ_U64((UINT64_C(1) << 48) | 1u, le64(tbuf + tpidx + 2u * GPT2_PENTRY_WIRE_SIZE));
        /* SB0=[0..4095](q0), SB1=[4096..8191](q0->q1), SB2=[8192..9999](q1):
         * q0 interval allows [4097..8192]; q1 interval allows [1..5903].
         * Setting both to 5500 passes BOTH per-tile interval bounds, but 5500+5500=11000 > 10000! */
        put_le64(tbuf + tpidx + GPT2_PENTRY_WIRE_SIZE + 16u, 5500u);
        put_le64(tbuf + tpidx + 2u * GPT2_PENTRY_WIRE_SIZE + 16u, 5500u);
        recompute_pidx_and_hdr(tbuf);
        CHECK(tilefile_check(tbuf, tsz, &tf) == TILEFILE_CORRUPT);
        free(tbuf);
        free(twoq);
    }

    /* C6. Non-contiguous pyramid blob offset with valid pidx_crc32 + header_crc32. */
    memcpy(mut, good, sz);
    put_le64(mut + pidx_off + 8u, le64(mut + pidx_off + 8u) + 1u);
    recompute_pidx_and_hdr(mut);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_CORRUPT);

    /* C7. Superblock boundary mismatch (keys[0] != first_keys[0]) with VALID block CRC + dir CRC! */
    {
        uint64_t sv[4] = {100u, 104u, 108u, 112u};
        size_t ssz = 0;
        unsigned char *sbuf = build_bytes(sv, 4, 4, BUILD_FORMAT_V2, 131072, &ssz, NULL);
        CHECK(sbuf != NULL);
        uint64_t sdir = le64(sbuf + 312);
        put_le64(sbuf + sdir, 99u); /* first_keys[0] = 99 != decoded keys[0] (100) */
        recompute_dir_and_hdr(sbuf);
        CHECK(tilefile_check(sbuf, ssz, &tf) == TILEFILE_OK);
        CHECK(tilefile_read_code(&tf, 0, &code) != 0); /* boundary check rejects! */
        tilefile_close(&tf);
        free(sbuf);
    }

    /* C8. Valid-FOR64 silent delta bit flip: ONLY superblock CRC-32 catches it! */
    {
        uint64_t sv[4] = {100u, 104u, 108u, 112u};
        size_t ssz = 0;
        unsigned char *sbuf = build_bytes(sv, 4, 4, BUILD_FORMAT_V2, 131072, &ssz, NULL);
        CHECK(sbuf != NULL);
        uint64_t decoded_check[4];
        sbuf[GPT2_HEADER_SIZE + 11u] ^= 0x01u;
        CHECK(for64_decode_super(sbuf + GPT2_HEADER_SIZE, 13u, 4u, decoded_check) == 0);
        CHECK_EQ_U64(105u, decoded_check[1]);
        CHECK(tilefile_check(sbuf, ssz, &tf) == TILEFILE_OK);
        CHECK(tilefile_read_code(&tf, 1, &code) != 0);
        tilefile_close(&tf);
        free(sbuf);
    }

    /* C9. CRC-valid pyramid blob with consecutive zero-runs & non-minimal LEB128 -> RENDER_DATA_ERROR! */
    {
        /* Replace root blob (last blob in [pyr_off, dir_off), entry 0 of pidx) with malformed canonical tokens
         * of the exact same byte length? Build a tiny 4096-point identical-spot dataset whose root blob is tiny,
         * then craft a consecutive-zero-run blob and a non-minimal LEB128 blob with valid CRCs! */
        size_t ksz = 0;
        uint64_t *same = malloc(4096u * sizeof *same);
        CHECK(same != NULL);
        uint64_t one = geo_code(bx, by);
        for (size_t i = 0; i < 4096u; i++)
            same[i] = one;
        unsigned char *kbuf = build_bytes(same, 4096u, 4096u, BUILD_FORMAT_V2, 4096u, &ksz, NULL);
        CHECK(kbuf != NULL);
        uint64_t kpidx = le64(kbuf + 320);
        uint64_t root_off = le64(kbuf + kpidx + 8u);
        uint32_t root_len = le32(kbuf + kpidx + 24u);
        CHECK(root_len >= 4u);

        /* Craft consecutive zero-run blob of exact length root_len? Even easier: encode two zero runs + count
         * in a fresh buffer of size root_len by patching: 0x03 (zrun 1), 0x03 (zrun 1) -> fails consecutive check! */
        unsigned char *kmut = malloc(ksz);
        CHECK(kmut != NULL);
        memcpy(kmut, kbuf, ksz);
        kmut[root_off] = 0x03u;
        kmut[root_off + 1u] = 0x03u;
        put_le32(kmut + kpidx + 28u, (uint32_t)crc32(0, kmut + root_off, root_len));
        recompute_pidx_and_hdr(kmut);
        CHECK(tilefile_check(kmut, ksz, &tf) == TILEFILE_OK);
        CHECK(render_tile(&tf, 0, 0, 0, &png, &png_sz, &pts) == RENDER_DATA_ERROR);
        tilefile_close(&tf);

        /* Craft overlong non-minimal LEB128 (0x83, 0x00) with valid CRC -> RENDER_DATA_ERROR! */
        memcpy(kmut, kbuf, ksz);
        kmut[root_off] = 0x83u;
        kmut[root_off + 1u] = 0x00u;
        put_le32(kmut + kpidx + 28u, (uint32_t)crc32(0, kmut + root_off, root_len));
        recompute_pidx_and_hdr(kmut);
        CHECK(tilefile_check(kmut, ksz, &tf) == TILEFILE_OK);
        CHECK(render_tile(&tf, 0, 0, 0, &png, &png_sz, &pts) == RENDER_DATA_ERROR);
        tilefile_close(&tf);

        free(kmut);
        free(kbuf);
        free(same);
    }

    /* C10. Corrupt superblock & corrupt pyramid payloads -> error on read/area/render. */
    memcpy(mut, good, sz);
    mut[sb_off + 10u] ^= 0x04u;
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_OK);
    CHECK(tilefile_read_code(&tf, 0, &code) != 0);
    struct area_box tiny = {bx, by, bx + 1000u, by + 1000u, 0, 0, 0, 0};
    CHECK(area_count_checked(&tf, &tiny, &cnt, NULL) == AREA_DATA_ERROR);
    struct collect_ctx cc = {NULL, 0, 0};
    CHECK(rows_in_box(&tf, NULL, &tiny, 0, 0, 0, 0, 10, collect_emit, &cc, NULL) == AREA_DATA_ERROR);
    tilefile_close(&tf);

    memcpy(mut, good, sz);
    uint64_t root_off = le64(good + pidx_off + 8u);
    mut[root_off] ^= 0x02u;
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_OK);
    CHECK(render_tile(&tf, 0, 0, 0, &png, &png_sz, &pts) == RENDER_DATA_ERROR);
    CHECK(png == NULL);
    tilefile_close(&tf);

    /* C11. Missing dense leaf pyramid entry (valid CRCs and contiguous layout) -> RENDER_DATA_ERROR. */
    {
        size_t drop_i = (size_t)pidx_cnt;
        unsigned max_z = 0;
        for (size_t i = 0; i < (size_t)pidx_cnt; i++) {
            uint64_t tk = le64(good + pidx_off + i * GPT2_PENTRY_WIRE_SIZE);
            unsigned z = (unsigned)(tk >> 48);
            if (z > max_z) {
                max_z = z;
                drop_i = i;
            }
        }
        CHECK(max_z >= 1u && drop_i < (size_t)pidx_cnt);
        const unsigned char *dropped = good + pidx_off + drop_i * GPT2_PENTRY_WIRE_SIZE;
        uint64_t drop_tk = le64(dropped);
        uint64_t drop_off = le64(dropped + 8u);
        uint32_t drop_len = le32(dropped + 24u);
        CHECK_EQ_U64(pyr_off, drop_off);

        size_t new_sz = sz - drop_len - GPT2_PENTRY_WIRE_SIZE;
        unsigned char *miss = malloc(new_sz);
        CHECK(miss != NULL);
        memcpy(miss, good, (size_t)pyr_off);
        memcpy(miss + pyr_off, good + pyr_off + drop_len, (size_t)(pidx_off - (pyr_off + drop_len)));
        uint64_t new_dir_off = dir_off - drop_len;
        uint64_t new_pidx_off = pidx_off - drop_len;
        size_t out_i = 0;
        for (size_t i = 0; i < (size_t)pidx_cnt; i++) {
            if (i == drop_i)
                continue;
            unsigned char *dst = miss + new_pidx_off + out_i * GPT2_PENTRY_WIRE_SIZE;
            memcpy(dst, good + pidx_off + i * GPT2_PENTRY_WIRE_SIZE, GPT2_PENTRY_WIRE_SIZE);
            put_le64(dst + 8u, le64(dst + 8u) - drop_len);
            out_i++;
        }
        put_le64(miss + 288u, pidx_cnt - 1u);
        put_le64(miss + 312u, new_dir_off);
        put_le64(miss + 320u, new_pidx_off);
        put_le64(miss + 328u, new_sz);
        recompute_pidx_and_hdr(miss);

        CHECK(tilefile_check(miss, new_sz, &tf) == TILEFILE_OK);
        uint64_t drop_pref = drop_tk & ((UINT64_C(1) << 48) - 1u);
        uint32_t tx = 0, ty = 0;
        geo_split(drop_pref, &tx, &ty);
        CHECK(render_tile(&tf, max_z, tx, ty, &png, &png_sz, &pts) == RENDER_DATA_ERROR);
        CHECK(png == NULL);
        tilefile_close(&tf);
        free(miss);
    }

    /* C12. File truncated after open -> pread() catches EOF cleanly (never SIGBUS / crash). */
    char path[64];
    CHECK(write_temp_file(good, sz, path) == 0);
    CHECK(tilefile_open(path, &tf) == TILEFILE_OK);
    CHECK(truncate(path, (off_t)GPT2_HEADER_SIZE) == 0);
    CHECK(tilefile_read_code(&tf, 0, &code) != 0);
    CHECK(render_tile(&tf, 0, 0, 0, &png, &png_sz, &pts) == RENDER_DATA_ERROR);
    tilefile_close(&tf);
    unlink(path);

    /* C13. Adjacent z=24 sibling spoof (4,096 pts in (24,0,0), 1 pt in (24,1,0); checksummed pidx
     * reassigns the 4,096-pt leaf to (24,1,0)): passes open-time interval slack, MUST fail on first
     * render_tile so render X-Points can never disagree with count! */
    {
        size_t an = FOR64_SUPER + 1u;
        uint64_t *adj = calloc(an, sizeof *adj);
        CHECK(adj != NULL);
        adj[FOR64_SUPER] = UINT64_C(1) << 16; /* z=24 tile (1, 0), prefix 1 */
        size_t asz = 0;
        unsigned char *abuf = build_bytes(adj, an, an, BUILD_FORMAT_V2, GPT2_MIN_PYR_THRESH, &asz, NULL);
        CHECK(abuf != NULL);
        uint64_t apidx_cnt = le64(abuf + 288u);
        uint64_t apidx_off = le64(abuf + 320u);
        size_t last = (size_t)apidx_cnt - 1u;
        CHECK_EQ_U64((UINT64_C(24) << 48) | 0u, le64(abuf + apidx_off + last * GPT2_PENTRY_WIRE_SIZE));
        CHECK_EQ_U64(FOR64_SUPER, le64(abuf + apidx_off + last * GPT2_PENTRY_WIRE_SIZE + 16u));
        put_le64(abuf + apidx_off + last * GPT2_PENTRY_WIRE_SIZE, (UINT64_C(24) << 48) | 1u);
        recompute_pidx_and_hdr(abuf);
        CHECK(tilefile_check(abuf, asz, &tf) == TILEFILE_OK);
        uint64_t lo_i = 0, hi_i = 0;
        CHECK(tilefile_find_tile(&tf, 24u, 1u, 0u, &lo_i, &hi_i) == 0);
        CHECK_EQ_U64(1u, hi_i - lo_i);
        CHECK(render_tile(&tf, 24u, 1u, 0u, &png, &png_sz, &pts) == RENDER_DATA_ERROR);
        CHECK(png == NULL);
        tilefile_close(&tf);
        free(abuf);
        free(adj);
    }

    /* C14. Forged first_keys[] hiding a populated tile:
     * (a) 1-superblock file with first_keys[0] forged into a later quadrant;
     * (b) 2-superblock file with truthful first_keys[0] and forged first_keys[1] hiding a tile
     *     in superblock 1 (0 < ul < nb). BOTH count and render must detect corruption! */
    {
        uint64_t sv[4] = {100u, 104u, 108u, 112u};
        size_t ssz = 0;
        unsigned char *sbuf = build_bytes(sv, 4, 4, BUILD_FORMAT_V2, 131072, &ssz, NULL);
        CHECK(sbuf != NULL);
        uint64_t sdir = le64(sbuf + 312u);
        put_le64(sbuf + sdir, UINT64_C(1) << 62); /* forged into quadrant 1, hiding tile (18,0,0) */
        recompute_dir_and_hdr(sbuf);
        CHECK(tilefile_check(sbuf, ssz, &tf) == TILEFILE_OK);
        uint64_t lo_i = 0, hi_i = 0;
        CHECK(tilefile_find_tile(&tf, 18u, 0u, 0u, &lo_i, &hi_i) != 0);
        CHECK(render_tile(&tf, 18u, 0u, 0u, &png, &png_sz, &pts) == RENDER_DATA_ERROR);
        CHECK(png == NULL);
        tilefile_close(&tf);
        free(sbuf);
    }
    {
        size_t tn = FOR64_SUPER + 1u;
        uint64_t *tv = calloc(tn, sizeof *tv);
        CHECK(tv != NULL);
        for (size_t i = 0; i < FOR64_SUPER; i++)
            tv[i] = 100u; /* SB 0: tile (1, 0, 0) */
        tv[FOR64_SUPER] = (UINT64_C(1) << 62) + 100u; /* SB 1: tile (1, 1, 0) */
        size_t tsz = 0;
        unsigned char *tbuf = build_bytes(tv, tn, tn, BUILD_FORMAT_V2, 131072, &tsz, NULL);
        CHECK(tbuf != NULL);
        uint64_t tdir = le64(tbuf + 312u);
        put_le64(tbuf + tdir + 8u, (UINT64_C(3) << 62) + 100u); /* forge first_keys[1] into quad 3 */
        recompute_dir_and_hdr(tbuf);
        CHECK(tilefile_check(tbuf, tsz, &tf) == TILEFILE_OK);
        uint64_t lo_i = 0, hi_i = 0;
        /* Querying tile (1, 1, 0) gives s_lo=0, ul=1, s_hi=0 (0 < ul < nb): BOTH count and render must fail! */
        CHECK(tilefile_find_tile(&tf, 1u, 1u, 0u, &lo_i, &hi_i) != 0);
        CHECK(render_tile(&tf, 1u, 1u, 0u, &png, &png_sz, &pts) == RENDER_DATA_ERROR);
        CHECK(png == NULL);
        tilefile_close(&tf);
        free(tbuf);
        free(tv);
    }

    free(mut);
    free(good);
    free(vals);
}

struct reentrant_scan_ctx {
    struct gpt2_cursor *cur;
    struct blkcache *cache;
    uint64_t dataset_id;
    const uint64_t *expected;
    size_t n;
    size_t pos;
    int bad;
};

static int reentrant_scan_cb(const uint64_t *keys, size_t n, void *arg)
{
    struct reentrant_scan_ctx *ctx = (struct reentrant_scan_ctx *)arg;
    for (size_t i = 0; i < n; i++) {
        if (ctx->pos >= ctx->n || keys[i] != ctx->expected[ctx->pos]) {
            ctx->bad = 1;
            return 1;
        }
        ctx->pos++;
    }
    /* Force cache to relinquish the scanned entry's own cache reference AND displace cursor pin_ent[]
     * / uncached slot[] mid-scan! If gpt2_scan borrowed pin_ent[] instead of holding its own pin,
     * ASan deterministically catches heap-use-after-free on the very next 64-key sub-block! */
    if (ctx->cache != NULL)
        blkcache_purge(ctx->cache, ctx->dataset_id);
    for (size_t sb = 0; sb < 5u; sb++) {
        size_t idx = sb * FOR64_SUPER + 7u;
        if (idx >= ctx->n)
            break;
        uint64_t got = 0;
        if (gpt2_read_code(ctx->cur, (uint64_t)idx, &got) != 0 || got != ctx->expected[idx]) {
            ctx->bad = 1;
            return 1;
        }
    }
    if (ctx->cache != NULL)
        blkcache_purge(ctx->cache, ctx->dataset_id);
    return 0;
}

static void gpt2_scan_reentrant_callback_safety(void)
{
    const size_t n = 5u * FOR64_SUPER + 137u;
    uint64_t *vals = malloc(n * sizeof *vals);
    CHECK(vals != NULL);
    for (size_t i = 0; i < n; i++)
        vals[i] = (uint64_t)i * 7919u + 17u;

    size_t sz = 0;
    unsigned char *buf = build_bytes(vals, n, n, BUILD_FORMAT_V2, 131072, &sz, NULL);
    CHECK(buf != NULL);

    /* Test both uncached (slot[] displacement) and 2 MiB cached (pin_ent[2] active + purge-on-cb). */
    for (int mode = 0; mode < 2; mode++) {
        struct gpt2_file *g = NULL;
        CHECK(gpt2_open_buf(buf, sz, &g, NULL) == TILEFILE_OK);
        struct blkcache *cache = NULL;
        if (mode == 1) {
            cache = blkcache_new(2u);
            CHECK(cache != NULL);
            gpt2_set_cache(g, cache);
        }
        struct gpt2_cursor *cur = gpt2_cursor_acquire(g);
        CHECK(cur != NULL);
        struct reentrant_scan_ctx ctx = {
            .cur = cur,
            .cache = cache,
            .dataset_id = gpt2_dataset_id(g),
            .expected = vals,
            .n = n,
            .pos = 0u,
            .bad = 0,
        };
        CHECK(gpt2_scan(cur, 0u, (uint64_t)n, reentrant_scan_cb, &ctx) == 0);
        CHECK(ctx.bad == 0);
        CHECK_EQ_U64(ctx.pos, n);
        gpt2_cursor_release(cur);
        gpt2_close(g);
        blkcache_free(cache);
    }

    free(buf);
    free(vals);
}

static void gpt2_build_is_gpt_recognizes_v2(void)
{
    unsigned char h[16];
    memset(h, 0, sizeof h);
    memcpy(h, GPT2_MAGIC, 8);
    put_le32(h + 8, 0u);
    put_le32(h + 12, GPT2_HEADER_SIZE);
    CHECK(build_is_gpt(h) == 1);
    put_le32(h + 8, GPT2_VERSION);
    CHECK(build_is_gpt(h) == 1);
    put_le32(h + 8, 3u);
    CHECK(build_is_gpt(h) == 0);
    put_le32(h + 8, GPT2_VERSION);
    put_le32(h + 12, 256u);
    CHECK(build_is_gpt(h) == 0);
}

struct bypass_race_arg {
    struct gpt2_file *g;
    const uint64_t *ref_counts;
    uint64_t ref_pts;
    unsigned tid;
    _Atomic int *failed;
};

static void *bypass_race_worker(void *arg)
{
    struct bypass_race_arg *a = (struct bypass_race_arg *)arg;
    uint64_t *cnts = calloc(GPT2_TILE_PIXELS, sizeof *cnts);
    if (cnts == NULL) {
        atomic_store_explicit(a->failed, 1, memory_order_relaxed);
        return NULL;
    }
    for (unsigned i = 0u; i < 60u; i++) {
        if (a->tid == 0u)
            gpt2_set_bypass_cache(a->g, (i & 1u) != 0u);
        if (a->tid == 1u && (i % 10u) == 0u)
            gpt2_purge_cache(a->g);
        struct gpt2_cursor *cur = gpt2_cursor_acquire(a->g);
        if (cur == NULL) {
            atomic_store_explicit(a->failed, 1, memory_order_relaxed);
            break;
        }
        uint64_t pts = 0u;
        int rc = gpt2_tile_counts(cur, 0u, 0u, 0u, cnts, &pts);
        gpt2_cursor_release(cur);
        if (rc != 0 || pts != a->ref_pts || memcmp(cnts, a->ref_counts, GPT2_TILE_PIXELS * sizeof *cnts) != 0) {
            atomic_store_explicit(a->failed, 1, memory_order_relaxed);
            break;
        }
    }
    free(cnts);
    return NULL;
}

static void gpt2_concurrent_bypass_cache_toggle_matches_oracle(void)
{
    const size_t n = 3u * FOR64_SUPER + 77u;
    uint64_t *vals = malloc(n * sizeof *vals);
    CHECK(vals != NULL);
    for (size_t i = 0u; i < n; i++)
        vals[i] = geo_code((uint32_t)((i * 2654435761u) & 0xFFFFFFFFu), (uint32_t)((i * 2246822519u) & 0xFFFFFFFFu));
    size_t sz = 0u;
    unsigned char *buf = build_bytes(vals, n, n, BUILD_FORMAT_V2, 131072u, &sz, NULL);
    CHECK(buf != NULL);

    struct gpt2_file *g = NULL;
    CHECK(gpt2_open_buf(buf, sz, &g, NULL) == TILEFILE_OK);
    struct blkcache *cache = blkcache_new(2u);
    CHECK(cache != NULL);
    gpt2_set_cache(g, cache);

    uint64_t *ref_counts = calloc(GPT2_TILE_PIXELS, sizeof *ref_counts);
    CHECK(ref_counts != NULL);
    uint64_t ref_pts = 0u;
    struct gpt2_cursor *rcur = gpt2_cursor_acquire(g);
    CHECK(rcur != NULL && gpt2_tile_counts(rcur, 0u, 0u, 0u, ref_counts, &ref_pts) == 0);
    CHECK_EQ_U64((uint64_t)n, ref_pts);
    gpt2_cursor_release(rcur);

    _Atomic int failed = 0;
    pthread_t tids[8];
    struct bypass_race_arg args[8];
    unsigned started = 0u;
    for (unsigned t = 0u; t < 8u; t++) {
        args[t] = (struct bypass_race_arg){.g = g, .ref_counts = ref_counts, .ref_pts = ref_pts, .tid = t, .failed = &failed};
        if (pthread_create(&tids[t], NULL, bypass_race_worker, &args[t]) != 0)
            break;
        started++;
    }
    for (unsigned t = 0u; t < started; t++)
        pthread_join(tids[t], NULL);
    CHECK_EQ_U64(8u, started);
    CHECK(atomic_load_explicit(&failed, memory_order_acquire) == 0);

    free(ref_counts);
    gpt2_close(g);
    blkcache_free(cache);
    free(buf);
    free(vals);
}

const struct check_case gpt2_cases[] = {
    {"gpt2_empty_boundaries_and_limit_stop",
     "empty/boundary superblock off-by-one, duplicate-straddling lower_bound bug, limit=4096 extra block read, or tilefile_open mapping .gpt2",
     gpt2_empty_boundaries_and_limit_stop},
    {"gpt2_sparse_pyramid_matches_brute_force_and_v1",
     "Morton/row-major pixel mixup, bottom-up pyramid downsample drift vs brute force, or non-deterministic multi-run .gpt2 builds",
     gpt2_sparse_pyramid_matches_brute_force_and_v1},
    {"gpt2_rejects_corrupt_crc_and_crc_valid_structural_violations",
     "CRC-32 bypass, sparse-file OOM, empty-sibling pyramid spoofing, bad directory/pidx/blob structure with valid CRCs, or post-open truncation crash",
     gpt2_rejects_corrupt_crc_and_crc_valid_structural_violations},
    {"gpt2_scan_reentrant_callback_safety",
     "gpt2_scan losing or freeing its superblock buffer when a callback reads other superblocks on the same cursor",
     gpt2_scan_reentrant_callback_safety},
    {"gpt2_build_is_gpt_recognizes_v2",
     "feeding a finished or unfinished .gpt2 into build as a .pts file",
     gpt2_build_is_gpt_recognizes_v2},
    {"gpt2_concurrent_bypass_cache_toggle_matches_oracle",
     "data race or stale cache/verified-bit corruption when toggling gpt2_set_bypass_cache and purging mid-query under 8 threads (step 27)",
     gpt2_concurrent_bypass_cache_toggle_matches_oracle},
};
const size_t gpt2_cases_count = sizeof gpt2_cases / sizeof gpt2_cases[0];
