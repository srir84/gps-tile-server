/* Unit tests for src/render.c (TESTING.md §9, step 4): pixel counts for a hand-made tile, colors at known
 * points of the log scale, and a PNG taken apart chunk by chunk (CRCs, size, every pixel). */
#include "suites.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "area.h"
#include "build.h"
#include "geo.h"
#include "gpt2.h"
#include "render.h"
#include "tilefile.h"
#include "wm.h"

static uint64_t counts[RENDER_PIXELS];

static int compare_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* Tile 10/843/388 (Beijing): its pixel (px, py) starts at world (843 * 256 + px, 388 * 256 + py) << 14. */
static uint64_t beijing(uint32_t px, uint32_t py, uint32_t dx, uint32_t dy)
{
    return geo_code(((843u * 256 + px) << 14) + dx, ((388u * 256 + py) << 14) + dy);
}

static void pixel_counts_of_a_hand_made_tile(void)
{
    /* 1 point at the top left, 3 at the top right, 9 at the bottom left (inside the pixel, not on its
     * corner), 2 at the bottom right's last unit, and 1 just east of the tile. */
    uint64_t codes[16] = {beijing(0, 0, 0, 0)};
    size_t n = 1;
    for (int i = 0; i < 3; i++)
        codes[n++] = beijing(255, 0, 0, 0);
    for (int i = 0; i < 9; i++)
        codes[n++] = beijing(0, 255, 5, 9);
    codes[n++] = beijing(255, 255, (1u << 14) - 1, (1u << 14) - 1);
    codes[n++] = beijing(255, 255, (1u << 14) - 1, (1u << 14) - 1);
    codes[n++] = geo_code((843u * 256 + 256) << 14, 388u * 256 << 14);
    qsort(codes, n, sizeof codes[0], compare_u64);
    static unsigned char file[BUILD_HEADER_SIZE + 8 * 16];
    struct build_header h; /* stats a build could write: the whole world, at most 1 point per pixel */
    memset(&h, 0, sizeof h);
    h.count = n;
    h.max_x = h.max_y = h.view_max_x = h.view_max_y = UINT32_MAX;
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++)
        h.max_pixel_count[z] = 1;
    build_encode_header(&h, file);
    for (size_t i = 0; i < n; i++) {
        for (int k = 0; k < 8; k++)
            file[BUILD_HEADER_SIZE + 8 * i + (size_t)k] = (unsigned char)(codes[i] >> (8 * k));
    }
    struct tilefile tf;
    CHECK(tilefile_check(file, BUILD_HEADER_SIZE + 8 * n, &tf) == TILEFILE_OK);
    CHECK_EQ_U64(15, render_count(&tf, 10, 843, 388, counts));
    CHECK_EQ_U64(1, counts[0]);               /* (0, 0): the top left */
    CHECK_EQ_U64(3, counts[255]);             /* (255, 0): the top right */
    CHECK_EQ_U64(9, counts[255 * 256]);       /* (0, 255): the bottom left */
    CHECK_EQ_U64(2, counts[255 * 256 + 255]); /* (255, 255) */
    uint64_t total = 0;
    for (size_t i = 0; i < RENDER_PIXELS; i++)
        total += counts[i];
    CHECK_EQ_U64(15, total); /* nothing anywhere else */
    CHECK_EQ_U64(1, render_count(&tf, 10, 844, 388, counts)); /* the point east of the tile */
    CHECK_EQ_U64(1, counts[0]);
    CHECK_EQ_U64(16, render_count(&tf, 0, 0, 0, counts)); /* zoom 0: all of them, in one pixel */
}

static void colors_follow_the_log_scale(void)
{
    struct {
        uint64_t count;
        uint64_t max;
        unsigned char rgba[4];
    } cases[] = {
        {0, 100, {0, 0, 0, 0}},                            /* empty: transparent */
        {1, 100, {0x8c, 0x29, 0x81, 255}},                 /* t = 0: the bottom color, still opaque */
        {10, 10000, {0xb7, 0x37, 0x79, 255}},              /* t = 1/4: the second stop */
        {10, 100, {0xde, 0x49, 0x68, 255}},                /* t = 1/2: the middle stop */
        {1000, 10000, {0xfe, 0x9f, 0x6d, 255}},            /* t = 3/4 */
        {100, 100, {0xfc, 0xfd, 0xbf, 255}},               /* t = 1: the densest pixel gets the top color */
        {500, 100, {0xfc, 0xfd, 0xbf, 255}},               /* more than the header's max: stays at the top */
        {1, 1, {0xfc, 0xfd, 0xbf, 255}},                   /* max 1: every point is the densest */
        {1, 0, {0xfc, 0xfd, 0xbf, 255}},                   /* a header that says 0: no division by log(0) */
        {UINT32_MAX, UINT64_MAX, {0xde, 0x49, 0x68, 255}}, /* ln(2^32) / ln(2^64): t = 1/2, no overflow */
        {8, 256, {203, 64, 113, 255}}, /* t = 3/8, halfway between 2 stops: 202.5 and 112.5 round up */
        {1ull << 33, 1ull << 33, {0xfc, 0xfd, 0xbf, 255}}, /* 8 billion points: still the top color (no 32-bit cap) */
        {1ull << 32, 1ull << 34, {252, 231, 172, 255}},    /* t = 32/34; a 32-bit count would be 0: transparent */
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        unsigned char c[4];
        render_color(cases[i].count, cases[i].max, c);
        CHECK(memcmp(c, cases[i].rgba, 4) == 0);
    }
    uint64_t points;
    unsigned char *png = NULL;
    size_t size;
    struct tilefile none = {0};
    CHECK(render_tile(&none, GEO_MAX_ZOOM + 1, 0, 0, &png, &size, &points) == -1); /* no tile there: refused */
    CHECK(render_tile(&none, 3, 8, 0, &png, &size, &points) == -1);
    CHECK(render_tile(&none, 3, 0, 8, &png, &size, &points) == -1);
    CHECK(png == NULL);
}

static uint32_t be32(const unsigned char *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* c, c^2, c^3 ... below 2^53 in p[1], p[2], p[3] ... Returns how many. */
static unsigned powers(uint64_t c, uint64_t p[54])
{
    unsigned n = 0;
    for (uint64_t v = 1; v < (UINT64_C(1) << 53) / c;)
        p[++n] = v *= c;
    return n;
}

/* Of c^j points where the densest pixel has c^k, the share on the log scale is the fraction j / k. So here the right color, and the right
 * shade of a comparison, are found in whole numbers. */
static void what_lies_between_two_shades_goes_up(void)
{
    static const int stops[5][3] = {{0x8c, 0x29, 0x81}, {0xb7, 0x37, 0x79}, {0xde, 0x49, 0x68}, {0xfe, 0x9f, 0x6d}, {0xfc, 0xfd, 0xbf}};
    uint64_t p[54];
    unsigned wrong = 0, between = 0;
    for (uint64_t c = 2; c < 3000; c++) {
        unsigned top = powers(c, p);
        for (unsigned k = 1; k <= top; k++) {
            for (unsigned j = 1; j <= k; j++) {
                unsigned stop = 4 * j / k < 4 ? 4 * j / k : 3;
                unsigned char got[4];
                render_color(p[j], p[k], got);
                for (int i = 0; i < 3; i++) {
                    int times_2k = 2 * (stops[stop][i] * (int)k + (stops[stop + 1][i] - stops[stop][i]) * (int)(4 * j - stop * k)) + (int)k;
                    between += times_2k % (int)(2 * k) == 0;
                    wrong += got[i] != times_2k / (int)(2 * k);
                }
            }
        }
    }
    CHECK_EQ_U64(0, wrong);
    CHECK(between > 300);

    static uint64_t none[RENDER_PIXELS], some[RENDER_PIXELS];
    static unsigned char raw[256 * 257];
    between = 0;
    for (uint64_t c = 2; c < 120; c++) {
        unsigned top = powers(c, p);
        for (unsigned j = 1; j <= top; j++)
            some[j] = p[j];
        for (unsigned k = 1; k <= top; k++) {
            for (int less = 0; less < 2; less++) {
                unsigned char *png = NULL;
                size_t size = 0, at = 8;
                uLongf raw_size = sizeof raw;
                CHECK(area_render_diff_png(less ? some : none, less ? none : some, p[k], &png, &size) == 0);
                while (at + 12 < size && memcmp(png + at + 4, "IDAT", 4) != 0)
                    at += 12 + be32(png + at);
                CHECK(at + 12 < size && uncompress(raw, &raw_size, png + at + 8, be32(png + at)) == Z_OK && raw_size == sizeof raw);
                for (unsigned j = 1; j <= k; j++) { /* 31 steps from the first shade of a rise (color 33) or of a drop (color 1) to the last */
                    between += (62 * j + k) % (2 * k) == 0;
                    wrong += raw[1 + j] != (less ? 1 : 33) + (62 * j + k) / (2 * k);
                }
                free(png);
            }
        }
        memset(some, 0, sizeof some[0] * 54);
    }
    CHECK_EQ_U64(0, wrong);
    CHECK(between > 500);
}

/* Validates every PNG chunk, CRC, IHDR/PLTE/tRNS/IDAT/IEND ordering, and every decoded RGBA pixel
 * against render_color(counts[i], max). Checks exact color_type (3 or 6) and, when color_type == 3 and
 * want_entries > 0, the exact PLTE entry count. */
static void verify_png_pixels(const unsigned char *png, size_t size, const uint64_t *tile_counts, uint64_t max,
                              unsigned char want_color_type, unsigned want_entries)
{
    static const unsigned char signature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    CHECK(size > 8u + 25u + 12u + 12u && memcmp(png, signature, 8) == 0);
    if (size <= 8u + 25u + 12u + 12u || memcmp(png, signature, 8) != 0)
        return;

    size_t at = 8, chunks = 0;
    unsigned char color_type = 0;
    int ihdr_ok = 0, plte_ok = 0, trns_ok = 0, idat_ok = 0, iend_ok = 0;
    unsigned plte_entries = 0;
    unsigned char plte[3 * 256];
    unsigned char alpha[256];
    memset(alpha, 255, sizeof alpha);

    size_t raw_cap = 256u * 1025u;
    unsigned char *raw = malloc(raw_cap);
    CHECK(raw != NULL);
    if (raw == NULL)
        return;
    uLongf raw_size = (uLongf)raw_cap;

    int ok = 1;
    while (ok && at + 12u <= size) {
        uint32_t length = be32(png + at);
        const unsigned char *type = png + at + 4, *data = png + at + 8;
        if (at + 12u + length > size || be32(data + length) != (uint32_t)crc32(0, type, length + 4)) {
            ok = 0;
            break;
        }
        if (chunks == 0 && memcmp(type, "IHDR", 4) == 0 && length == 13) {
            color_type = data[9];
            ihdr_ok = be32(data) == 256 && be32(data + 4) == 256 && data[8] == 8 &&
                      (color_type == 3 || color_type == 6) && data[10] == 0 && data[11] == 0 && data[12] == 0;
        } else if (memcmp(type, "PLTE", 4) == 0 && color_type == 3 && chunks == 1 &&
                   length >= 3 && length <= 768 && (length % 3u) == 0u) {
            plte_entries = length / 3u;
            memcpy(plte, data, length);
            plte_ok = 1;
        } else if (memcmp(type, "tRNS", 4) == 0 && color_type == 3 && chunks == 2 &&
                   length >= 1 && length <= plte_entries) {
            memcpy(alpha, data, length);
            trns_ok = 1;
        } else if (memcmp(type, "IDAT", 4) == 0) {
            uLongf expect_raw = color_type == 3 ? (uLongf)(256u * 257u) : (uLongf)(256u * 1025u);
            idat_ok = uncompress(raw, &raw_size, data, length) == Z_OK && raw_size == expect_raw;
        } else if (memcmp(type, "IEND", 4) == 0) {
            iend_ok = length == 0 && at + 12u == size;
        } else {
            ok = 0;
        }
        at += 12u + length;
        chunks++;
    }
    CHECK(ok && ihdr_ok && idat_ok && iend_ok);
    CHECK_EQ_U64(want_color_type, color_type);
    if (want_color_type == 3) {
        CHECK(plte_ok && trns_ok && chunks == 5u);
        if (want_entries > 0)
            CHECK_EQ_U64(want_entries, plte_entries);
        CHECK_EQ_U64(0, alpha[0]);
        /* Also prove exact v1.0.0 deterministic raster-order PLTE entries & palette indices! */
        unsigned char exp_plte[3 * 256] = {0};
        unsigned exp_n = 1u;
        for (size_t py = 0; py < 256u; py++) {
            CHECK_EQ_U64(0, raw[py * 257u]);
            for (size_t px = 0; px < 256u; px++) {
                unsigned idx = raw[py * 257u + 1u + px];
                CHECK(idx < plte_entries);
                unsigned char got[4] = {plte[3u * idx], plte[3u * idx + 1u], plte[3u * idx + 2u], alpha[idx]};
                unsigned char want[4];
                render_color(tile_counts[py * 256u + px], max, want);
                CHECK(memcmp(got, want, 4) == 0);
                unsigned want_idx = 0u;
                if (tile_counts[py * 256u + px] > 0u) {
                    for (unsigned k = 1u; k < exp_n; k++) {
                        if (memcmp(exp_plte + 3u * k, want, 3) == 0) {
                            want_idx = k;
                            break;
                        }
                    }
                    if (want_idx == 0u) {
                        CHECK(exp_n < 256u);
                        want_idx = exp_n++;
                        memcpy(exp_plte + 3u * want_idx, want, 3);
                    }
                }
                CHECK_EQ_U64(want_idx, idx);
            }
        }
        CHECK_EQ_U64(exp_n, plte_entries);
        CHECK(memcmp(plte, exp_plte, 3u * exp_n) == 0);
    } else {
        CHECK(chunks == 3u);
        for (size_t py = 0; py < 256u; py++) {
            CHECK_EQ_U64(0, raw[py * 1025u]);
            for (size_t px = 0; px < 256u; px++) {
                unsigned char want[4];
                render_color(tile_counts[py * 256u + px], max, want);
                CHECK(memcmp(raw + py * 1025u + 1u + 4u * px, want, 4) == 0);
            }
        }
    }
    free(raw);
}

static void a_png_has_valid_chunks_and_every_pixel(void)
{
    memset(counts, 0, sizeof counts);
    counts[0] = 1;
    counts[256 + 7] = 50;
    counts[RENDER_PIXELS - 1] = 2500;
    unsigned char *png = NULL;
    size_t size = 0;
    CHECK(render_png(counts, 2500, &png, &size) == 0);
    verify_png_pixels(png, size, counts, 2500, 3, 4);
    free(png);
}

static void indexed_png_covers_empty_single_255_cutoff_and_rgba_fallback(void)
{
    unsigned char *png = NULL, *png2 = NULL;
    size_t size = 0, size2 = 0;

    /* 1. Empty tile -> color_type 3, PLTE 1 entry (0,0,0), tRNS=[0], every pixel transparent. */
    memset(counts, 0, sizeof counts);
    CHECK(render_png(counts, 1000, &png, &size) == 0);
    verify_png_pixels(png, size, counts, 1000, 3, 1);
    free(png);

    /* 2. Single non-empty color across all 65,536 pixels (no empty pixels) -> index 0 still reserved. */
    for (size_t i = 0; i < RENDER_PIXELS; i++)
        counts[i] = 7;
    CHECK(render_png(counts, 100, &png, &size) == 0);
    verify_png_pixels(png, size, counts, 100, 3, 2);
    free(png);

    /* 3. Exact 255 / 256 color cutoff at max=1000: collect first count producing each distinct RGB. */
    uint64_t distinct_counts[260];
    uint32_t seen_rgb[260];
    unsigned found = 0;
    for (uint64_t v = 1; v <= 1000 && found < 256u; v++) {
        unsigned char c[4];
        render_color(v, 1000, c);
        uint32_t rgb = ((uint32_t)c[0] << 16) | ((uint32_t)c[1] << 8) | (uint32_t)c[2];
        int dup = 0;
        for (unsigned k = 0; k < found; k++) {
            if (seen_rgb[k] == rgb) {
                dup = 1;
                break;
            }
        }
        if (!dup) {
            seen_rgb[found] = rgb;
            distinct_counts[found++] = v;
        }
    }
    CHECK_EQ_U64(256, found);

    /* 3a. Exactly 255 distinct non-empty colors + empty pixels -> indexed (PLTE length 768 = 256 entries). */
    memset(counts, 0, sizeof counts);
    for (unsigned i = 0; i < 255u; i++)
        counts[i] = distinct_counts[i];
    CHECK(render_png(counts, 1000, &png, &size) == 0);
    CHECK(render_png(counts, 1000, &png2, &size2) == 0);
    CHECK(size == size2 && memcmp(png, png2, size) == 0); /* deterministic raster-order palette */
    verify_png_pixels(png, size, counts, 1000, 3, 256);
    free(png);
    free(png2);

    /* 3b. Exactly 255 distinct non-empty colors with NO empty pixels -> still indexed (256 entries). */
    for (size_t i = 0; i < RENDER_PIXELS; i++)
        counts[i] = distinct_counts[i % 255u];
    CHECK(render_png(counts, 1000, &png, &size) == 0);
    verify_png_pixels(png, size, counts, 1000, 3, 256);
    free(png);

    /* 3c. Adding the 256th distinct non-empty color -> automatic 32-bit RGBA fallback (color_type 6). */
    memset(counts, 0, sizeof counts);
    for (unsigned i = 0; i < 256u; i++)
        counts[i] = distinct_counts[i];
    CHECK(render_png(counts, 1000, &png, &size) == 0);
    verify_png_pixels(png, size, counts, 1000, 6, 0);
    free(png);

    /* 4. Counts 1..1000 (TESTING §9): > 255 distinct colors -> automatic RGBA fallback, exact pixels. */
    memset(counts, 0, sizeof counts);
    for (size_t i = 0; i < 1000u; i++)
        counts[i * 17u] = i + 1u;
    CHECK(render_png(counts, 1000, &png, &size) == 0);
    verify_png_pixels(png, size, counts, 1000, 6, 0);
    free(png);

    /* 5. Back-to-back max changes (0 -> 1 -> 10 -> 1000 -> 100000 -> 10) on the same thread prove
     *    TLS small_rgb[] / small_max / memo_dirty never leak stale colors across tiles. */
    static const uint64_t max_seq[] = {0u, 1u, 10u, 1000u, 100000u, 10u, 0u};
    for (size_t mi = 0; mi < sizeof max_seq / sizeof max_seq[0]; mi++) {
        memset(counts, 0, sizeof counts);
        counts[0] = 1u;
        counts[3] = 2u;
        counts[7] = 50u;
        counts[19] = 255u;
        counts[31] = 256u;
        counts[99] = 4096u;
        CHECK(render_png(counts, max_seq[mi], &png, &size) == 0);
        verify_png_pixels(png, size, counts, max_seq[mi], 3, 0);
        free(png);
    }
}

struct mt_render_arg {
    uint64_t *tile_counts;
    uint64_t max;
    unsigned char *png;
    size_t size;
    int rc;
};

static void *mt_render_worker(void *arg)
{
    struct mt_render_arg *a = arg;
    a->rc = render_png(a->tile_counts, a->max, &a->png, &a->size);
    return NULL;
}

static void indexed_png_memo_handles_collisions_64bit_counts_extremes_and_threads(void)
{
    unsigned char *png = NULL;
    size_t size = 0;

    /* 1. 65,536 distinct counts (1..65,536) force 64 collisions per 1,024-slot memo bucket. */
    for (size_t i = 0; i < RENDER_PIXELS; i++)
        counts[i] = (uint64_t)i + 1u;
    CHECK(render_png(counts, RENDER_PIXELS, &png, &size) == 0);
    verify_png_pixels(png, size, counts, RENDER_PIXELS, 6, 0);
    free(png);

    /* 2. 64-bit counts that share low 32 bits (1 vs (1<<32)+1) must never alias in memo. */
    memset(counts, 0, sizeof counts);
    counts[0] = 1u;
    counts[1] = (UINT64_C(1) << 32) + 1u;
    counts[2] = UINT64_C(1) << 40;
    CHECK(render_png(counts, UINT64_C(1) << 40, &png, &size) == 0);
    verify_png_pixels(png, size, counts, UINT64_C(1) << 40, 3, 4);
    free(png);

    /* 3. UINT64_MAX, max=0, max=1, and count > max clamping. */
    memset(counts, 0, sizeof counts);
    counts[10] = UINT64_MAX;
    CHECK(render_png(counts, UINT64_MAX, &png, &size) == 0);
    verify_png_pixels(png, size, counts, UINT64_MAX, 3, 2);
    free(png);

    memset(counts, 0, sizeof counts);
    counts[0] = 1;
    counts[1] = 5;
    counts[2] = UINT64_C(1) << 40;
    CHECK(render_png(counts, 0, &png, &size) == 0);
    verify_png_pixels(png, size, counts, 0, 3, 2);
    free(png);
    CHECK(render_png(counts, 1, &png, &size) == 0);
    verify_png_pixels(png, size, counts, 1, 3, 2);
    free(png);
    CHECK(render_png(counts, 10, &png, &size) == 0);
    verify_png_pixels(png, size, counts, 10, 3, 4);
    free(png);

    /* 4. Reentrancy: 8 concurrent pthreads rendering mixed indexed + RGBA tiles match single-threaded bytes. */
    struct mt_render_arg args[8];
    pthread_t threads[8];
    memset(args, 0, sizeof args);
    int alloc_ok = 1;
    for (int t = 0; t < 8; t++) {
        args[t].tile_counts = calloc(RENDER_PIXELS, sizeof(uint64_t));
        if (args[t].tile_counts == NULL) {
            alloc_ok = 0;
            break;
        }
        args[t].max = t % 2 == 0 ? 500u : 1000u;
        args[t].rc = -1;
        if (t % 2 == 0) {
            for (size_t i = 0; i < 200u; i++)
                args[t].tile_counts[i * 100u + (size_t)t] = (i % 50u) + 1u;
        } else {
            for (size_t i = 0; i < 1000u; i++)
                args[t].tile_counts[i * 19u + (size_t)t] = i + 1u;
        }
    }
    int started = 0;
    if (alloc_ok) {
        for (; started < 8; started++) {
            if (pthread_create(&threads[started], NULL, mt_render_worker, &args[started]) != 0)
                break;
        }
    }
    for (int t = 0; t < started; t++)
        pthread_join(threads[t], NULL);
    int all_started = alloc_ok && started == 8;
    for (int t = 0; t < 8; t++) {
        if (all_started) {
            CHECK(args[t].rc == 0 && args[t].png != NULL);
            if (args[t].rc == 0 && args[t].png != NULL) {
                unsigned char *ref = NULL;
                size_t ref_sz = 0;
                CHECK(render_png(args[t].tile_counts, args[t].max, &ref, &ref_sz) == 0);
                CHECK(args[t].size == ref_sz && memcmp(args[t].png, ref, ref_sz) == 0);
                free(ref);
            }
        }
        free(args[t].png);
        free(args[t].tile_counts);
    }
    CHECK(all_started);
}

/* The pixel counts by walking every point of the tile: what render_count gave before step 13. */
static void count_by_walking(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y, uint64_t *out)
{
    memset(out, 0, RENDER_PIXELS * sizeof out[0]);
    uint64_t first, end;
    tilefile_tile(tf, zoom, x, y, &first, &end);
    for (uint64_t i = first; i < end; i++) {
        uint32_t wx, wy;
        geo_split(tilefile_code(tf, i), &wx, &wy);
        out[((wy >> (24 - zoom)) & 0xFF) << 8 | ((wx >> (24 - zoom)) & 0xFF)]++;
    }
}

#define DENSE_POINTS 600000 /* more than a whole tile's 262,144 before it is cut */
static void dense_tiles_count_the_same_as_walking_every_point(void)
{
    /* Clusters of every size, from one spot (all points in one pixel at every zoom) to the whole world, so that the
     * splitting goes from the tile down to single pixels, stops part way, or walks. */
    uint64_t *codes = malloc(DENSE_POINTS * sizeof *codes);
    unsigned char *file = malloc(BUILD_HEADER_SIZE + 8 * (size_t)DENSE_POINTS);
    uint64_t *walked = malloc(RENDER_PIXELS * sizeof *walked);
    CHECK(codes != NULL && file != NULL && walked != NULL);
    if (codes == NULL || file == NULL || walked == NULL)
        goto done;
    for (size_t i = 0; i < DENSE_POINTS;) {
        uint32_t cx = (uint32_t)check_rand(), cy = (uint32_t)check_rand();
        unsigned spread = (unsigned)(check_rand() % 33), size = 1 + (unsigned)(check_rand() % 300000);
        uint32_t mask = spread == 32 ? UINT32_MAX : (uint32_t)((1ull << spread) - 1);
        for (unsigned k = 0; k < size && i < DENSE_POINTS; k++, i++) {
            uint64_t r = check_rand();
            codes[i] = geo_code(cx ^ ((uint32_t)r & mask), cy ^ ((uint32_t)(r >> 32) & mask));
        }
    }
    qsort(codes, DENSE_POINTS, sizeof codes[0], compare_u64);
    struct build_header h;
    memset(&h, 0, sizeof h);
    h.count = DENSE_POINTS;
    h.max_x = h.max_y = h.view_max_x = h.view_max_y = UINT32_MAX;
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++)
        h.max_pixel_count[z] = 1;
    build_encode_header(&h, file);
    for (size_t i = 0; i < DENSE_POINTS; i++) {
        for (int k = 0; k < 8; k++)
            file[BUILD_HEADER_SIZE + 8 * i + (size_t)k] = (unsigned char)(codes[i] >> (8 * k));
    }
    struct tilefile tf;
    CHECK(tilefile_check(file, BUILD_HEADER_SIZE + 8 * (size_t)DENSE_POINTS, &tf) == TILEFILE_OK);
    for (int t = 0; t < 300; t++) {
        unsigned zoom = (unsigned)(check_rand() % (GEO_MAX_ZOOM + 1));
        struct geo_tile tile = geo_tile_of(codes[check_rand() % DENSE_POINTS], zoom);
        uint64_t points = render_count(&tf, zoom, tile.x, tile.y, counts);
        count_by_walking(&tf, zoom, tile.x, tile.y, walked);
        uint64_t total = 0;
        for (size_t p = 0; p < RENDER_PIXELS; p++)
            total += counts[p];
        CHECK(memcmp(counts, walked, RENDER_PIXELS * sizeof counts[0]) == 0);
        CHECK_EQ_U64(points, total);
        if (memcmp(counts, walked, RENDER_PIXELS * sizeof counts[0]) != 0)
            break;
    }
    /* A tile with no point: all 0. */
    CHECK_EQ_U64(0, render_count(&tf, 24, 0, 0, counts)); /* first: it clears counts (Codex, step 13) */
    uint64_t any = 0;
    for (size_t p = 0; p < RENDER_PIXELS; p++)
        any |= counts[p];
    CHECK_EQ_U64(0, any);
    /* Every point in one spot: at every zoom, one pixel holds them all (cut down to that pixel, never walked). */
    uint32_t sx = 0x12345678u, sy = 0x9ABCDEF0u;
    for (size_t i = 0; i < DENSE_POINTS; i++)
        for (int k = 0; k < 8; k++)
            file[BUILD_HEADER_SIZE + 8 * i + (size_t)k] = (unsigned char)(geo_code(sx, sy) >> (8 * k));
    CHECK(tilefile_check(file, BUILD_HEADER_SIZE + 8 * (size_t)DENSE_POINTS, &tf) == TILEFILE_OK);
    for (unsigned zoom = 0; zoom <= GEO_MAX_ZOOM; zoom++) {
        CHECK_EQ_U64(DENSE_POINTS, render_count(&tf, zoom, (uint32_t)((uint64_t)sx >> (32 - zoom)), (uint32_t)((uint64_t)sy >> (32 - zoom)), counts));
        CHECK_EQ_U64(DENSE_POINTS, counts[((sy >> (24 - zoom)) & 0xFF) << 8 | ((sx >> (24 - zoom)) & 0xFF)]);
    }
done:
    free(codes);
    free(file);
    free(walked);
}

static void unsorted_file_never_reads_past_its_end(void)
{
    /* Exact-sized heap allocation with 300,000 unsorted codes (> 256*256*4 = 262,144 split threshold):
     * forces count_cell() into its quadrant-splitting tilefile_lower_bound() path at zoom 0 so ASan
     * catches any out-of-bounds read at points[n]. */
    const size_t n = 300000;
    unsigned char *buf = malloc(BUILD_HEADER_SIZE + 8 * n);
    CHECK(buf != NULL);
    if (buf == NULL)
        return;
    struct build_header h;
    memset(&h, 0, sizeof h);
    h.count = n;
    h.max_x = h.max_y = h.view_max_x = h.view_max_y = UINT32_MAX;
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++)
        h.max_pixel_count[z] = 1;
    build_encode_header(&h, buf);
    for (size_t i = 0; i < n; i++) {
        uint64_t c = check_rand();
        for (int k = 0; k < 8; k++)
            buf[BUILD_HEADER_SIZE + 8 * i + (size_t)k] = (unsigned char)(c >> (8 * k));
    }
    struct tilefile tf;
    CHECK(tilefile_check(buf, BUILD_HEADER_SIZE + 8 * n, &tf) == TILEFILE_OK);
    static const unsigned zooms[] = {0, 4, 12, 24};
    for (size_t zi = 0; zi < sizeof zooms / sizeof zooms[0]; zi++) {
        unsigned z = zooms[zi];
        unsigned char *png = NULL;
        size_t size = 0;
        uint64_t pts = 0;
        CHECK(render_tile(&tf, z, 0, 0, &png, &size, &pts) == 0);
        CHECK(png != NULL && size > 0 && pts <= n);
        free(png);
    }
    free(buf);
}

/* Verifies that a PNG's IDAT bytes exactly match a fresh standalone deflateInit2(level=1, wbits=15,
 * memLevel=8, want_strategy) over its own inflated scanlines — proving exact deflate strategy/level and
 * zero TLS deflateReset() state leakage across interleaved indexed/RGBA tiles on every zlib build. */
static void verify_idat_matches_fresh_deflate(const unsigned char *png, size_t size, unsigned char want_color_type,
                                              int want_strategy)
{
    size_t at = 8;
    unsigned char color_type = 0;
    const unsigned char *idat = NULL;
    uint32_t idat_len = 0;
    while (at + 12u <= size) {
        uint32_t length = be32(png + at);
        const unsigned char *type = png + at + 4, *data = png + at + 8;
        CHECK(at + 12u + length <= size);
        if (at + 12u + length > size)
            return;
        if (memcmp(type, "IHDR", 4) == 0 && length == 13u)
            color_type = data[9];
        else if (memcmp(type, "IDAT", 4) == 0) {
            idat = data;
            idat_len = length;
        }
        at += 12u + length;
    }
    CHECK_EQ_U64(want_color_type, color_type);
    CHECK(idat != NULL && idat_len > 0u);
    if (idat == NULL || idat_len == 0u)
        return;

    uLongf raw_len = color_type == 3 ? (uLongf)(256u * 257u) : (uLongf)(256u * 1025u);
    unsigned char *raw = malloc((size_t)raw_len);
    CHECK(raw != NULL);
    if (raw == NULL)
        return;
    uLongf got_raw = raw_len;
    CHECK(uncompress(raw, &got_raw, idat, idat_len) == Z_OK && got_raw == raw_len);

    z_stream zs;
    memset(&zs, 0, sizeof zs);
    CHECK(deflateInit2(&zs, 1, Z_DEFLATED, 15, 8, want_strategy) == Z_OK);
    uLong bound = deflateBound(&zs, raw_len);
    unsigned char *ref = malloc((size_t)bound);
    CHECK(ref != NULL);
    if (ref != NULL) {
        zs.next_in = raw;
        zs.avail_in = (uInt)raw_len;
        zs.next_out = ref;
        zs.avail_out = (uInt)bound;
        CHECK(deflate(&zs, Z_FINISH) == Z_STREAM_END);
        CHECK_EQ_U64(zs.total_out, idat_len);
        if (zs.total_out == idat_len)
            CHECK(memcmp(ref, idat, idat_len) == 0);
        free(ref);
    }
    deflateEnd(&zs);
    free(raw);
}

static void render_abi_and_deflate_golden_bytes_determinism(void)
{
    CHECK(strcmp(render_abi(), RENDER_ABI_TAG) == 0);
    CHECK(strstr(render_abi(), "idx=rle1") != NULL && strstr(render_abi(), "rgba=def1") != NULL);

    uint64_t *c_empty = calloc(RENDER_PIXELS, sizeof(uint64_t));
    uint64_t *c_idx = calloc(RENDER_PIXELS, sizeof(uint64_t));
    uint64_t *c_rgba = calloc(RENDER_PIXELS, sizeof(uint64_t));
    CHECK(c_empty != NULL && c_idx != NULL && c_rgba != NULL);
    if (c_empty == NULL || c_idx == NULL || c_rgba == NULL) {
        free(c_empty);
        free(c_idx);
        free(c_rgba);
        return;
    }

    /* Deterministic indexed tile with horizontal runs + isolated points (16 distinct colors). */
    for (size_t py = 10u; py < 240u; py += 15u) {
        for (size_t px = 8u; px < 248u; px++)
            c_idx[py * 256u + px] = ((py / 15u) + 1u) * 40u;
    }
    for (size_t i = 0u; i < 64u; i++)
        c_idx[(i * 997u) % RENDER_PIXELS] = ((i % 15u) + 1u) * 55u;

    /* Deterministic >255-color RGBA tile. */
    for (size_t i = 0u; i < 1000u; i++)
        c_rgba[i * 17u] = i + 1u;

    unsigned char *p_idx1 = NULL, *p_rgba1 = NULL, *p_empty1 = NULL;
    unsigned char *p_idx2 = NULL, *p_rgba2 = NULL, *p_empty2 = NULL;
    size_t s_idx1 = 0, s_rgba1 = 0, s_empty1 = 0;
    size_t s_idx2 = 0, s_rgba2 = 0, s_empty2 = 0;

    /* Interleaved indexed -> RGBA -> empty -> indexed -> RGBA -> empty on one thread. */
    CHECK(render_png(c_idx, 1000u, &p_idx1, &s_idx1) == 0);
    CHECK(render_png(c_rgba, 1000u, &p_rgba1, &s_rgba1) == 0);
    CHECK(render_png(c_empty, 1000u, &p_empty1, &s_empty1) == 0);
    CHECK(render_png(c_idx, 1000u, &p_idx2, &s_idx2) == 0);
    CHECK(render_png(c_rgba, 1000u, &p_rgba2, &s_rgba2) == 0);
    CHECK(render_png(c_empty, 1000u, &p_empty2, &s_empty2) == 0);

    CHECK(s_idx1 == s_idx2 && memcmp(p_idx1, p_idx2, s_idx1) == 0);
    CHECK(s_rgba1 == s_rgba2 && memcmp(p_rgba1, p_rgba2, s_rgba1) == 0);
    CHECK(s_empty1 == s_empty2 && memcmp(p_empty1, p_empty2, s_empty1) == 0);

    verify_png_pixels(p_idx1, s_idx1, c_idx, 1000u, 3, 0);
    verify_png_pixels(p_rgba1, s_rgba1, c_rgba, 1000u, 6, 0);
    verify_png_pixels(p_empty1, s_empty1, c_empty, 1000u, 3, 1);

    /* Independent fresh-deflate strategy/level oracle on EVERY zlib build. */
    verify_idat_matches_fresh_deflate(p_idx1, s_idx1, 3, Z_RLE);
    verify_idat_matches_fresh_deflate(p_rgba1, s_rgba1, 6, Z_DEFAULT_STRATEGY);
    verify_idat_matches_fresh_deflate(p_empty1, s_empty1, 3, Z_RLE);

    /* Pinned golden full-PNG (size, CRC-32) computed independently for vanilla zlib 1.2.11..1.3.1.
     * Note: verify_png_pixels + verify_idat_matches_fresh_deflate above already validate exact chunk order,
     * palette order, every pixel, and exact deflateInit2(level=1, Z_RLE/DEFAULT) output on ALL zlib builds. */
    const char *zv = zlibVersion();
    if (strcmp(zv, "1.2.11") == 0 || strcmp(zv, "1.2.12") == 0 || strcmp(zv, "1.2.13") == 0 ||
        strcmp(zv, "1.3") == 0 || strcmp(zv, "1.3.1") == 0) {
        uint32_t crc_empty = (uint32_t)crc32(0, p_empty1, (uInt)s_empty1);
        uint32_t crc_idx = (uint32_t)crc32(0, p_idx1, (uInt)s_idx1);
        uint32_t crc_rgba = (uint32_t)crc32(0, p_rgba1, (uInt)s_rgba1);
        CHECK_EQ_U64(169u, s_empty1);
        CHECK_EQ_U64(0x1916931eu, crc_empty);
        CHECK_EQ_U64(489u, s_idx1);
        CHECK_EQ_U64(0x9e226140u, crc_idx);
        CHECK_EQ_U64(3006u, s_rgba1);
        CHECK_EQ_U64(0x5498c936u, crc_rgba);
    } else {
        fprintf(stderr, "NOTE test_render: unlisted zlib %s (pinned full-PNG golden skipped; fresh-deflate oracle ran)\n",
                zv);
    }

    free(p_idx1);
    free(p_rgba1);
    free(p_empty1);
    free(p_idx2);
    free(p_rgba2);
    free(p_empty2);
    free(c_empty);
    free(c_idx);
    free(c_rgba);
}

static FILE *render_open_tmp_cb(void *ctx)
{
    (void)ctx;
    return tmpfile();
}

static unsigned char *render_slurp(FILE *f, size_t *sz_out)
{
    if (fflush(f) != 0 || fseek(f, 0, SEEK_END) != 0)
        return NULL;
    long sz = ftell(f);
    if (sz < 0 || fseek(f, 0, SEEK_SET) != 0)
        return NULL;
    unsigned char *b = malloc((size_t)sz + 1u);
    if (b == NULL)
        return NULL;
    if (sz > 0 && fread(b, 1, (size_t)sz, f) != (size_t)sz) {
        free(b);
        return NULL;
    }
    *sz_out = (size_t)sz;
    return b;
}

static void render_tile_max_and_time_max_override_log_scale_on_v1_and_v2(void)
{
    /* Build identical 64-point Beijing tile 10/843/388 (pixels with counts 1, 5, 18, 40) in:
     *   (a) v1 .gpt, (b) untimed .gpt2, (c) timed .gpt2 (with 2 distinct buckets: 0 and 1). */
    uint64_t codes[64];
    uint16_t bkts[64];
    size_t n = 0u;
    static const struct {
        uint32_t px, py;
        unsigned cnt;
    } spec[4] = {
        {1u, 1u, 1u},
        {20u, 30u, 5u},
        {100u, 120u, 18u},
        {240u, 250u, 40u},
    };
    for (size_t si = 0u; si < 4u; si++) {
        for (unsigned k = 0u; k < spec[si].cnt; k++) {
            codes[n] = beijing(spec[si].px, spec[si].py, k, 0u);
            bkts[n] = (uint16_t)(k & 1u);
            n++;
        }
    }
    CHECK_EQ_U64(64u, n);
    /* Sort by code (keep bucket aligned via simple insertion sort on 64 items). */
    for (size_t i = 1u; i < n; i++) {
        uint64_t c = codes[i];
        uint16_t b = bkts[i];
        size_t j = i;
        while (j > 0u && codes[j - 1u] > c) {
            codes[j] = codes[j - 1u];
            bkts[j] = bkts[j - 1u];
            j--;
        }
        codes[j] = c;
        bkts[j] = b;
    }

    /* (a) v1 .gpt */
    unsigned char v1_buf[BUILD_HEADER_SIZE + 8 * 64];
    struct build_header vh;
    memset(&vh, 0, sizeof vh);
    vh.count = n;
    vh.max_x = vh.max_y = vh.view_max_x = vh.view_max_y = UINT32_MAX;
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++)
        vh.max_pixel_count[z] = 40u;
    build_encode_header(&vh, v1_buf);
    for (size_t i = 0u; i < n; i++) {
        for (int k = 0; k < 8; k++)
            v1_buf[BUILD_HEADER_SIZE + 8u * i + (size_t)k] = (unsigned char)(codes[i] >> (8 * k));
    }
    struct tilefile tf_v1;
    CHECK(tilefile_check(v1_buf, sizeof v1_buf, &tf_v1) == TILEFILE_OK);

    /* (b) untimed .gpt2 */
    FILE *fu = tmpfile();
    CHECK(fu != NULL);
    struct gpt2_writer *wu = NULL;
    CHECK(gpt2_writer_start(fu, n, 0u, &wu) == BUILD_OK);
    for (size_t i = 0u; i < n; i++)
        CHECK(gpt2_writer_push(wu, codes[i]) == BUILD_OK);
    CHECK(gpt2_writer_finish(wu, &vh) == BUILD_OK);
    gpt2_writer_free(wu);
    size_t u_sz = 0u;
    unsigned char *u_buf = render_slurp(fu, &u_sz);
    fclose(fu);
    CHECK(u_buf != NULL);
    struct tilefile tf_u;
    CHECK(tilefile_check(u_buf, u_sz, &tf_u) == TILEFILE_OK);

    /* (c) timed .gpt2 */
    FILE *ft = tmpfile();
    CHECK(ft != NULL);
    struct wm_params wp = {1700000000, 1700000010, 1700000000, 10u, 1u, 1u, 0};
    struct wm_tmp_factory tmpf = {render_open_tmp_cb, NULL};
    struct gpt2_writer *wt = NULL;
    CHECK(gpt2_writer_start_timed(ft, n, 0u, &wp, &tmpf, 4u << 20, &wt) == BUILD_OK);
    for (size_t i = 0u; i < n; i++)
        CHECK(gpt2_writer_push_timed(wt, codes[i], wp.t_epoch + (int64_t)bkts[i] * wp.t_step) == BUILD_OK);
    CHECK(gpt2_writer_finish(wt, &vh) == BUILD_OK);
    gpt2_writer_free(wt);
    size_t t_sz = 0u;
    unsigned char *t_buf = render_slurp(ft, &t_sz);
    fclose(ft);
    CHECK(t_buf != NULL);
    struct tilefile tf_t;
    CHECK(tilefile_check(t_buf, t_sz, &tf_t) == TILEFILE_OK);

    /* Check unfiltered render_tile_max across all 3 formats and multiple explicit max scales. */
    const struct tilefile *tfs[3] = {&tf_v1, &tf_u, &tf_t};
    static const uint64_t scales[] = {0u, 1u, 10u, 10000u, UINT64_MAX};
    for (size_t fi = 0u; fi < 3u; fi++) {
        uint64_t ref_pts = 0u;
        CHECK(render_count_checked(tfs[fi], 10u, 843u, 388u, counts, &ref_pts) == RENDER_OK);
        CHECK_EQ_U64(64u, ref_pts);
        for (size_t si = 0u; si < sizeof scales / sizeof scales[0]; si++) {
            uint64_t sc = scales[si];
            unsigned char *got_png = NULL, *ref_png = NULL;
            size_t got_sz = 0u, ref_sz = 0u;
            uint64_t got_pts = 0u;
            CHECK(render_tile_max(tfs[fi], 10u, 843u, 388u, sc, &got_png, &got_sz, &got_pts) == RENDER_OK);
            CHECK_EQ_U64(64u, got_pts);
            uint64_t eff_max = sc == 0u ? tfs[fi]->header.max_pixel_count[10] : sc;
            CHECK(render_png(counts, eff_max, &ref_png, &ref_sz) == 0);
            CHECK(got_sz == ref_sz && memcmp(got_png, ref_png, ref_sz) == 0);
            verify_png_pixels(got_png, got_sz, counts, eff_max, 3, 0);
            free(got_png);
            free(ref_png);
        }
        /* Out-of-bounds tile rejected. */
        unsigned char *bad = NULL;
        size_t bad_sz = 0u;
        uint64_t bad_pts = 0u;
        CHECK(render_tile_max(tfs[fi], 10u, 1024u, 388u, 10u, &bad, &bad_sz, &bad_pts) == RENDER_BAD_TILE);
    }

    /* Check timed render_tile_time_max on bucket 0 only (counts: 1, 3, 9, 20 -> total 33). */
    uint64_t t_counts[RENDER_PIXELS];
    uint64_t t_ref_pts = 0u;
    CHECK(render_count_checked_time(&tf_t, 10u, 843u, 388u, 1700000000, 1700000000, t_counts, &t_ref_pts) == RENDER_OK);
    CHECK_EQ_U64(33u, t_ref_pts);
    for (size_t si = 0u; si < sizeof scales / sizeof scales[0]; si++) {
        uint64_t sc = scales[si];
        unsigned char *got_png = NULL, *ref_png = NULL;
        size_t got_sz = 0u, ref_sz = 0u;
        uint64_t got_pts = 0u;
        CHECK(render_tile_time_max(&tf_t, 10u, 843u, 388u, 1700000000, 1700000000, sc, &got_png, &got_sz, &got_pts) ==
              RENDER_OK);
        CHECK_EQ_U64(33u, got_pts);
        uint64_t eff_max = sc == 0u ? tf_t.header.max_pixel_count[10] : sc;
        CHECK(render_png(t_counts, eff_max, &ref_png, &ref_sz) == 0);
        CHECK(got_sz == ref_sz && memcmp(got_png, ref_png, ref_sz) == 0);
        verify_png_pixels(got_png, got_sz, t_counts, eff_max, 3, 0);
        free(got_png);
        free(ref_png);
    }
    /* render_tile_time_max on untimed .gpt2 or v1 .gpt -> RENDER_BAD_TILE. */
    {
        unsigned char *bad = NULL;
        size_t bad_sz = 0u;
        uint64_t bad_pts = 0u;
        CHECK(render_tile_time_max(&tf_u, 10u, 843u, 388u, 0, 1, 10u, &bad, &bad_sz, &bad_pts) == RENDER_BAD_TILE);
        CHECK(render_tile_time_max(&tf_v1, 10u, 843u, 388u, 0, 1, 10u, &bad, &bad_sz, &bad_pts) == RENDER_BAD_TILE);
    }

    tilefile_close(&tf_t);
    tilefile_close(&tf_u);
    tilefile_close(&tf_v1);
    free(t_buf);
    free(u_buf);
}

const struct check_case render_cases[] = {
    {"pixel_counts_of_a_hand_made_tile",
     "x/y swapped, a pixel off by one, the bottom row drawn at the top, or a point of the next tile drawn in this one",
     pixel_counts_of_a_hand_made_tile},
    {"what_lies_between_two_shades_goes_up",
     "a tile that looks different on another computer, or on the map page, because a color that is exactly half way was once rounded up and once "
     "down (step 46)",
     what_lies_between_two_shades_goes_up},
    {"colors_follow_the_log_scale",
     "a linear scale, stops out of order, halves rounded to even, an empty pixel drawn opaque, log(0) for a max of 0 or 1, counts cut to 32 bits, or a tile outside the world drawn",
     colors_follow_the_log_scale},
    {"a_png_has_valid_chunks_and_every_pixel",
     "a wrong CRC, chunk length or IHDR/PLTE/tRNS field (browsers reject the tile), or pixels shifted by the row filter byte",
     a_png_has_valid_chunks_and_every_pixel},
    {"indexed_png_covers_empty_single_255_cutoff_and_rgba_fallback",
     "missing tRNS transparency on empty tiles, index-0 reservation bug, off-by-one at the 255/256 color cutoff, broken RGBA fallback above 255 colors, or non-deterministic palette order (step 22)",
     indexed_png_covers_empty_single_255_cutoff_and_rgba_fallback},
    {"indexed_png_memo_handles_collisions_64bit_counts_extremes_and_threads",
     "stale memo hit on hash collision, 64-bit count truncated to 32 bits in memo key, max=0/1 or overflow clamping bug, or static-state race across worker threads (step 22)",
     indexed_png_memo_handles_collisions_64bit_counts_extremes_and_threads},
    {"dense_tiles_count_the_same_as_walking_every_point",
     "a dense tile's quarters cut at the wrong code (points in the wrong pixel), a pixel counted twice or lost, or a cell's slice found past its end (step 13)",
     dense_tiles_count_the_same_as_walking_every_point},
    {"unsorted_file_never_reads_past_its_end",
     "render_tile reading past points[count - 1] via tilefile_lower_bound on an unsorted .gpt under ASan",
     unsorted_file_never_reads_past_its_end},
    {"render_abi_and_deflate_golden_bytes_determinism",
     "render_abi mismatch, wrong zlib level/strategy (Z_RLE vs Z_DEFAULT_STRATEGY), TLS deflateReset state leak across indexed/RGBA tiles, or golden PNG byte drift (step 27)",
     render_abi_and_deflate_golden_bytes_determinism},
    {"render_tile_max_and_time_max_override_log_scale_on_v1_and_v2",
     "render_tile_max or render_tile_time_max ignoring explicit ?max=N scale on v1 .gpt, untimed .gpt2, or timed .gpt2, or mishandling max=0/1/saturating/UINT64_MAX (step 28)",
     render_tile_max_and_time_max_override_log_scale_on_v1_and_v2},
};
const size_t render_cases_count = sizeof render_cases / sizeof render_cases[0];
