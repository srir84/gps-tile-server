/* Unit, random and bad-input tests for Wavelet Matrix time index (src/wm.c), timed radix sort
 * (src/radix.c), timed .gpt2 build/read (src/build.c, src/gpt2.c), and timed render/area queries
 * (step 21, DESIGN §9.3). */
#define _POSIX_C_SOURCE 200809L /* fileno, ftruncate, fseeko with -std=c11 */

#include "suites.h"

#include <errno.h>
#include <limits.h>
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
#include "import.h"
#include "radix.h"
#include "render.h"
#include "tilefile.h"
#include "wm.h"

static FILE *open_tmp_cb(void *ctx)
{
    (void)ctx;
    return tmpfile();
}

static FILE *fail_tmp_cb(void *ctx)
{
    (void)ctx;
    errno = ENOSPC;
    return NULL;
}

static uint32_t load_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t load_le64(const unsigned char *p)
{
    return (uint64_t)load_le32(p) | (uint64_t)load_le32(p + 4) << 32;
}

static void store_le16(unsigned char *p, uint16_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
}

static void store_le32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

static void store_le64(unsigned char *p, uint64_t v)
{
    store_le32(p, (uint32_t)v);
    store_le32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t crc32_all(const unsigned char *buf, size_t len)
{
    uint32_t c = 0u;
    while (len > 0) {
        size_t take = len > (16u << 20) ? (16u << 20) : len;
        c = (uint32_t)crc32(c, buf, (uInt)take);
        buf += take;
        len -= take;
    }
    return c;
}

/* Recomputes header_crc32 (bytes 16..19 zeroed) in a mutable .gpt2 buffer. */
static void recompute_gpt2_header_crc(unsigned char *buf)
{
    memset(buf + 16, 0, 4);
    store_le32(buf + 16, crc32_all(buf, GPT2_HEADER_SIZE));
}

/* Recomputes one WM chunk CRC, the section wm_crc32, and the .gpt2 header_crc32 so structural
 * invariants (not just CRC checks) are proven under forged valid checksums. */
static void forge_wm_crcs(unsigned char *buf, size_t size)
{
    uint64_t n = load_le64(buf + 24);
    uint64_t wm_off = load_le64(buf + 344);
    uint64_t wm_bytes = load_le64(buf + 352);
    uint32_t wm_bits = load_le32(buf + 376);
    uint64_t lpl = n / WM_LINE_BITS + 1u;
    uint64_t cpl = (lpl + WM_CHUNK_LINES - 1u) / WM_CHUNK_LINES;
    uint64_t crc_off = WM_HEADER_SIZE + (uint64_t)wm_bits * lpl * WM_LINE_BYTES;
    CHECK(wm_off + wm_bytes == size);
    unsigned char *sec = buf + wm_off;
    for (uint32_t d = 0; d < wm_bits; d++) {
        uint64_t lvl_off = WM_HEADER_SIZE + (uint64_t)d * lpl * WM_LINE_BYTES;
        for (uint64_t c = 0; c < cpl; c++) {
            uint64_t first_line = c * WM_CHUNK_LINES;
            uint64_t lines = lpl - first_line;
            if (lines > WM_CHUNK_LINES)
                lines = WM_CHUNK_LINES;
            uint32_t cc = crc32_all(sec + lvl_off + first_line * WM_LINE_BYTES, (size_t)(lines * WM_LINE_BYTES));
            store_le32(sec + crc_off + ((uint64_t)d * cpl + c) * 4u, cc);
        }
    }
    uint32_t sec_crc = crc32_all(sec, WM_HEADER_SIZE);
    size_t tbl_bytes = (size_t)((uint64_t)wm_bits * cpl * 6u); /* chunk_crcs (4B) + chunk_ones (2B) */
    sec_crc = (uint32_t)crc32(sec_crc, sec + crc_off, (uInt)tbl_bytes);
    store_le32(buf + 372, sec_crc);
    recompute_gpt2_header_crc(buf);
}

/* Writes a timed .pts file from parallel arrays codes[0..n), ts[0..n) and rewinds it. */
static FILE *make_timed_pts(const uint64_t *codes, const int64_t *ts, size_t n)
{
    FILE *f = tmpfile();
    if (f == NULL)
        return NULL;
    unsigned char hdr[IMPORT_TIMED_HEADER_SIZE];
    import_encode_timed_header(hdr, (uint64_t)n);
    if (fwrite(hdr, 1, sizeof hdr, f) != sizeof hdr) {
        fclose(f);
        return NULL;
    }
    unsigned char rec[16];
    for (size_t i = 0; i < n; i++) {
        store_le64(rec, codes[i]);
        store_le64(rec + 8, (uint64_t)ts[i]);
        if (fwrite(rec, 1, 16, f) != 16) {
            fclose(f);
            return NULL;
        }
    }
    if (fflush(f) != 0 || fseeko(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    return f;
}

/* Reads an entire FILE* into a malloc'd buffer. */
static unsigned char *slurp_file(FILE *f, size_t *size_out)
{
    if (fflush(f) != 0 || fseeko(f, 0, SEEK_END) != 0)
        return NULL;
    off_t sz = ftello(f);
    if (sz < 0 || fseeko(f, 0, SEEK_SET) != 0)
        return NULL;
    unsigned char *buf = malloc((size_t)sz + 1u);
    if (buf == NULL)
        return NULL;
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        return NULL;
    }
    *size_out = (size_t)sz;
    return buf;
}

static void wm_params_and_filter_respect_quantized_interval_and_partition_additivity(void)
{
    struct wm_params p;
    uint32_t min_step = 0;

    /* Invalid range t_min > t_max rejected. */
    CHECK(wm_choose_params(100, 99, 0, &p, &min_step) != 0);

    /* All-equal timestamps: wm_bits = 1, max_bucket = 0, step = 1. */
    CHECK(wm_choose_params(1201966568, 1201966568, 0, &p, &min_step) == 0);
    CHECK_EQ_U64(1u, p.t_step);
    CHECK_EQ_U64(1u, p.wm_bits);
    CHECK_EQ_U64(0u, p.max_bucket);
    CHECK(wm_time_min(&p) == 1201966568 && wm_time_max(&p) == 1201966568);

    /* T-Drive 1-week span (~604,800 s): auto picks clean 10 s step (60,481 buckets, 16 bits). */
    CHECK(wm_choose_params(1201966568, 1201966568 + 604800, 0, &p, &min_step) == 0);
    CHECK_EQ_U64(10u, p.t_step);
    CHECK_EQ_U64(16u, p.wm_bits);
    CHECK_EQ_U64(60480u, p.max_bucket);

    /* Too-small explicit step rejected with exact minimum required step. */
    CHECK(wm_choose_params(0, 65536, 1u, &p, &min_step) != 0);
    CHECK_EQ_U64(2u, min_step);
    CHECK(wm_choose_params(0, 65535, 1u, &p, &min_step) == 0);
    CHECK_EQ_U64(65535u, p.max_bucket);

    /* Negative pre-1970 USGS span: 1900..2026 (~4e9 s) -> UB-free unsigned span & clean step. */
    CHECK(wm_choose_params(INT64_C(-2208574800), INT64_C(1790812800), 0, &p, &min_step) == 0);
    CHECK(p.t_step >= 61026u && p.max_bucket <= 65535u && p.wm_bits <= 16u);
    CHECK_EQ_U64(0u, wm_bucket_of(&p, INT64_C(-2208574800)));
    CHECK_EQ_U64(p.max_bucket, wm_bucket_of(&p, INT64_C(1790812800)));

    /* Unaligned sub-step closed-interval rule: epoch=100, step=10, buckets at 100, 110, 120. */
    CHECK(wm_choose_params(100, 125, 10u, &p, NULL) == 0);
    CHECK_EQ_U64(2u, p.max_bucket);
    struct wm_time_filter flt;
    CHECK(wm_make_filter(&p, 110, 100, &flt) != 0); /* t0 > t1 rejected */
    CHECK(wm_make_filter(&p, 50, 99, &flt) == 0 && flt.empty == 1);
    CHECK(wm_make_filter(&p, 101, 109, &flt) == 0 && flt.empty == 1); /* strictly between 100 and 110 */
    CHECK(wm_make_filter(&p, 100, 109, &flt) == 0 && !flt.empty && flt.active && flt.lo == 0u && flt.hi == 0u);
    CHECK(wm_make_filter(&p, 101, 110, &flt) == 0 && !flt.empty && flt.active && flt.lo == 1u && flt.hi == 1u);
    CHECK(wm_make_filter(&p, 121, 500, &flt) == 0 && flt.empty == 1);
    CHECK(wm_make_filter(&p, INT64_MIN, INT64_MAX, &flt) == 0 && !flt.empty && !flt.active);
    CHECK(wm_make_filter(&p, 100, 120, &flt) == 0 && !flt.empty && !flt.active);

    /* Exact partition additivity: count([a, m]) + count([m+1, b]) == count([a, b]) for every integer cut m. */
    CHECK(wm_choose_params(-1000, -1000 + 37 * 17, 17u, &p, NULL) == 0);
    for (int trial = 0; trial < 500; trial++) {
        int64_t a = -1100 + (int64_t)(check_rand() % 900u);
        int64_t b = a + (int64_t)(check_rand() % 400u);
        if (a == b)
            b++;
        int64_t m = a + (int64_t)(check_rand() % (uint64_t)(b - a));
        struct wm_time_filter fab, fam, fmb;
        CHECK(wm_make_filter(&p, a, b, &fab) == 0);
        CHECK(wm_make_filter(&p, a, m, &fam) == 0);
        CHECK(wm_make_filter(&p, m + 1, b, &fmb) == 0);
        uint64_t cab = fab.empty ? 0u : (uint64_t)fab.hi - fab.lo + 1u;
        uint64_t cam = fam.empty ? 0u : (uint64_t)fam.hi - fam.lo + 1u;
        uint64_t cmb = fmb.empty ? 0u : (uint64_t)fmb.hi - fmb.lo + 1u;
        CHECK_EQ_U64(cab, cam + cmb);
    }
}

struct pos_rec {
    uint64_t pos;
    uint16_t bucket;
};

struct pos_collect {
    struct pos_rec *out;
    size_t count;
    size_t cap;
    size_t stop_at;
};

static int collect_pos_cb(uint64_t pos, uint16_t bucket, void *ctx)
{
    struct pos_collect *c = ctx;
    if (c->count < c->cap)
        c->out[c->count] = (struct pos_rec){pos, bucket};
    c->count++;
    return (c->stop_at > 0 && c->count >= c->stop_at) ? 1 : 0;
}

static void check_wm_instance(const uint16_t *buckets, uint64_t n, uint32_t wm_bits, int fd_mode)
{
    uint32_t mask = (1u << wm_bits) - 1u;
    uint32_t max_b = 0;
    for (uint64_t i = 0; i < n; i++)
        if (buckets[i] > max_b)
            max_b = buckets[i];
    struct wm_params p = {
        .t_min = -500,
        .t_max = -500 + (int64_t)max_b * 10,
        .t_epoch = -500,
        .t_step = 10u,
        .wm_bits = wm_bits,
        .max_bucket = max_b,
    };

    FILE *spool = tmpfile();
    FILE *out = tmpfile();
    CHECK(spool != NULL && out != NULL);
    for (uint64_t i = 0; i < n; i++) {
        unsigned char b[2];
        store_le16(b, buckets[i]);
        CHECK(fwrite(b, 1, 2, spool) == 2);
    }
    struct wm_tmp_factory tf = {open_tmp_cb, NULL};
    uint64_t wm_bytes = 0;
    uint32_t wm_crc = 0;
    CHECK(wm_write_section(out, spool, n, &p, &tf, 64u << 20, &wm_bytes, &wm_crc) == BUILD_OK);
    CHECK_EQ_U64(wm_section_bytes(n, wm_bits), wm_bytes);
    fclose(spool);

    unsigned char *buf = NULL;
    size_t buf_sz = 0;
    struct wm_index *wm = NULL;
    if (fd_mode) {
        CHECK(fflush(out) == 0);
        int fd = fileno(out);
        CHECK(fd >= 0);
        CHECK(wm_open(fd, NULL, wm_bytes, n, 0u, wm_bytes, p.t_epoch, p.t_step, p.wm_bits, wm_crc, &wm) == TILEFILE_OK);
    } else {
        buf = slurp_file(out, &buf_sz);
        CHECK_EQ_U64(wm_bytes, buf_sz);
        CHECK(wm_open(-1, buf, wm_bytes, n, 0u, wm_bytes, p.t_epoch, p.t_step, p.wm_bits, wm_crc, &wm) == TILEFILE_OK);
    }
    struct wm_cursor *cur = wm_cursor_new(wm);
    CHECK(cur != NULL);
    CHECK(wm_cursor_is_aligned(cur) == 1);

    /* Boundary check: hi == UINT32_MAX must clamp before hi+1 (no 32-bit wrap to 0). */
    {
        uint64_t got_all = 0, got_from1 = 0, want_from1 = 0;
        for (uint64_t i = 0; i < n; i++)
            if (buckets[i] >= 1u)
                want_from1++;
        CHECK(wm_range_count(cur, 0, n, 0u, UINT32_MAX, &got_all) == 0);
        CHECK_EQ_U64(n, got_all);
        CHECK(wm_range_count(cur, 0, n, 1u, UINT32_MAX, &got_from1) == 0);
        CHECK_EQ_U64(want_from1, got_from1);
    }

    /* Verify wm_select (first, middle, last, absent, out-of-range bucket) + wm_access round-trip. */
    {
        int found = 0;
        uint64_t pos = 0;
        if (max_b < UINT16_MAX)
            CHECK(wm_select(cur, (uint16_t)(max_b + 1u), 0u, &found, &pos) == 0 && found == 0);
        /* Pick up to 16 distinct values present in buckets[] (plus 0 and max_b). */
        uint16_t probes[18];
        size_t np = 0;
        probes[np++] = 0u;
        probes[np++] = (uint16_t)max_b;
        for (size_t i = 0; i < 16u; i++)
            probes[np++] = buckets[check_rand() % n];
        for (size_t pi = 0; pi < np; pi++) {
            uint16_t v = probes[pi];
            uint64_t freq = 0, first_pos = UINT64_MAX, mid_pos = UINT64_MAX, last_pos = UINT64_MAX;
            for (uint64_t i = 0; i < n; i++) {
                if (buckets[i] == v) {
                    if (freq == 0u)
                        first_pos = i;
                    last_pos = i;
                    freq++;
                }
            }
            if (freq == 0u) {
                CHECK(wm_select(cur, v, 0u, &found, &pos) == 0 && found == 0);
                continue;
            }
            uint64_t mid_k = freq / 2u, seen = 0;
            for (uint64_t i = 0; i < n; i++) {
                if (buckets[i] == v) {
                    if (seen == mid_k) {
                        mid_pos = i;
                        break;
                    }
                    seen++;
                }
            }
            CHECK(wm_select(cur, v, 0u, &found, &pos) == 0 && found == 1 && pos == first_pos);
            CHECK(wm_select(cur, v, mid_k, &found, &pos) == 0 && found == 1 && pos == mid_pos);
            CHECK(wm_select(cur, v, freq - 1u, &found, &pos) == 0 && found == 1 && pos == last_pos);
            uint16_t back = 0;
            CHECK(wm_access(cur, last_pos, &back) == 0 && back == v);
            CHECK(wm_select(cur, v, freq, &found, &pos) == 0 && found == 0);
        }
    }

    /* Verify every single position via wm_access on small N, or 256 boundary+random positions on large N. */
    if (n <= 900u) {
        for (uint64_t i = 0; i < n; i++) {
            uint16_t got = 0;
            CHECK(wm_access(cur, i, &got) == 0);
            CHECK_EQ_U64(buckets[i], got);
        }
    } else {
        for (uint64_t i = 0; i < 64u; i++) {
            uint64_t pos = i < 32u ? (i * n / 32u) : (check_rand() % n);
            uint16_t got = 0;
            CHECK(wm_access(cur, pos, &got) == 0);
            CHECK_EQ_U64(buckets[pos], got);
        }
    }

    /* Verify wm_extract across boundary spans. */
    uint16_t *ext = malloc(WM_EXTRACT_MAX * sizeof *ext);
    CHECK(ext != NULL);
    for (int t = 0; t < 16; t++) {
        uint64_t a = check_rand() % (n + 1u);
        uint64_t max_len = n - a;
        if (max_len > WM_EXTRACT_MAX)
            max_len = WM_EXTRACT_MAX;
        uint64_t len = max_len == 0 ? 0 : (check_rand() % (max_len + 1u));
        CHECK(wm_extract(cur, a, a + len, ext) == 0);
        for (uint64_t i = 0; i < len; i++)
            CHECK_EQ_U64(buckets[a + i], ext[i]);
    }
    free(ext);

    /* Random single-interval wm_range_count vs linear scan. */
    for (int q = 0; q < 200; q++) {
        uint64_t a = check_rand() % (n + 1u);
        uint64_t b = check_rand() % (n + 1u);
        if (a > b) {
            uint64_t t = a;
            a = b;
            b = t;
        }
        uint32_t lo = (uint32_t)(check_rand() & mask);
        uint32_t hi = (uint32_t)(check_rand() & mask);
        if (lo > hi) {
            uint32_t t = lo;
            lo = hi;
            hi = t;
        }
        uint64_t want = 0;
        for (uint64_t i = a; i < b; i++)
            if (buckets[i] >= lo && buckets[i] <= hi)
                want++;
        uint64_t got = UINT64_MAX;
        CHECK(wm_range_count(cur, a, b, lo, hi, &got) == 0);
        CHECK_EQ_U64(want, got);
    }

    /* Random batched wm_range_count_many (sorted non-overlapping intervals) vs linear scan. */
    struct wm_interval iv[32];
    uint64_t got_batch[32];
    for (int trial = 0; trial < 40; trial++) {
        size_t k = 1u + (size_t)(check_rand() % 32u);
        uint64_t pos = 0;
        for (size_t i = 0; i < k; i++) {
            uint64_t rem = n - pos;
            uint64_t gap = rem > 0 ? check_rand() % (rem / (k - i) + 1u) : 0u;
            pos += gap;
            uint64_t a = pos;
            rem = n - pos;
            uint64_t len = rem > 0 ? check_rand() % (rem / (k - i) + 1u) : 0u;
            pos += len;
            iv[i] = (struct wm_interval){a, pos};
        }
        uint32_t lo = (uint32_t)(check_rand() & mask);
        uint32_t hi = (uint32_t)(check_rand() & mask);
        if (lo > hi) {
            uint32_t t = lo;
            lo = hi;
            hi = t;
        }
        CHECK(wm_range_count_many(cur, iv, k, lo, hi, got_batch) == 0);
        for (size_t i = 0; i < k; i++) {
            uint64_t want = 0;
            for (uint64_t j = iv[i].a; j < iv[i].b; j++)
                if (buckets[j] >= lo && buckets[j] <= hi)
                    want++;
            CHECK_EQ_U64(want, got_batch[i]);
        }
    }

    /* Verify wm_range_positions ascending order + early stop. */
    struct pos_rec *recs = malloc((size_t)n * sizeof *recs);
    CHECK(recs != NULL);
    uint32_t lo = max_b / 4u, hi = max_b * 3u / 4u;
    struct pos_collect col = {recs, 0, (size_t)n, 0};
    CHECK(wm_range_positions(cur, 0, n, lo, hi, collect_pos_cb, &col) == 0);
    size_t exp = 0;
    for (uint64_t i = 0; i < n; i++) {
        if (buckets[i] >= lo && buckets[i] <= hi) {
            CHECK(exp < col.count);
            CHECK_EQ_U64(i, recs[exp].pos);
            CHECK_EQ_U64(buckets[i], recs[exp].bucket);
            exp++;
        }
    }
    CHECK_EQ_U64(exp, col.count);
    if (exp >= 3u) {
        struct pos_collect early = {recs, 0, (size_t)n, 2u};
        CHECK(wm_range_positions(cur, 0, n, lo, hi, collect_pos_cb, &early) == 1);
        CHECK_EQ_U64(2u, early.count);
    }
    free(recs);

    /* Prove level-synchronous traversal (zero level regressions) on a diverging multi-bit window,
     * and prove same-chunk lines (line 0 and line 10, > WM_GAP_LINES apart but inside chunk 0)
     * coalesce into a single pread() per level in both counting and extraction. */
    if (wm_bits >= 4u && n >= 448u * 11u) {
        uint32_t dlo = 1u, dhi = (1u << wm_bits) - 2u;
        struct wm_interval same_chk[2] = {{0u, 10u}, {448u * 10u, 448u * 10u + 5u}};
        uint64_t sc_cnt[2] = {0, 0};
        wm_cursor_reset_stats(cur);
        CHECK(wm_range_count_many(cur, same_chk, 2u, dlo, dhi, sc_cnt) == 0);
        CHECK_EQ_U64(0u, wm_cursor_level_regressions(cur));
        if (n <= 64u * 448u)
            CHECK_EQ_U64(wm_bits, wm_cursor_io_reads(cur)); /* exactly 1 coalesced read per level! */
        /* Same-chunk extraction: extracting [0, 4096) on a 1-chunk level does 1 read at level 0. */
        uint16_t *ext1 = malloc(4096u * sizeof *ext1);
        CHECK(ext1 != NULL);
        wm_cursor_reset_stats(cur);
        CHECK(wm_extract(cur, 0u, 4096u, ext1) == 0);
        CHECK_EQ_U64(0u, wm_cursor_level_regressions(cur));
        if (n <= 64u * 448u)
            CHECK_EQ_U64(wm_bits, wm_cursor_io_reads(cur));
        free(ext1);
    }

    wm_cursor_free(cur);
    wm_close(wm);
    free(buf);
    fclose(out);
}

static void wm_roundtrip_boundaries_and_random_queries_match_linear_scan(void)
{
    /* Include exact 448-bit line edges AND exact 64-line (28,672-point) 4 KiB chunk boundaries
     * (including n=28672 where the sentinel line sits alone in chunk 1, and n=57344 = 2 full chunks). */
    static const uint64_t sizes[] = {1u, 2u, 447u, 448u, 449u, 896u, 4096u, 4097u,
                                     28671u, 28672u, 28673u, 57344u};
    static const uint32_t bits_list[] = {1u, 2u, 8u, 16u};
    for (size_t si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
        uint64_t n = sizes[si];
        uint16_t *buckets = malloc((size_t)n * sizeof *buckets);
        CHECK(buckets != NULL);
        for (size_t bi = 0; bi < sizeof bits_list / sizeof bits_list[0]; bi++) {
            uint32_t wb = bits_list[bi];
            if (n >= 28671u && (wb == 8u))
                continue; /* keep multi-chunk runtime brisk while covering 1, 2, 16 bits */
            uint32_t mask = (1u << wb) - 1u;
            for (uint64_t i = 0; i < n; i++)
                buckets[i] = (uint16_t)(check_rand() & mask);
            /* Ensure at least one value uses bit (wb - 1) so canonical wm_bits == bit_width(max_bucket). */
            buckets[n - 1u] = (uint16_t)(1u << (wb - 1u));
            /* Alternate buffer mode and fd pread() mode so both paths cover every boundary. */
            check_wm_instance(buckets, n, wb, (int)((si + bi) & 1u));
        }
        /* All-equal timestamps (all 0s -> wm_bits=1). */
        memset(buckets, 0, (size_t)n * sizeof *buckets);
        check_wm_instance(buckets, n, 1u, 1);
        free(buckets);
    }

    /* Super-chunk boundary test: n = 1,835,072 (> 64 chunks * 28,672 pts = 1,835,008) exercises
     * scpl >= 2 (super_prefix1[d * scpl + 1]) in both range counts and wm_select! */
    {
        const uint64_t big_n = UINT64_C(64) * WM_CHUNK_LINES * WM_LINE_BITS + 64u;
        uint16_t *b = malloc((size_t)big_n * sizeof *b);
        CHECK(b != NULL);
        uint64_t c3 = 0, last3 = 0;
        for (uint64_t i = 0; i < big_n; i++) {
            uint16_t v = (uint16_t)((i * 7u + (i >> 10)) & 3u);
            b[i] = v;
            if (v == 3u) {
                c3++;
                last3 = i;
            }
        }
        struct wm_params p = {0, 3, 0, 1u, 2u, 3u};
        FILE *sp = tmpfile(), *out = tmpfile();
        CHECK(sp != NULL && out != NULL);
        unsigned char *tmpbuf = malloc(65536u);
        CHECK(tmpbuf != NULL);
        for (uint64_t off = 0; off < big_n;) {
            uint64_t rem = big_n - off;
            size_t take = rem > 32768u ? 32768u : (size_t)rem;
            for (size_t i = 0; i < take; i++)
                store_le16(tmpbuf + 2u * i, b[off + i]);
            CHECK(fwrite(tmpbuf, 2u, take, sp) == take);
            off += take;
        }
        free(tmpbuf);
        struct wm_tmp_factory tf = {open_tmp_cb, NULL};
        uint64_t wb = 0;
        uint32_t wcrc = 0;
        CHECK(wm_write_section(out, sp, big_n, &p, &tf, 64u << 20, &wb, &wcrc) == BUILD_OK);
        fclose(sp);
        CHECK(fflush(out) == 0);
        struct wm_index *wm = NULL;
        CHECK(wm_open(fileno(out), NULL, wb, big_n, 0u, wb, 0, 1u, 2u, wcrc, &wm) == TILEFILE_OK);
        struct wm_cursor *cur = wm_cursor_new(wm);
        CHECK(cur != NULL);
        uint64_t got_c3 = 0;
        CHECK(wm_range_count(cur, 0u, big_n, 3u, 3u, &got_c3) == 0);
        CHECK_EQ_U64(c3, got_c3);
        int found = 0;
        uint64_t sel_pos = 0;
        CHECK(wm_select(cur, 3u, c3 - 1u, &found, &sel_pos) == 0 && found == 1);
        CHECK_EQ_U64(last3, sel_pos);
        CHECK(sel_pos >= UINT64_C(64) * WM_CHUNK_LINES * WM_LINE_BITS); /* inside super-chunk 1! */
        uint64_t tail_c = 0, want_tail = 0;
        for (uint64_t i = big_n - 1000u; i < big_n; i++)
            if (b[i] == 1u || b[i] == 2u)
                want_tail++;
        CHECK(wm_range_count(cur, big_n - 1000u, big_n, 1u, 2u, &tail_c) == 0);
        CHECK_EQ_U64(want_tail, tail_c);
        wm_cursor_free(cur);
        wm_close(wm);
        fclose(out);
        free(b);
    }
}

static void wm_in_ram_and_streaming_builders_are_byte_identical(void)
{
    static const uint32_t bits_cases[] = {1u, 2u, 5u, 16u};
    const uint64_t n = 10000u;
    for (size_t c = 0; c < sizeof bits_cases / sizeof bits_cases[0]; c++) {
        uint32_t wb = bits_cases[c];
        uint32_t mask = (1u << wb) - 1u;
        FILE *spool = tmpfile();
        CHECK(spool != NULL);
        uint32_t max_b = 0;
        for (uint64_t i = 0; i < n; i++) {
            uint16_t v = (uint16_t)(check_rand() & mask);
            if (v > max_b)
                max_b = v;
            unsigned char b[2];
            store_le16(b, v);
            CHECK(fwrite(b, 1, 2, spool) == 2);
        }
        struct wm_params p = {0, (int64_t)max_b, 0, 1u, wb, max_b};
        struct wm_tmp_factory tf = {open_tmp_cb, NULL};

        FILE *out_ram = tmpfile();
        FILE *out_stream = tmpfile();
        CHECK(out_ram != NULL && out_stream != NULL);
        uint64_t b_ram = 0, b_str = 0;
        uint32_t crc_ram = 0, crc_str = 0;
        CHECK(wm_write_section(out_ram, spool, n, &p, &tf, 64u << 20, &b_ram, &crc_ram) == BUILD_OK);
        CHECK(wm_write_section(out_stream, spool, n, &p, &tf, 0u, &b_str, &crc_str) == BUILD_OK);
        CHECK_EQ_U64(b_ram, b_str);
        CHECK_EQ_U64(crc_ram, crc_str);
        size_t sz_ram = 0, sz_str = 0;
        unsigned char *buf_ram = slurp_file(out_ram, &sz_ram);
        unsigned char *buf_str = slurp_file(out_stream, &sz_str);
        CHECK_EQ_U64(sz_ram, sz_str);
        CHECK(memcmp(buf_ram, buf_str, sz_ram) == 0);
        free(buf_ram);
        free(buf_str);
        fclose(out_ram);
        fclose(out_stream);
        fclose(spool);
    }
}

static int cmp_radix_pair(const void *a, const void *b)
{
    const struct radix_pair *pa = a, *pb = b;
    if (pa->code != pb->code)
        return pa->code < pb->code ? -1 : 1;
    if (pa->tkey != pb->tkey)
        return pa->tkey < pb->tkey ? -1 : 1;
    return 0;
}

static void radix_sort_pairs_matches_qsort_with_heavy_duplicates(void)
{
    static const size_t sizes[] = {0u, 1u, 2u, 31u, 32u, 33u, 4096u, 50000u};
    static const unsigned threads[] = {1u, 2u, 4u};
    for (size_t si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
        size_t n = sizes[si];
        struct radix_pair *orig = malloc((n ? n : 1u) * sizeof *orig);
        struct radix_pair *got = malloc((n ? n : 1u) * sizeof *got);
        struct radix_pair *want = malloc((n ? n : 1u) * sizeof *want);
        CHECK(orig != NULL && got != NULL && want != NULL);
        for (size_t i = 0; i < n; i++) {
            /* Mix heavy duplicate codes (every 4th point shares from 16 hot codes) + edge values. */
            uint64_t r = check_rand();
            uint64_t code = (i % 4u == 0u) ? ((r & 15u) << 58)
                            : (i == 0u)    ? 0u
                            : (i == 1u)    ? UINT64_MAX
                                           : r;
            int64_t ts = (i == 0u)   ? INT64_MIN
                         : (i == 1u) ? INT64_MAX
                         : (i == 2u) ? INT64_C(-1)
                                     : (int64_t)(check_rand() ^ (UINT64_C(1) << 63));
            orig[i].code = code;
            orig[i].tkey = (uint64_t)ts ^ (UINT64_C(1) << 63);
        }
        memcpy(want, orig, n * sizeof *want);
        qsort(want, n, sizeof *want, cmp_radix_pair);
        for (size_t ti = 0; ti < sizeof threads / sizeof threads[0]; ti++) {
            memcpy(got, orig, n * sizeof *got);
            radix_sort_pairs(got, n, threads[ti]);
            for (size_t i = 0; i < n; i++) {
                CHECK_EQ_U64(want[i].code, got[i].code);
                CHECK_EQ_U64(want[i].tkey, got[i].tkey);
            }
        }
        free(orig);
        free(got);
        free(want);
    }
}

/* Builds a timed .gpt2 into an in-memory buffer (and optionally writes to a temp FILE*). */
static unsigned char *build_timed_gpt2_buf_ex(const uint64_t *codes, const int64_t *ts, size_t n,
                                              uint64_t mem_bytes, uint64_t pyr_thresh, uint32_t time_step,
                                              size_t *size_out, FILE **keep_file)
{
    FILE *pts = make_timed_pts(codes, ts, n);
    FILE *runs = tmpfile();
    FILE *out = tmpfile();
    if (pts == NULL || runs == NULL || out == NULL) {
        if (pts)
            fclose(pts);
        if (runs)
            fclose(runs);
        if (out)
            fclose(out);
        return NULL;
    }
    struct build *b = build_start((size_t)(mem_bytes / 8u), runs);
    if (b == NULL) {
        fclose(pts);
        fclose(runs);
        fclose(out);
        return NULL;
    }
    enum build_status st = build_add(b, pts);
    if (st == BUILD_OK && n > 0 && build_is_timed(b) != 1)
        st = BUILD_BAD_TIME;
    struct build_finish_opts opts = {
        .format = BUILD_FORMAT_V2,
        .pyr_thresh = pyr_thresh,
        .time_step = time_step,
        .min_time_step_out = NULL,
        .open_tmp = open_tmp_cb,
        .tmp_ctx = NULL,
    };
    struct build_header hdr;
    size_t runs_used = 0;
    if (st == BUILD_OK)
        st = build_finish_opts(b, out, &opts, &hdr, &runs_used);
    build_free(b);
    fclose(pts);
    fclose(runs);
    if (st != BUILD_OK) {
        fclose(out);
        return NULL;
    }
    unsigned char *buf = slurp_file(out, size_out);
    if (keep_file != NULL)
        *keep_file = out;
    else
        fclose(out);
    return buf;
}

static unsigned char *build_timed_gpt2_buf(const uint64_t *codes, const int64_t *ts, size_t n,
                                           uint64_t mem_bytes, uint32_t time_step, size_t *size_out,
                                           FILE **keep_file)
{
    return build_timed_gpt2_buf_ex(codes, ts, n, mem_bytes, 0u, time_step, size_out, keep_file);
}

static void corrupt_wm_sections_and_bad_headers_are_rejected(void)
{
    const size_t n = 1200u; /* > 2 * 448 lines -> 3 lines per level -> tests prefix1 monotonicity across lines */
    uint64_t *codes = malloc(n * sizeof *codes);
    int64_t *ts = malloc(n * sizeof *ts);
    CHECK(codes != NULL && ts != NULL);
    for (size_t i = 0; i < n; i++) {
        codes[i] = geo_code((uint32_t)((i * 2654435761u) & 0xFFFFFFFFu),
                            (uint32_t)((i * 2246822519u) & 0xFFFFFFFFu));
        ts[i] = INT64_C(1200000000) + (int64_t)((i * 37u) % 512u) * 10;
    }
    size_t sz = 0;
    FILE *disk_f = NULL;
    unsigned char *good = build_timed_gpt2_buf(codes, ts, n, 8u << 20, 10u, &sz, &disk_f);
    CHECK(good != NULL && disk_f != NULL);
    free(codes);
    free(ts);

    struct tilefile tf;
    CHECK(tilefile_check(good, sz, &tf) == TILEFILE_OK);
    CHECK(tilefile_has_time(&tf) == 1);
    {
        uint64_t bad_cnt = 0;
        CHECK(tilefile_count_tile_time(&tf, 0u, 1u, 0u, INT64_C(1200000000), INT64_C(1200000100), &bad_cnt) == -1);
    }
    tilefile_close(&tf);

    unsigned char *mut = malloc(sz);
    CHECK(mut != NULL);
    uint64_t pidx_off = load_le64(good + 320);
    uint64_t pidx_cnt = load_le64(good + 288);
    uint64_t end_pidx = pidx_off + pidx_cnt * GPT2_PENTRY_WIRE_SIZE;
    uint64_t wm_off = load_le64(good + 344);
    uint64_t wm_bytes = load_le64(good + 352);
    uint32_t wm_bits = load_le32(good + 376);
    uint64_t lpl = n / WM_LINE_BITS + 1u;
    uint64_t cpl = (lpl + WM_CHUNK_LINES - 1u) / WM_CHUNK_LINES;
    uint64_t crc_off = WM_HEADER_SIZE + (uint64_t)wm_bits * lpl * WM_LINE_BYTES;
    CHECK((wm_off & 63u) == 0u);
    CHECK(wm_off >= end_pidx && wm_off - end_pidx < 64u);

    /* 0. Non-zero alignment padding byte before wm_off -> TILEFILE_CORRUPT. */
    if (wm_off > end_pidx) {
        memcpy(mut, good, sz);
        mut[end_pidx] = 0x55u;
        CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_CORRUPT);
    }

    /* 1. Unsupported flags bit 1 -> TILEFILE_BAD_HEADER. */
    memcpy(mut, good, sz);
    store_le32(mut + 20, 3u);
    recompute_gpt2_header_crc(mut);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_BAD_HEADER);

    /* 2. flags=1 with wm_bits=0, wm_bits=17, or t_step=0 -> TILEFILE_BAD_HEADER. */
    memcpy(mut, good, sz);
    store_le32(mut + 376, 0u);
    recompute_gpt2_header_crc(mut);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_BAD_HEADER);

    memcpy(mut, good, sz);
    store_le32(mut + 376, 17u);
    recompute_gpt2_header_crc(mut);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_BAD_HEADER);

    memcpy(mut, good, sz);
    store_le32(mut + 368, 0u);
    recompute_gpt2_header_crc(mut);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_BAD_HEADER);

    /* 3. Truncated wm_bytes / file_size mismatch -> rejected at open. */
    CHECK(tilefile_check(good, sz - 1u, &tf) == TILEFILE_SIZE_MISMATCH);
    memcpy(mut, good, sz);
    store_le64(mut + 352, wm_bytes - 4u);
    recompute_gpt2_header_crc(mut);
    CHECK(tilefile_check(mut, sz, &tf) != TILEFILE_OK);

    /* 4. Bit flip in WM 192-byte header (unforged CRC) -> TILEFILE_CORRUPT. */
    memcpy(mut, good, sz);
    mut[wm_off + 12] ^= 0x80u;
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_CORRUPT);

    /* 5. Bit flip in WM chunk CRC table -> TILEFILE_CORRUPT at open. */
    memcpy(mut, good, sz);
    mut[wm_off + crc_off] ^= 0x01u;
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_CORRUPT);

    /* 6. Bit flip in WM data chunk (detected on first query, returns -3 corrupt). */
    memcpy(mut, good, sz);
    mut[wm_off + WM_HEADER_SIZE + 8] ^= 0x01u; /* flip a data bit in level 0 line 0 */
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_OK);
    uint64_t cnt = 0;
    CHECK(tilefile_count_tile_time(&tf, 0, 0, 0, INT64_C(1200000100), INT64_C(1200000300), &cnt) == -3);
    tilefile_close(&tf);

    /* 6b. FORGED valid CRCs with out-of-range timestamps (< IMPORT_TIME_MIN or > IMPORT_TIME_MAX)
     *     or t_epoch != t_min -> rejected at open (TILEFILE_CORRUPT). */
    memcpy(mut, good, sz);
    store_le64(mut + 360, (uint64_t)(IMPORT_TIME_MIN - 1));
    store_le64(mut + wm_off + 32u, (uint64_t)(IMPORT_TIME_MIN - 1));
    store_le64(mut + wm_off + 40u, (uint64_t)(IMPORT_TIME_MIN - 1 + 5110));
    forge_wm_crcs(mut, sz);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_CORRUPT);

    memcpy(mut, good, sz);
    store_le64(mut + 360, (uint64_t)(INT64_C(1200000000) - 1)); /* t_epoch != t_min */
    forge_wm_crcs(mut, sz);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_CORRUPT);

    /* 6c. FORGED valid CRCs with subtle interior prefix1 off by +1 (still monotone & in bounds) ->
     *     caught by exact line-by-line prefix1 verification against chunk_ones! */
    memcpy(mut, good, sz);
    uint64_t line1_off_subtle = wm_off + WM_HEADER_SIZE + WM_LINE_BYTES;
    uint64_t orig_p1 = load_le64(good + line1_off_subtle);
    store_le64(mut + line1_off_subtle, orig_p1 + 1u);
    forge_wm_crcs(mut, sz);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_OK);
    {
        struct wm_cursor *sc = wm_cursor_new(tilefile_wm(&tf));
        CHECK(sc != NULL);
        CHECK(wm_range_count(sc, 0u, n, 1u, 100u, &cnt) != 0);
        CHECK(wm_cursor_error(sc) == WM_E_CORRUPT);
        wm_cursor_free(sc);
    }
    tilefile_close(&tf);

    /* 7. FORGED valid CRCs with zeros[0] > N -> rejected at open. */
    memcpy(mut, good, sz);
    store_le64(mut + wm_off + 64u, n + 1u);
    forge_wm_crcs(mut, sz);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_CORRUPT);

    /* 8. FORGED valid CRCs with non-zero tail bits past N in last line -> rejected at open. */
    memcpy(mut, good, sz);
    uint64_t last_line_off = wm_off + WM_HEADER_SIZE + (lpl - 1u) * WM_LINE_BYTES;
    mut[last_line_off + WM_LINE_BYTES - 1u] |= 0x80u; /* highest bit in last line is past N=1200 */
    forge_wm_crcs(mut, sz);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_CORRUPT);

    /* 9. FORGED valid CRCs with prefix1 underflow on line 1 (prefix1 > line_idx * 448) -> rejected on query. */
    memcpy(mut, good, sz);
    uint64_t line1_off = wm_off + WM_HEADER_SIZE + WM_LINE_BYTES;
    store_le64(mut + line1_off, WM_LINE_BITS + 1u); /* > 1 * 448 -> rank0 would underflow */
    forge_wm_crcs(mut, sz);
    CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_OK);
    {
        struct wm_cursor *uc = wm_cursor_new(tilefile_wm(&tf));
        CHECK(uc != NULL);
        CHECK(wm_range_count(uc, 400u, 500u, 1u, 100u, &cnt) != 0);
        CHECK(wm_cursor_error(uc) == WM_E_CORRUPT);
        wm_cursor_free(uc);
    }
    tilefile_close(&tf);

    /* 10. FORGED valid CRCs with non-monotonic prefix1 (line 1 prefix1 = 0 < line 0 rank1(400)) ->
     *     rejected on query spanning line 0 -> line 1 ([400, 500)). */
    memcpy(mut, good, sz);
    store_le64(mut + line1_off, 0u);
    forge_wm_crcs(mut, sz);
    if (load_le64(good + line1_off) > 0u) {
        CHECK(tilefile_check(mut, sz, &tf) == TILEFILE_OK);
        struct wm_cursor *mc = wm_cursor_new(tilefile_wm(&tf));
        CHECK(mc != NULL);
        CHECK(wm_range_count(mc, 400u, 500u, 1u, 100u, &cnt) != 0);
        CHECK(wm_cursor_error(mc) == WM_E_CORRUPT);
        wm_cursor_free(mc);
        tilefile_close(&tf);
    }

    /* 11. Same-length in-place chunk corruption AFTER a prior successful query on fd-backed .gpt2
     *     must be caught on the very next read (never trusting stale chunk_ok), followed by
     *     post-open file truncation -> clean query error, no crash. */
    int fd = fileno(disk_f);
    CHECK(fd >= 0);
    int dup_fd = dup(fd);
    CHECK(dup_fd >= 0);
    struct gpt2_file *g = NULL;
    struct build_header hdr;
    CHECK(gpt2_open_fd(dup_fd, sz, &g, &hdr) == TILEFILE_OK);
    struct wm_cursor *wc = wm_cursor_new(gpt2_wm(g));
    CHECK(wc != NULL);
    uint64_t out_c = 0;
    CHECK(wm_range_count(wc, 0, n, 1u, 10u, &out_c) == 0);
    /* Now corrupt chunk 0 in place on disk without changing file size: repeat query MUST fail! */
    unsigned char bad_byte = good[wm_off + WM_HEADER_SIZE + 8u] ^ 0xFFu;
    CHECK(pwrite(fd, &bad_byte, 1u, (off_t)(wm_off + WM_HEADER_SIZE + 8u)) == 1);
    CHECK(wm_range_count(wc, 0, n, 1u, 10u, &out_c) != 0);
    CHECK(wm_cursor_error(wc) == WM_E_CORRUPT);
    wm_cursor_free(wc);

    CHECK(ftruncate(fd, (off_t)(wm_off + WM_HEADER_SIZE)) == 0);
    wc = wm_cursor_new(gpt2_wm(g));
    CHECK(wc != NULL);
    CHECK(wm_range_count(wc, 0, n, 1u, 10u, &out_c) != 0);
    CHECK(wm_cursor_error(wc) == WM_E_CORRUPT || wm_cursor_error(wc) == WM_E_IO);
    wm_cursor_free(wc);
    gpt2_close(g); /* closes dup_fd */
    fclose(disk_f);

    /* 12. Failing temp-file factory in wm_write_section returns BUILD_TEMP_ERROR with preserved errno,
     *     and gpt2_writer_push_timed rejects out-of-range bucket > max_bucket with BUILD_BAD_TIME. */
    {
        FILE *sp = tmpfile(), *outf = tmpfile();
        CHECK(sp != NULL && outf != NULL);
        unsigned char b2[2] = {0, 0};
        for (int i = 0; i < 4; i++) {
            store_le16(b2, (uint16_t)i);
            CHECK(fwrite(b2, 1, 2, sp) == 2);
        }
        struct wm_params wp = {0, 3, 0, 1u, 2u, 3u};
        struct wm_tmp_factory bad_tf = {fail_tmp_cb, NULL};
        uint64_t wb = 0;
        uint32_t wcrc = 0;
        errno = 0;
        CHECK(wm_write_section(outf, sp, 4u, &wp, &bad_tf, 0u, &wb, &wcrc) == BUILD_TEMP_ERROR);
        CHECK(errno == ENOSPC);
        /* Truncated spool also returns BUILD_TEMP_ERROR (never BUILD_READ_ERROR). */
        CHECK(ftruncate(fileno(sp), 4) == 0);
        struct wm_tmp_factory good_tf = {open_tmp_cb, NULL};
        CHECK(wm_write_section(outf, sp, 4u, &wp, &good_tf, 64u << 20, &wb, &wcrc) == BUILD_TEMP_ERROR);

        struct gpt2_writer *gw = NULL;
        CHECK(gpt2_writer_start_timed(outf, 2u, 0u, &wp, &good_tf, 64u << 20, &gw) == BUILD_OK);
        CHECK(gpt2_writer_push_timed(gw, 10u, 4u) == BUILD_BAD_TIME); /* > max_bucket (3) */
        gpt2_writer_free(gw);
        fclose(sp);
        fclose(outf);
    }

    (void)cpl;
    free(mut);
    free(good);
}

/* Hand-assembled minimal binary GPSTWM1\0 fixture built strictly from docs/DESIGN.md §9.3 offsets,
 * plus legacy .pts starting with "GPSTPTT\0" vs magic-corrupted timed .pts discrimination. */
static void hand_assembled_wm_binary_and_pts_framing_match_design_spec(void)
{
    /* 1. Build a 4-point 2-bit WM [0, 3, 1, 2] strictly by docs/DESIGN.md §9.3 byte offsets:
     *    Level 0 (MSB, bit 1): bits [0, 1, 0, 1] -> word0 = 0b1010 = 0xA, zeros[0] = 2, ones = 2
     *    Reordered after level 0: [0, 1 | 3, 2]
     *    Level 1 (LSB, bit 0): bits [0, 1, 1, 0] -> word0 = 0b0110 = 0x6, zeros[1] = 2, ones = 2 */
    const uint64_t n = 4u, lpl = 1u, cpl = 1u;
    const uint32_t wm_bits = 2u;
    const size_t sec_len = WM_HEADER_SIZE + wm_bits * lpl * WM_LINE_BYTES + wm_bits * cpl * 6u;
    CHECK_EQ_U64(wm_section_bytes(n, wm_bits), sec_len);
    unsigned char *sec = calloc(1, sec_len);
    CHECK(sec != NULL);
    /* 192-byte WM header strictly from DESIGN §9.3 */
    memcpy(sec + 0, "GPSTWM1\0", 8);
    store_le32(sec + 8, 448u);
    store_le32(sec + 12, 64u);
    store_le64(sec + 16, n);
    store_le64(sec + 24, lpl);
    store_le64(sec + 32, (uint64_t)INT64_C(1000)); /* t_min */
    store_le64(sec + 40, (uint64_t)INT64_C(1030)); /* t_max */
    store_le32(sec + 48, 3u);                      /* max_bucket */
    store_le64(sec + 64, 2u);                      /* zeros[0] */
    store_le64(sec + 72, 2u);                      /* zeros[1] */
    /* Level 0 line 0 at offset 192: prefix1=0, w[0]=0xA */
    store_le64(sec + 192 + 8, 0xAu);
    /* Level 1 line 0 at offset 256: prefix1=0, w[0]=0x6 */
    store_le64(sec + 256 + 8, 0x6u);
    /* chunk_crcs at offset 320 (2 x u32), chunk_ones at offset 328 (2 x u16) */
    store_le32(sec + 320, crc32_all(sec + 192, 64u));
    store_le32(sec + 324, crc32_all(sec + 256, 64u));
    store_le16(sec + 328, 2u);
    store_le16(sec + 330, 2u);
    uint32_t wm_crc = crc32_all(sec, 192u);
    wm_crc = (uint32_t)crc32(wm_crc, sec + 320, 12u);

    struct wm_index *wm = NULL;
    CHECK(wm_open(-1, sec, sec_len, n, 0u, sec_len, INT64_C(1000), 10u, wm_bits, wm_crc, &wm) == TILEFILE_OK);
    struct wm_cursor *c = wm_cursor_new(wm);
    CHECK(c != NULL);
    static const uint16_t want[4] = {0u, 3u, 1u, 2u};
    for (uint64_t i = 0; i < 4u; i++) {
        uint16_t got = 0;
        CHECK(wm_access(c, i, &got) == 0 && got == want[i]);
        int found = 0;
        uint64_t pos = 0;
        CHECK(wm_select(c, want[i], 0u, &found, &pos) == 0 && found == 1 && pos == i);
    }
    uint64_t rc = 0;
    CHECK(wm_range_count(c, 0u, 4u, 1u, 2u, &rc) == 0 && rc == 2u);
    wm_cursor_free(c);
    wm_close(wm);

    /* 1b. Forged max_bucket=2 on a 2-bit matrix containing value 3 -> MUST be rejected at open! */
    store_le64(sec + 40, (uint64_t)INT64_C(1020)); /* t_max = 1020 -> max_bucket = 2 */
    store_le32(sec + 48, 2u);
    uint32_t forged_crc = crc32_all(sec, 192u);
    forged_crc = (uint32_t)crc32(forged_crc, sec + 320, 12u);
    CHECK(wm_open(-1, sec, sec_len, n, 0u, sec_len, INT64_C(1000), 10u, wm_bits, forged_crc, &wm) == TILEFILE_CORRUPT);
    free(sec);

    /* 2. Legacy .pts whose first 8 bytes spell "GPSTPTT\0" — AND a 40-byte legacy .pts whose first
     *    36 bytes form a valid 0-count timed header + 4 trailing bytes — MUST be accepted as legacy
     *    untimed coordinates (both auto mode and forced mode=1), while a timed .pts with magic byte 0
     *    flipped MUST be rejected (36 + 16*N ≡ 4 mod 8). */
    FILE *legacy = tmpfile(), *runs = tmpfile(), *out = tmpfile();
    CHECK(legacy != NULL && runs != NULL && out != NULL);
    unsigned char raw_legacy[40];
    import_encode_timed_header(raw_legacy, 0u); /* valid 36-byte 0-count timed header! */
    store_le32(raw_legacy + 36, UINT32_C(0x12345678)); /* total 40 bytes = 5 legacy uint64 codes */
    CHECK(fwrite(raw_legacy, 1, sizeof raw_legacy, legacy) == sizeof raw_legacy);
    CHECK(fflush(legacy) == 0 && fseeko(legacy, 0, SEEK_SET) == 0);
    struct build *b = build_start(1024u, runs);
    CHECK(b != NULL);
    CHECK(build_add(b, legacy) == BUILD_OK);
    CHECK(build_is_timed(b) == 0);
    struct build_header bh;
    size_t rused = 0;
    CHECK(build_finish(b, out, &bh, &rused) == BUILD_OK);
    CHECK_EQ_U64(5u, bh.count);
    build_free(b);
    fclose(legacy);
    fclose(runs);
    fclose(out);

    /* Corrupted magic on timed .pts (36 + 16 = 52 bytes, 52 % 8 == 4) -> BUILD_BAD_INPUT. */
    uint64_t one_code = 123u;
    int64_t one_ts = 1000;
    FILE *tpts = make_timed_pts(&one_code, &one_ts, 1u);
    CHECK(tpts != NULL);
    unsigned char flip = 'X';
    CHECK(fseeko(tpts, 0, SEEK_SET) == 0 && fwrite(&flip, 1, 1, tpts) == 1 &&
          fflush(tpts) == 0 && fseeko(tpts, 0, SEEK_SET) == 0);
    runs = tmpfile();
    CHECK(runs != NULL);
    b = build_start(1024u, runs);
    CHECK(b != NULL);
    CHECK(build_add(b, tpts) == BUILD_BAD_INPUT);
    build_free(b);
    fclose(tpts);
    fclose(runs);
}

struct quad_par_arg {
    const struct tilefile *tf;
    const uint64_t *want_px;
    uint64_t want_big;
    _Atomic int *go;
    int failed;
};

static void *quad_par_caller(void *arg)
{
    struct quad_par_arg *a = arg;
    uint64_t *px = malloc(RENDER_PIXELS * sizeof *px);
    if (px == NULL) {
        a->failed = 1;
        return NULL;
    }
    while (atomic_load_explicit(a->go, memory_order_acquire) == 0) {
    }
    uint64_t got = 0;
    if (render_count_checked_time(a->tf, 0, 0, 0, 3, 9, px, &got) != RENDER_OK || got != a->want_big ||
        memcmp(a->want_px, px, RENDER_PIXELS * sizeof *px) != 0)
        a->failed = 1;
    free(px);
    return NULL;
}

struct export_check_ctx {
    const uint64_t *want_codes;
    size_t want_n;
    size_t got_n;
    size_t stop_after;
    int mismatch;
};

static int export_check_cb(uint32_t x, uint32_t y, void *ctx)
{
    struct export_check_ctx *c = ctx;
    uint64_t code = geo_code(x, y);
    if (c->got_n >= c->want_n || c->want_codes[c->got_n] != code) {
        c->mismatch = 1;
        return 1;
    }
    c->got_n++;
    return (c->stop_after > 0 && c->got_n >= c->stop_after) ? 1 : 0;
}

static void timed_gpt2_render_area_and_export_match_brute_force_oracle(void)
{
    /* 1. Multi-run (--mem 1 MiB) vs single-run (--mem 16 MiB) timed .gpt2 build byte parity +
     *    exact pixel-for-pixel render_count_checked_time, area_count_checked_time, and
     *    area_points_checked_time vs brute-force C oracle over 120,000 points. */
    const size_t n = 120000u; /* 120k * 16B = 1.92 MiB -> forces >= 2 sorted runs at --mem 1 MiB */
    uint64_t *codes = malloc(n * sizeof *codes);
    int64_t *ts = malloc(n * sizeof *ts);
    CHECK(codes != NULL && ts != NULL);
    for (size_t i = 0; i < n; i++) {
        uint64_t r = check_rand();
        /* Mix global spread + Beijing cluster + world-edge corner (0,0) and (UINT32_MAX, UINT32_MAX). */
        uint32_t x, y;
        if (i == 0) {
            x = 0u;
            y = 0u;
        } else if (i == 1) {
            x = UINT32_MAX;
            y = UINT32_MAX;
        } else if (i % 3u == 0u) {
            /* Beijing tile 10/843/388 region */
            x = (843u << 22) + (uint32_t)(r & ((1u << 22) - 1u));
            y = (388u << 22) + (uint32_t)((r >> 22) & ((1u << 22) - 1u));
        } else {
            x = (uint32_t)(r & 0xFFFFFFFFu);
            y = (uint32_t)((r >> 32) & 0xFFFFFFFFu);
        }
        codes[i] = geo_code(x, y);
        ts[i] = INT64_C(1201966568) + (int64_t)(check_rand() % 604800u);
    }

    size_t sz1 = 0, szm = 0;
    unsigned char *buf1 = build_timed_gpt2_buf(codes, ts, n, 16u << 20, 0u, &sz1, NULL);
    unsigned char *bufm = build_timed_gpt2_buf(codes, ts, n, 1u << 20, 0u, &szm, NULL);
    CHECK(buf1 != NULL && bufm != NULL);
    CHECK_EQ_U64(sz1, szm);
    CHECK(memcmp(buf1, bufm, sz1) == 0);
    free(bufm);

    struct tilefile tf;
    CHECK(tilefile_check(buf1, sz1, &tf) == TILEFILE_OK);
    CHECK(tilefile_has_time(&tf) == 1);
    const struct wm_params *wp = wm_get_params(tilefile_wm(&tf));

    /* Sort ground truth (code, ts) so export order matches Z-order exactly. */
    struct radix_pair *sorted = malloc(n * sizeof *sorted);
    CHECK(sorted != NULL);
    for (size_t i = 0; i < n; i++) {
        sorted[i].code = codes[i];
        sorted[i].tkey = (uint64_t)ts[i] ^ (UINT64_C(1) << 63);
    }
    qsort(sorted, n, sizeof *sorted, cmp_radix_pair);

    uint64_t *got_px = malloc(RENDER_PIXELS * sizeof *got_px);
    uint64_t *want_px = malloc(RENDER_PIXELS * sizeof *want_px);
    CHECK(got_px != NULL && want_px != NULL);

    /* Test multiple tiles across zooms 0, 1, 4, 10, 24 and diverse time windows. */
    struct {
        unsigned z;
        uint32_t x, y;
    } tiles[] = {
        {0, 0, 0},
        {1, 1, 0},
        {4, 13, 6},
        {10, 843, 388},
        {24, 0, 0},
        {24, (1u << 24) - 1u, (1u << 24) - 1u},
    };
    int64_t tmin = wm_time_min(wp), tmax = wm_time_max(wp);
    struct {
        int64_t t0, t1;
    } windows[] = {
        {tmin - 100, tmin - 1},               /* empty before */
        {tmin + 1, tmin + (int64_t)wp->t_step - 1}, /* empty sub-step */
        {tmin, tmin},                         /* single bucket 0 */
        {tmin + 50000, tmin + 120000},        /* mid slice */
        {tmin + 400000, tmax},                /* tail slice */
        {tmin, tmax},                         /* full range bypass */
    };
    for (size_t ti = 0; ti < sizeof tiles / sizeof tiles[0]; ti++) {
        unsigned z = tiles[ti].z;
        uint32_t tx = tiles[ti].x, ty = tiles[ti].y;
        uint64_t t_low = z == 0u ? 0u : geo_code((uint32_t)((uint64_t)tx << (32u - z)),
                                                 (uint32_t)((uint64_t)ty << (32u - z)));
        uint64_t t_high = z == 0u ? UINT64_MAX : (t_low | (UINT64_MAX >> (2u * z)));
        unsigned shift = 24u - z;
        for (size_t wi = 0; wi < sizeof windows / sizeof windows[0]; wi++) {
            int64_t t0 = windows[wi].t0, t1 = windows[wi].t1;
            struct wm_time_filter flt;
            CHECK(wm_make_filter(wp, t0, t1, &flt) == 0);
            memset(want_px, 0, RENDER_PIXELS * sizeof *want_px);
            uint64_t want_total = 0;
            for (size_t i = 0; i < n; i++) {
                uint64_t c = sorted[i].code;
                if (c < t_low || c > t_high)
                    continue;
                int64_t raw_ts = (int64_t)(sorted[i].tkey ^ (UINT64_C(1) << 63));
                uint16_t b = wm_bucket_of(wp, raw_ts);
                if (!flt.empty && b >= flt.lo && b <= flt.hi) {
                    uint32_t wx, wy;
                    geo_split(c, &wx, &wy);
                    want_px[(((wy >> shift) & 0xFFu) << 8) | ((wx >> shift) & 0xFFu)]++;
                    want_total++;
                }
            }
            uint64_t got_total = UINT64_MAX;
            CHECK(render_count_checked_time(&tf, z, tx, ty, t0, t1, got_px, &got_total) == RENDER_OK);
            CHECK_EQ_U64(want_total, got_total);
            CHECK(memcmp(want_px, got_px, RENDER_PIXELS * sizeof *want_px) == 0);

            uint64_t tile_cnt = UINT64_MAX;
            CHECK(tilefile_count_tile_time(&tf, z, tx, ty, t0, t1, &tile_cnt) == 0);
            CHECK_EQ_U64(want_total, tile_cnt);
        }
    }

    /* Timed area count + timed export (full + early limit) across world, Beijing, and corner boxes. */
    struct area_box boxes[] = {
        {.x0 = 0u, .y0 = 0u, .x1 = UINT32_MAX, .y1 = UINT32_MAX},
        {.x0 = 843u << 22, .y0 = 388u << 22, .x1 = (844u << 22) - 1u, .y1 = (389u << 22) - 1u},
        {.x0 = 0u, .y0 = 0u, .x1 = 1000u, .y1 = 1000u},
        {.x0 = UINT32_MAX - 1000u, .y0 = UINT32_MAX - 1000u, .x1 = UINT32_MAX, .y1 = UINT32_MAX},
    };
    uint64_t *want_exp = malloc(n * sizeof *want_exp);
    CHECK(want_exp != NULL);
    for (size_t bi = 0; bi < sizeof boxes / sizeof boxes[0]; bi++) {
        for (size_t wi = 0; wi < sizeof windows / sizeof windows[0]; wi++) {
            int64_t t0 = windows[wi].t0, t1 = windows[wi].t1;
            struct wm_time_filter flt;
            CHECK(wm_make_filter(wp, t0, t1, &flt) == 0);
            size_t wn = 0;
            for (size_t i = 0; i < n; i++) {
                uint32_t wx, wy;
                geo_split(sorted[i].code, &wx, &wy);
                if (wx < boxes[bi].x0 || wx > boxes[bi].x1 || wy < boxes[bi].y0 || wy > boxes[bi].y1)
                    continue;
                int64_t raw_ts = (int64_t)(sorted[i].tkey ^ (UINT64_C(1) << 63));
                uint16_t b = wm_bucket_of(wp, raw_ts);
                if (!flt.empty && b >= flt.lo && b <= flt.hi)
                    want_exp[wn++] = sorted[i].code;
            }
            uint64_t got_ac = UINT64_MAX;
            CHECK(area_count_checked_time(&tf, &boxes[bi], t0, t1, &got_ac, NULL) == 0);
            CHECK_EQ_U64(wn, got_ac);

            /* Count-only area_points_checked_time(..., emit == NULL) must match area_count_checked_time. */
            uint64_t count_only = UINT64_MAX;
            CHECK(area_points_checked_time(&tf, &boxes[bi], t0, t1, UINT64_MAX, NULL, NULL, &count_only) ==
                  AREA_POINTS_OK);
            CHECK_EQ_U64(wn, count_only);

            struct export_check_ctx ectx = {want_exp, wn, 0, 0, 0};
            uint64_t emitted = 0;
            CHECK(area_points_checked_time(&tf, &boxes[bi], t0, t1, UINT64_MAX, export_check_cb, &ectx, &emitted) ==
                  AREA_POINTS_OK);
            CHECK(ectx.mismatch == 0);
            CHECK_EQ_U64(wn, ectx.got_n);
            CHECK_EQ_U64(wn, emitted);

            if (wn >= 5u) {
                struct export_check_ctx lim = {want_exp, wn, 0, 0, 0};
                uint64_t lim_emitted = 0;
                CHECK(area_points_checked_time(&tf, &boxes[bi], t0, t1, 5u, export_check_cb, &lim, &lim_emitted) ==
                      AREA_POINTS_OK);
                CHECK(lim.mismatch == 0);
                CHECK_EQ_U64(5u, lim.got_n);
                CHECK_EQ_U64(5u, lim_emitted);
            }
        }
    }
    free(want_exp);
    free(sorted);
    tilefile_close(&tf);
    free(buf1);
    free(codes);
    free(ts);

    /* 2. Exercise the 4-quadrant parallel pthread path in gpt2_tile_counts_time (N >= 2^20 = 1,048,576)
     *    under both release and ASan/UBSan builds, checking pixel-exact parity vs ground truth. */
    const size_t big_n = (1u << 20) + 1024u;
    uint64_t *big_codes = malloc(big_n * sizeof *big_codes);
    int64_t *big_ts = malloc(big_n * sizeof *big_ts);
    CHECK(big_codes != NULL && big_ts != NULL);
    memset(want_px, 0, RENDER_PIXELS * sizeof *want_px);
    uint64_t want_big = 0;
    for (size_t i = 0; i < big_n; i++) {
        /* Spread across all 4 world quadrants so every parallel quadrant worker does real work. */
        uint32_t px = (uint32_t)((i * 73u) & 0xFFu);
        uint32_t py = (uint32_t)((i * 151u + (i >> 8)) & 0xFFu);
        uint32_t wx = (px << 24) | (uint32_t)(i & 0xFFFFFFu);
        uint32_t wy = (py << 24) | (uint32_t)((i * 13u) & 0xFFFFFFu);
        big_codes[i] = geo_code(wx, wy);
        uint32_t b = (uint32_t)(i & 15u);
        big_ts[i] = (int64_t)b;
        if (b >= 3u && b <= 9u) {
            want_px[(py << 8) | px]++;
            want_big++;
        }
    }
    size_t big_sz = 0;
    unsigned char *big_buf = build_timed_gpt2_buf(big_codes, big_ts, big_n, 32u << 20, 1u, &big_sz, NULL);
    CHECK(big_buf != NULL);
    free(big_codes);
    free(big_ts);
    CHECK(tilefile_check(big_buf, big_sz, &tf) == TILEFILE_OK);
    uint64_t got_big = 0;
    CHECK(render_count_checked_time(&tf, 0, 0, 0, 3, 9, got_px, &got_big) == RENDER_OK);
    CHECK_EQ_U64(want_big, got_big);
    CHECK(memcmp(want_px, got_px, RENDER_PIXELS * sizeof *got_px) == 0);

    /* Concurrent callers competing for g_time_extra_threads under TSan (joins all started threads before CHECK). */
    {
        _Atomic int go = 0;
        pthread_t tids[2];
        struct quad_par_arg par[2];
        int started = 0;
        for (int i = 0; i < 2; i++) {
            par[i] = (struct quad_par_arg){&tf, want_px, want_big, &go, 0};
            if (pthread_create(&tids[i], NULL, quad_par_caller, &par[i]) != 0)
                break;
            started++;
        }
        atomic_store_explicit(&go, 1, memory_order_release);
        int join_err = 0;
        for (int i = 0; i < started; i++) {
            if (pthread_join(tids[i], NULL) != 0)
                join_err = 1;
        }
        CHECK(started == 2 && join_err == 0 && par[0].failed == 0 && par[1].failed == 0);
    }

    /* Corrupt WM level-0 chunk 20 (strictly inside quadrant 2's pixel subdivisions, untouched by
     * wm_open or quadrant boundary cuts) and verify worker error + "wm:" detail propagate. */
    {
        uint64_t wm_off = load_le64(big_buf + 344);
        size_t bad_off = (size_t)(wm_off + WM_HEADER_SIZE + (20u * WM_CHUNK_LINES + 5u) * WM_LINE_BYTES + 12u);
        CHECK(bad_off < big_sz);
        big_buf[bad_off] ^= 0xFFu;
        tilefile_clear_error();
        CHECK(render_count_checked_time(&tf, 0, 0, 0, 3, 9, got_px, &got_big) == RENDER_DATA_ERROR);
        CHECK(strstr(tilefile_last_error(), "wm:") != NULL);
        tilefile_clear_error();
    }

    tilefile_close(&tf);
    free(big_buf);
    free(got_px);
    free(want_px);
}

struct popcnt_race_arg {
    uint64_t seed;
    _Atomic int *go;
    int bad;
};

static void *popcnt_race_worker(void *arg)
{
    struct popcnt_race_arg *a = arg;
    while (atomic_load_explicit(a->go, memory_order_acquire) == 0) {
    }
    uint64_t s = a->seed;
    for (int i = 0; i < 2000; i++) {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        uint64_t x = s * UINT64_C(0x2545F4914F6CDD1D);
        if (wm_popcount64(x) != wm_popcount64_sw(x)) {
            a->bad = 1;
            break;
        }
    }
    return NULL;
}

static void wm_popcount_dispatch_matches_scalar_swar(void)
{
    /* Run synchronized workers FIRST (before any serial wm_popcount64 / wm_has_hw_popcnt call in
     * this process) so concurrent first-use pthread_once initialization is genuinely exercised. */
    _Atomic int go = 0;
    pthread_t tids[8];
    struct popcnt_race_arg args[8];
    int started = 0;
    for (int i = 0; i < 8; i++) {
        args[i] = (struct popcnt_race_arg){.seed = UINT64_C(0x123456789ABCDEF0) + (uint64_t)i * 97u, .go = &go, .bad = 0};
        if (pthread_create(&tids[i], NULL, popcnt_race_worker, &args[i]) != 0)
            break;
        started++;
    }
    atomic_store_explicit(&go, 1, memory_order_release);
    int join_err = 0;
    for (int i = 0; i < started; i++) {
        if (pthread_join(tids[i], NULL) != 0)
            join_err = 1;
    }
    CHECK(started == 8 && join_err == 0);
    for (int i = 0; i < 8; i++)
        CHECK(args[i].bad == 0);

    static const uint64_t edges[] = {
        0u,
        UINT64_MAX,
        UINT64_C(0x5555555555555555),
        UINT64_C(0xAAAAAAAAAAAAAAAA),
        UINT64_C(0x0F0F0F0F0F0F0F0F),
        UINT64_C(0xF0F0F0F0F0F0F0F0),
        UINT64_C(0x0102040810204080),
        UINT64_C(0x8000000000000001),
    };
    for (size_t i = 0; i < sizeof edges / sizeof edges[0]; i++)
        CHECK_EQ_U64(wm_popcount64_sw(edges[i]), wm_popcount64(edges[i]));
    for (unsigned b = 0; b < 64u; b++) {
        uint64_t bit = UINT64_C(1) << b;
        uint64_t prefix = b == 63u ? UINT64_MAX : (bit - 1u);
        CHECK_EQ_U64(1u, wm_popcount64(bit));
        CHECK_EQ_U64(1u, wm_popcount64_sw(bit));
        CHECK_EQ_U64(wm_popcount64_sw(prefix), wm_popcount64(prefix));
    }

#if defined(__x86_64__) && defined(__linux__)
    /* On x86-64 Linux with popcnt in /proc/cpuinfo, verify runtime dispatch actually chose HW popcnt. */
    FILE *ci = fopen("/proc/cpuinfo", "r");
    if (ci != NULL) {
        char line[1024];
        int cpu_has_popcnt = 0;
        while (fgets(line, sizeof line, ci) != NULL) {
            if (strncmp(line, "flags", 5) == 0 && strstr(line, " popcnt") != NULL) {
                cpu_has_popcnt = 1;
                break;
            }
        }
        fclose(ci);
        if (cpu_has_popcnt)
            CHECK(wm_has_hw_popcnt() == 1);
    }
#endif

    /* Exercise x86-64 software fallback path on a real WM query, then restore original dispatch state. */
    {
        int orig_hw = wm_has_hw_popcnt();
        uint64_t sw_codes[512];
        int64_t sw_ts[512];
        uint64_t want = 0;
        for (size_t i = 0; i < 512u; i++) {
            sw_codes[i] = geo_code((uint32_t)(i * 8000000u), (uint32_t)(i * 6000000u));
            sw_ts[i] = 1700000000 + (int64_t)(i & 31u);
            if ((i & 31u) >= 5u && (i & 31u) <= 12u)
                want++;
        }
        size_t sw_sz = 0;
        unsigned char *sw_buf = build_timed_gpt2_buf(sw_codes, sw_ts, 512u, 4u << 20, 1u, &sw_sz, NULL);
        CHECK(sw_buf != NULL);
        wm_set_sw_popcnt_for_test(1);
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(__POPCNT__)
        CHECK(wm_has_hw_popcnt() == 0);
#endif
        CHECK_EQ_U64(wm_popcount64_sw(UINT64_C(0xF0E1D2C3B4A59687)), wm_popcount64(UINT64_C(0xF0E1D2C3B4A59687)));
        struct tilefile sw_tf;
        CHECK(tilefile_check(sw_buf, sw_sz, &sw_tf) == TILEFILE_OK);
        uint64_t got = 0;
        CHECK(tilefile_count_tile_time(&sw_tf, 0u, 0u, 0u, 1700000005, 1700000012, &got) == 0);
        CHECK_EQ_U64(want, got);
        tilefile_close(&sw_tf);
        free(sw_buf);
        wm_set_sw_popcnt_for_test(0);
        CHECK(wm_has_hw_popcnt() == orig_hw);
    }

    /* Verify thread-local error sanitization strips control chars, quotes, and non-ASCII bytes. */
    {
        tilefile_clear_error();
        CHECK(tilefile_last_error()[0] == '\0');
        tilefile_record_error("test", "line1\r\n\t\"bad\"\x01\x7f\x80\xff", 42u, 1, EIO);
        const char *msg = tilefile_last_error();
        CHECK(strncmp(msg, "test: ", 6) == 0);
        CHECK(strstr(msg, "where=42") != NULL);
        for (const unsigned char *p = (const unsigned char *)msg; *p != '\0'; p++)
            CHECK(*p >= 0x20u && *p < 0x7fu && *p != '"');
        tilefile_clear_error();
        CHECK(tilefile_last_error()[0] == '\0');
    }
}

struct conc_reader_arg {
    const struct tilefile *tf;
    const struct tilefile *bad_tf;
    const struct area_box *box;
    int64_t t0, t1;
    uint64_t want_world_all;
    uint64_t want_z1[4];
    uint64_t want_world_time;
    uint64_t want_box_all;
    uint64_t want_box_time;
    _Atomic int *go;
    int tid;
    int failed;
};

static void *conc_reader_worker(void *arg)
{
    struct conc_reader_arg *a = arg;
    uint64_t *px = malloc(RENDER_PIXELS * sizeof *px);
    if (px == NULL) {
        a->failed = 1;
        return NULL;
    }
    while (atomic_load_explicit(a->go, memory_order_acquire) == 0) {
    }
    for (int iter = 0; iter < 4 && !a->failed; iter++) {
        uint64_t pts = 0;
        uint32_t qx = (uint32_t)(a->tid & 1);
        uint32_t qy = (uint32_t)((a->tid >> 1) & 1);
        /* Exercise cold sb_verified / pidx_verified atomic bitsets and shared-fd pread() WM queries concurrently. */
        if (render_count_checked(a->tf, 0, 0, 0, px, &pts) != RENDER_OK || pts != a->want_world_all)
            a->failed = 1;
        if (render_count_checked(a->tf, 1, qx, qy, px, &pts) != RENDER_OK || pts != a->want_z1[(qy << 1) | qx])
            a->failed = 1;
        if (render_count_checked_time(a->tf, 0, 0, 0, a->t0, a->t1, px, &pts) != RENDER_OK || pts != a->want_world_time)
            a->failed = 1;
        uint64_t cnt = 0;
        if (area_count_checked(a->tf, a->box, &cnt, NULL) != AREA_OK || cnt != a->want_box_all)
            a->failed = 1;
        if (area_count_checked_time(a->tf, a->box, a->t0, a->t1, &cnt, NULL) != AREA_OK || cnt != a->want_box_time)
            a->failed = 1;
        /* Exercise concurrent thread-local error recording & clearing on a shared-fd corrupt WM dataset. */
        tilefile_clear_error();
        if (render_count_checked_time(a->bad_tf, 0, 0, 0, a->t0, a->t1, px, &pts) != RENDER_DATA_ERROR ||
            strstr(tilefile_last_error(), "wm:") == NULL)
            a->failed = 1;
        tilefile_clear_error();
        if (tilefile_last_error()[0] != '\0')
            a->failed = 1;
    }
    free(px);
    return NULL;
}

static void concurrent_shared_gpt2_and_wm_readers_are_race_free(void)
{
    /* 40,000 points across 10 superblocks and pyr_thresh=4096 so world + all 4 zoom-1 tiles sit in the
     * dense pyramid (exercising both sb_verified and pidx_verified atomic bitsets over shared pread fds). */
    const size_t n = 40000u;
    uint64_t *codes = malloc(n * sizeof *codes);
    int64_t *ts = malloc(n * sizeof *ts);
    CHECK(codes != NULL && ts != NULL);
    struct area_box box;
    const char *why = NULL;
    CHECK(area_parse_bbox("-60,-30,90,50", &box, &why) == 0);
    const int64_t t0 = 1700000000 + 200;
    const int64_t t1 = 1700000000 + 700;
    uint64_t want_z1[4] = {0, 0, 0, 0};
    uint64_t want_world_time = 0, want_box_all = 0, want_box_time = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t wx = (uint32_t)(((uint64_t)i * UINT64_C(2654435761)) & UINT32_MAX);
        uint32_t wy = (uint32_t)(((uint64_t)i * UINT64_C(2246822519) + 17u) & UINT32_MAX);
        codes[i] = geo_code(wx, wy);
        uint32_t qx = wx >> 31;
        uint32_t qy = wy >> 31;
        want_z1[(qy << 1) | qx]++;
        int64_t t = 1700000000 + (int64_t)((i * 37u) % 1000u);
        ts[i] = t;
        int in_time = (t >= t0 && t <= t1);
        int in_box = (wx >= box.x0 && wx <= box.x1 && wy >= box.y0 && wy <= box.y1);
        if (in_time)
            want_world_time++;
        if (in_box)
            want_box_all++;
        if (in_box && in_time)
            want_box_time++;
    }
    size_t sz = 0;
    unsigned char *buf = build_timed_gpt2_buf_ex(codes, ts, n, 8u << 20, 4096u, 1u, &sz, NULL);
    CHECK(buf != NULL);
    free(codes);
    free(ts);

    /* Write healthy and corrupt-after-open copies to real files and open both via tilefile_open() (shared fd). */
    char good_path[] = "/tmp/gpstiles-wm-good-XXXXXX";
    char bad_path[] = "/tmp/gpstiles-wm-bad-XXXXXX";
    int gfd = mkstemp(good_path);
    int bfd = mkstemp(bad_path);
    CHECK(gfd >= 0 && bfd >= 0);
    size_t wrote_g = 0, wrote_b = 0;
    while (wrote_g < sz) {
        ssize_t w = write(gfd, buf + wrote_g, sz - wrote_g);
        if (w <= 0)
            break;
        wrote_g += (size_t)w;
    }
    while (wrote_b < sz) {
        ssize_t w = write(bfd, buf + wrote_b, sz - wrote_b);
        if (w <= 0)
            break;
        wrote_b += (size_t)w;
    }
    close(gfd);
    uint64_t wm_off = load_le64(buf + 344);
    free(buf);
    CHECK(wrote_g == sz && wrote_b == sz);

    struct tilefile tf, bad_tf;
    enum tilefile_status st_good = tilefile_open(good_path, &tf);
    enum tilefile_status st_bad = tilefile_open(bad_path, &bad_tf);
    /* Corrupt WM level-0 chunk 0 line 1 on disk AFTER open so readers hit live CRC failure on shared fd. */
    unsigned char flip_b = 0;
    ssize_t pr = pread(bfd, &flip_b, 1u, (off_t)(wm_off + WM_HEADER_SIZE + WM_LINE_BYTES + 12u));
    flip_b ^= 0xFFu;
    ssize_t pw = pwrite(bfd, &flip_b, 1u, (off_t)(wm_off + WM_HEADER_SIZE + WM_LINE_BYTES + 12u));
    close(bfd);

    int ok_open = (st_good == TILEFILE_OK && st_bad == TILEFILE_OK && pr == 1 && pw == 1);
    uint64_t pyr_cnt = st_good == TILEFILE_OK ? tilefile_pyramid_tiles(&tf) : 0u;

    _Atomic int go = 0;
    pthread_t tids[8];
    struct conc_reader_arg args[8];
    int started = 0;
    int join_err = 0;
    if (ok_open && pyr_cnt >= 5u) {
        for (int i = 0; i < 8; i++) {
            args[i] = (struct conc_reader_arg){
                .tf = &tf,
                .bad_tf = &bad_tf,
                .box = &box,
                .t0 = t0,
                .t1 = t1,
                .want_world_all = n,
                .want_z1 = {want_z1[0], want_z1[1], want_z1[2], want_z1[3]},
                .want_world_time = want_world_time,
                .want_box_all = want_box_all,
                .want_box_time = want_box_time,
                .go = &go,
                .tid = i,
                .failed = 0,
            };
            if (pthread_create(&tids[i], NULL, conc_reader_worker, &args[i]) != 0)
                break;
            started++;
        }
        atomic_store_explicit(&go, 1, memory_order_release);
        for (int i = 0; i < started; i++) {
            if (pthread_join(tids[i], NULL) != 0)
                join_err = 1;
        }
    }
    if (st_good == TILEFILE_OK)
        tilefile_close(&tf);
    if (st_bad == TILEFILE_OK)
        tilefile_close(&bad_tf);
    unlink(good_path);
    unlink(bad_path);

    CHECK(ok_open);
    CHECK(pyr_cnt >= 5u);
    CHECK(started == 8 && join_err == 0);
    for (int i = 0; i < 8; i++)
        CHECK(args[i].failed == 0);
}

static void cached_gpt2_wm_parity_explain_corrupt_and_1mib_stress(void)
{
    /* Build a multi-superblock timed .gpt2 with pyramid + WM (enough points to span multiple
     * superblocks, pyramid tiles, and WM chunks). */
    const size_t n = 40000u;
    uint64_t *codes = malloc(n * sizeof *codes);
    int64_t *ts = malloc(n * sizeof *ts);
    CHECK(codes != NULL && ts != NULL);

    struct area_box box;
    const char *why = NULL;
    CHECK(area_parse_bbox("-90,-45,90,45", &box, &why) == 0);
    const int64_t t0 = 1700000200, t1 = 1700000700;
    uint64_t want_z1[4] = {0, 0, 0, 0};
    uint64_t want_world_time = 0, want_box_all = 0, want_box_time = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t wx = (uint32_t)(((uint64_t)i * UINT64_C(2654435761)) & UINT32_MAX);
        uint32_t wy = (uint32_t)(((uint64_t)i * UINT64_C(2246822519) + 17u) & UINT32_MAX);
        codes[i] = geo_code(wx, wy);
        want_z1[((wy >> 31) << 1) | (wx >> 31)]++;
        int64_t t = 1700000000 + (int64_t)((i * 37u) % 1000u);
        ts[i] = t;
        int in_t = (t >= t0 && t <= t1);
        int in_b = (wx >= box.x0 && wx <= box.x1 && wy >= box.y0 && wy <= box.y1);
        if (in_t)
            want_world_time++;
        if (in_b)
            want_box_all++;
        if (in_b && in_t)
            want_box_time++;
    }
    size_t sz = 0;
    unsigned char *buf = build_timed_gpt2_buf_ex(codes, ts, n, 8u << 20, 4096u, 1u, &sz, NULL);
    CHECK(buf != NULL);
    free(codes);
    free(ts);

    /* 1. Warm repeat explain counters (bytes_crc == 0 && chunk_reads == 0 && cache_hits > 0) and
     *    exact cached vs uncached parity across tiles, counts, wm_access, wm_select, wm_extract. */
    struct tilefile tf_unc, tf_c;
    CHECK(tilefile_check(buf, sz, &tf_unc) == TILEFILE_OK);
    CHECK(tilefile_check(buf, sz, &tf_c) == TILEFILE_OK);
    struct blkcache *cache64 = blkcache_new(64u);
    CHECK(cache64 != NULL);
    tilefile_set_cache(&tf_c, cache64);

    uint64_t *px_u = malloc(RENDER_PIXELS * sizeof *px_u);
    uint64_t *px_c = malloc(RENDER_PIXELS * sizeof *px_c);
    CHECK(px_u != NULL && px_c != NULL);
    uint64_t pts_u = 0, pts_c = 0;

    /* Untimed dense tile 0/0/0: cold then warm repeat -> 0 chunk_reads, 0 bytes_crc, >= 1 cache_hits. */
    CHECK(render_count_checked(&tf_unc, 0u, 0u, 0u, px_u, &pts_u) == RENDER_OK);
    tilefile_explain_reset();
    CHECK(render_count_checked(&tf_c, 0u, 0u, 0u, px_c, &pts_c) == RENDER_OK);
    struct tilefile_explain ex_cold = {0}, ex_warm = {0};
    tilefile_explain_get(&ex_cold);
    CHECK(ex_cold.chunk_reads > 0u && ex_cold.bytes_crc > 0u);
    CHECK_EQ_U64(pts_u, pts_c);
    CHECK(memcmp(px_u, px_c, RENDER_PIXELS * sizeof *px_u) == 0);

    tilefile_explain_reset();
    CHECK(render_count_checked(&tf_c, 0u, 0u, 0u, px_c, &pts_c) == RENDER_OK);
    tilefile_explain_get(&ex_warm);
    CHECK_EQ_U64(ex_warm.chunk_reads, 0u);
    CHECK_EQ_U64(ex_warm.bytes_crc, 0u);
    CHECK(ex_warm.cache_hits > 0u);
    CHECK(memcmp(px_u, px_c, RENDER_PIXELS * sizeof *px_u) == 0);

    /* Timed tile 0/0/0: cold then warm repeat -> 0 chunk_reads, 0 bytes_crc, cache_hits > 0. */
    CHECK(render_count_checked_time(&tf_unc, 0u, 0u, 0u, t0, t1, px_u, &pts_u) == RENDER_OK);
    tilefile_explain_reset();
    CHECK(render_count_checked_time(&tf_c, 0u, 0u, 0u, t0, t1, px_c, &pts_c) == RENDER_OK);
    CHECK_EQ_U64(pts_u, pts_c);
    CHECK_EQ_U64(pts_c, want_world_time);
    CHECK(memcmp(px_u, px_c, RENDER_PIXELS * sizeof *px_u) == 0);

    tilefile_explain_reset();
    CHECK(render_count_checked_time(&tf_c, 0u, 0u, 0u, t0, t1, px_c, &pts_c) == RENDER_OK);
    tilefile_explain_get(&ex_warm);
    CHECK_EQ_U64(ex_warm.chunk_reads, 0u);
    CHECK_EQ_U64(ex_warm.bytes_crc, 0u);
    CHECK(ex_warm.cache_hits > 0u);
    CHECK(ex_warm.intervals > 0u);
    CHECK(ex_warm.ranks > 0u);
    CHECK(memcmp(px_u, px_c, RENDER_PIXELS * sizeof *px_u) == 0);

    /* Timed bbox count: cold then warm repeat -> exact parity + 0 chunk_reads/bytes_crc on repeat. */
    uint64_t bc_u = 0, bc_c = 0;
    CHECK(area_count_checked_time(&tf_unc, &box, t0, t1, &bc_u, NULL) == AREA_OK);
    CHECK(area_count_checked_time(&tf_c, &box, t0, t1, &bc_c, NULL) == AREA_OK);
    CHECK_EQ_U64(bc_u, want_box_time);
    CHECK_EQ_U64(bc_c, want_box_time);

    tilefile_explain_reset();
    CHECK(area_count_checked_time(&tf_c, &box, t0, t1, &bc_c, NULL) == AREA_OK);
    tilefile_explain_get(&ex_warm);
    CHECK_EQ_U64(ex_warm.chunk_reads, 0u);
    CHECK_EQ_U64(ex_warm.bytes_crc, 0u);
    CHECK(ex_warm.cache_hits > 0u);
    CHECK(ex_warm.edges > 0u);

    /* Cached wm_access, wm_select, wm_extract parity vs uncached. */
    struct wm_cursor *wu = wm_cursor_acquire(tilefile_wm(&tf_unc));
    struct wm_cursor *wc = wm_cursor_acquire(tilefile_wm(&tf_c));
    CHECK(wu != NULL && wc != NULL);
    for (uint64_t p = 0; p < n; p += 1337u) {
        uint16_t bu = 0, bc = 0;
        CHECK(wm_access(wu, p, &bu) == 0);
        CHECK(wm_access(wc, p, &bc) == 0);
        CHECK_EQ_U64(bu, bc);
    }
    for (uint16_t bkt = 0; bkt < 20u; bkt++) {
        int fu = 0, fc = 0;
        uint64_t pu = 0, pc = 0;
        CHECK(wm_select(wu, bkt, 5u, &fu, &pu) == 0);
        CHECK(wm_select(wc, bkt, 5u, &fc, &pc) == 0);
        CHECK(fu == fc && pu == pc);
    }
    uint16_t ex_u[128], ex_c[128];
    CHECK(wm_extract(wu, 1000u, 1128u, ex_u) == 0);
    CHECK(wm_extract(wc, 1000u, 1128u, ex_c) == 0);
    CHECK(memcmp(ex_u, ex_c, sizeof ex_u) == 0);
    wm_cursor_release(wu);
    wm_cursor_release(wc);

    free(px_u);
    free(px_c);
    tilefile_close(&tf_unc);
    tilefile_close(&tf_c);
    blkcache_free(cache64);

    /* 2. Cold-cache bit-flips AND CRC-valid malformed blocks in superblock, pyramid blob, AND WM chunk
     *    MUST fail cleanly and NEVER be admitted into the cache (a repeat query must STILL fail!). */
    uint64_t wm_off = load_le64(buf + 344u);
    unsigned char *bad = malloc(sz);
    CHECK(bad != NULL);
    struct blkcache *chk_cache = blkcache_new(16u);
    CHECK(chk_cache != NULL);

    /* 2a. Superblock 0 bit-flip. */
    memcpy(bad, buf, sz);
    bad[GPT2_HEADER_SIZE + 10u] ^= 0x01u;
    struct tilefile btf;
    CHECK(tilefile_check(bad, sz, &btf) == TILEFILE_OK);
    tilefile_set_cache(&btf, chk_cache);
    uint64_t tmp_code = 0;
    CHECK(tilefile_read_code(&btf, 0u, &tmp_code) != 0);
    CHECK(tilefile_read_code(&btf, 0u, &tmp_code) != 0); /* still fails: not admitted! */
    tilefile_close(&btf);

    /* 2b. Pyramid blob bit-flip (root tile 0/0/0 at pidx[0].file_off). */
    unsigned char *png = NULL;
    size_t png_sz = 0;
    uint64_t rpts = 0;
    uint64_t pidx_off = load_le64(buf + 320u);
    uint64_t root_foff = load_le64(buf + pidx_off + 8u);
    memcpy(bad, buf, sz);
    bad[root_foff] ^= 0x01u;
    CHECK(tilefile_check(bad, sz, &btf) == TILEFILE_OK);
    tilefile_set_cache(&btf, chk_cache);
    CHECK(render_tile(&btf, 0u, 0u, 0u, &png, &png_sz, &rpts) == RENDER_DATA_ERROR);
    CHECK(render_tile(&btf, 0u, 0u, 0u, &png, &png_sz, &rpts) == RENDER_DATA_ERROR);
    tilefile_close(&btf);

    /* 2c. WM chunk 0 bit-flip on cold-cache fd (corrupted after open, before first cached read). */
    {
        char wpath[] = "/tmp/gpstiles-s25-wbad-XXXXXX";
        int wfd = mkstemp(wpath);
        CHECK(wfd >= 0);
        size_t ww = 0;
        while (ww < sz) {
            ssize_t w = write(wfd, buf + ww, sz - ww);
            if (w <= 0)
                break;
            ww += (size_t)w;
        }
        CHECK(ww == sz);
        CHECK(tilefile_open(wpath, &btf) == TILEFILE_OK);
        tilefile_set_cache(&btf, chk_cache);
        unsigned char wb_byte = 0;
        CHECK(pread(wfd, &wb_byte, 1u, (off_t)(wm_off + WM_HEADER_SIZE + WM_LINE_BYTES + 12u)) == 1);
        wb_byte ^= 0x01u;
        CHECK(pwrite(wfd, &wb_byte, 1u, (off_t)(wm_off + WM_HEADER_SIZE + WM_LINE_BYTES + 12u)) == 1);
        close(wfd);
        uint64_t tcnt = 0;
        CHECK(tilefile_count_tile_time(&btf, 0u, 0u, 0u, t0, t1, &tcnt) == -3);
        CHECK(tilefile_count_tile_time(&btf, 0u, 0u, 0u, t0, t1, &tcnt) == -3);
        tilefile_close(&btf);
        unlink(wpath);
    }

    /* 2d. CRC-VALID malformed FOR-64 superblock with cache attached (Codex R1 #9):
     *     Corrupt subblock 1's bw to 65 while keeping subblock 0 intact and recomputing block_crcs[0],
     *     dir_crc32, and header_crc32. Requesting index 0 (valid subblock 0) MUST fail on BOTH first
     *     and repeat queries (proves full for64_validate_super runs on admission and blocks caching). */
    {
        memcpy(bad, buf, sz);
        uint64_t b_cnt = load_le64(bad + 280u);
        uint64_t d_off = load_le64(bad + 312u);
        uint64_t p_off = load_le64(bad + 320u);
        uint64_t sb0_off = GPT2_HEADER_SIZE;
        uint64_t sb0_end = load_le64(bad + d_off + b_cnt * 8u + 8u);
        uint16_t rel1 = (uint16_t)((uint16_t)bad[sb0_off + 2u] | ((uint16_t)bad[sb0_off + 3u] << 8));
        bad[sb0_off + rel1 + 8u] = 65u; /* invalid bw in subblock 1; subblock 0 stays valid */
        uint32_t sb0_crc = crc32_all(bad + sb0_off, (size_t)(sb0_end - sb0_off));
        store_le32(bad + d_off + (2u * b_cnt + 1u) * 8u, sb0_crc);
        uint32_t dir_crc = crc32_all(bad + d_off, (size_t)(p_off - d_off));
        store_le32(bad + 336u, dir_crc);
        recompute_gpt2_header_crc(bad);

        CHECK(tilefile_check(bad, sz, &btf) == TILEFILE_OK);
        tilefile_set_cache(&btf, chk_cache);
        CHECK(tilefile_read_code(&btf, 0u, &tmp_code) != 0);
        CHECK(tilefile_read_code(&btf, 0u, &tmp_code) != 0); /* still fails: never admitted! */
        tilefile_close(&btf);
    }

    /* 2e. CRC-VALID malformed WM chunk with cache attached (Codex R1 #9):
     *     Build a timed .gpt2 with max_bucket == domain_max (255, wm_bits == 8) so wm_open checks
     *     first/last lines cleanly; corrupt interior line 1's prefix1 in chunk 0 AND forge valid
     *     chunk_crcs + wm_crc32 + header_crc32. Reading valid line 0 in chunk 0 MUST fail TWICE! */
    {
        const size_t mn = 5000u;
        uint64_t *mc = malloc(mn * sizeof *mc);
        int64_t *mt = malloc(mn * sizeof *mt);
        CHECK(mc != NULL && mt != NULL);
        for (size_t i = 0; i < mn; i++) {
            mc[i] = geo_code((uint32_t)(i * 100000u), (uint32_t)(i * 100000u));
            mt[i] = 1700000000 + (int64_t)(i & 255u);
        }
        size_t msz = 0;
        unsigned char *mbuf = build_timed_gpt2_buf_ex(mc, mt, mn, 4u << 20, 4096u, 1u, &msz, NULL);
        CHECK(mbuf != NULL);
        free(mc);
        free(mt);
        uint64_t m_wmoff = load_le64(mbuf + 344u);
        /* Corrupt interior line 1 prefix1 on level 0 (line 0 and last line stay intact) + forge CRCs. */
        store_le64(mbuf + m_wmoff + WM_HEADER_SIZE + WM_LINE_BYTES, UINT64_C(4999));
        forge_wm_crcs(mbuf, msz);

        CHECK(tilefile_check(mbuf, msz, &btf) == TILEFILE_OK);
        tilefile_set_cache(&btf, chk_cache);
        uint64_t mcnt = 0;
        CHECK(tilefile_count_tile_time(&btf, 0u, 0u, 0u, 1700000010, 1700000100, &mcnt) == -3);
        CHECK(tilefile_count_tile_time(&btf, 0u, 0u, 0u, 1700000010, 1700000100, &mcnt) == -3);
        tilefile_close(&btf);
        free(mbuf);
    }

    /* 2f. Structurally-valid CRC-ONLY superblock mismatch (proves sb_fetch_verified checks CRC-32,
     *     not just FOR-64 syntax): flip block_crcs[0] ^= 1 and recompute dir_crc32 + header_crc32. */
    {
        memcpy(bad, buf, sz);
        uint64_t b_cnt = load_le64(bad + 280u);
        uint64_t d_off = load_le64(bad + 312u);
        uint64_t p_off = load_le64(bad + 320u);
        size_t crc0_pos = (size_t)(d_off + (2u * b_cnt + 1u) * 8u);
        store_le32(bad + crc0_pos, load_le32(bad + crc0_pos) ^ 1u);
        store_le32(bad + 336u, crc32_all(bad + d_off, (size_t)(p_off - d_off)));
        recompute_gpt2_header_crc(bad);
        CHECK(tilefile_check(bad, sz, &btf) == TILEFILE_OK);
        tilefile_set_cache(&btf, chk_cache);
        CHECK(tilefile_read_code(&btf, 0u, &tmp_code) != 0);
        CHECK(tilefile_read_code(&btf, 0u, &tmp_code) != 0); /* never admitted! */
        tilefile_close(&btf);
    }

    /* 2g. Structurally-valid CRC-ONLY WM corruption (cancelling 0->1 and 1->0 bit swap inside chunk 0
     *     line 1 preserves exact line popcount & prefix1 continuity -> ONLY admission CRC-32 catches it!). */
    {
        char cpath[] = "/tmp/gpstiles-s25-wcrc-XXXXXX";
        int cfd = mkstemp(cpath);
        CHECK(cfd >= 0);
        size_t cw = 0;
        while (cw < sz) {
            ssize_t w = write(cfd, buf + cw, sz - cw);
            if (w <= 0)
                break;
            cw += (size_t)w;
        }
        CHECK(cw == sz);
        CHECK(tilefile_open(cpath, &btf) == TILEFILE_OK);
        tilefile_set_cache(&btf, chk_cache);
        off_t woff = (off_t)(wm_off + WM_HEADER_SIZE + WM_LINE_BYTES + 8u);
        unsigned char raw8[8];
        CHECK(pread(cfd, raw8, 8u, woff) == 8);
        uint64_t word = load_le64(raw8);
        CHECK(word != 0u && word != UINT64_MAX);
        unsigned b0 = 0u, b1 = 0u;
        while (((word >> b0) & 1u) != 0u)
            b0++;
        while (((word >> b1) & 1u) == 0u)
            b1++;
        word ^= (UINT64_C(1) << b0) | (UINT64_C(1) << b1); /* popcount identical! */
        store_le64(raw8, word);
        CHECK(pwrite(cfd, raw8, 8u, woff) == 8);
        close(cfd);
        uint64_t tcnt = 0;
        CHECK(tilefile_count_tile_time(&btf, 0u, 0u, 0u, t0, t1, &tcnt) == -3);
        CHECK(tilefile_count_tile_time(&btf, 0u, 0u, 0u, t0, t1, &tcnt) == -3);
        tilefile_close(&btf);
        unlink(cpath);
    }
    blkcache_free(chk_cache);
    free(bad);

    /* 3. 8-worker shared cache concurrency stress across 1 MiB (eviction pressure), 2 MiB (superblock
     *    pin_ent[2] boundary), and 16 MiB (both pin_ent[2] AND WM lvl_pin[16][2] active under TSan!). */
    char good_path[] = "/tmp/gpstiles-s25-good-XXXXXX";
    char bad_path[] = "/tmp/gpstiles-s25-bad-XXXXXX";
    int gfd = mkstemp(good_path);
    int bfd = mkstemp(bad_path);
    CHECK(gfd >= 0 && bfd >= 0);
    size_t wg = 0, wb = 0;
    while (wg < sz) {
        ssize_t w = write(gfd, buf + wg, sz - wg);
        if (w <= 0)
            break;
        wg += (size_t)w;
    }
    while (wb < sz) {
        ssize_t w = write(bfd, buf + wb, sz - wb);
        if (w <= 0)
            break;
        wb += (size_t)w;
    }
    close(gfd);
    free(buf);
    CHECK(wg == sz && wb == sz);

    struct tilefile tf_s, bad_s;
    enum tilefile_status st_g = tilefile_open(good_path, &tf_s);
    enum tilefile_status st_b = tilefile_open(bad_path, &bad_s);
    unsigned char flip_b = 0;
    ssize_t pr = pread(bfd, &flip_b, 1u, (off_t)(wm_off + WM_HEADER_SIZE + WM_LINE_BYTES + 12u));
    flip_b ^= 0xFFu;
    ssize_t pw = pwrite(bfd, &flip_b, 1u, (off_t)(wm_off + WM_HEADER_SIZE + WM_LINE_BYTES + 12u));
    close(bfd);
    CHECK(st_g == TILEFILE_OK && st_b == TILEFILE_OK && pr == 1 && pw == 1);

    static const unsigned stress_mibs[3] = {1u, 2u, 16u};
    for (size_t mi = 0; mi < 3u; mi++) {
        struct blkcache *scache = blkcache_new(stress_mibs[mi]);
        CHECK(scache != NULL);
        tilefile_set_cache(&tf_s, scache);
        tilefile_set_cache(&bad_s, scache);

        _Atomic int go = 0;
        pthread_t tids[8];
        struct conc_reader_arg args[8];
        int started = 0;
        for (int i = 0; i < 8; i++) {
            args[i] = (struct conc_reader_arg){
                .tf = &tf_s,
                .bad_tf = &bad_s,
                .box = &box,
                .t0 = t0,
                .t1 = t1,
                .want_world_all = n,
                .want_z1 = {want_z1[0], want_z1[1], want_z1[2], want_z1[3]},
                .want_world_time = want_world_time,
                .want_box_all = want_box_all,
                .want_box_time = want_box_time,
                .go = &go,
                .tid = i,
                .failed = 0,
            };
            if (pthread_create(&tids[i], NULL, conc_reader_worker, &args[i]) != 0)
                break;
            started++;
        }
        atomic_store_explicit(&go, 1, memory_order_release);
        for (int i = 0; i < started; i++)
            CHECK(pthread_join(tids[i], NULL) == 0);
        CHECK(started == 8);
        for (int i = 0; i < 8; i++)
            CHECK(args[i].failed == 0);
        CHECK(blkcache_used_bytes(scache) <= blkcache_capacity_bytes(scache));

        tilefile_set_cache(&tf_s, NULL);
        tilefile_set_cache(&bad_s, NULL);
        blkcache_free(scache);
    }

    tilefile_close(&tf_s);
    tilefile_close(&bad_s);
    unlink(good_path);
    unlink(bad_path);
}

const struct check_case wm_cases[] = {
    {"wm_popcount_dispatch_matches_scalar_swar",
     "broken x86-64 popcnt dispatch, wrong SWAR bitmask, untested software fallback, unsafe error sanitization, or first-use pthread_once data race across threads (step 24)",
     wm_popcount_dispatch_matches_scalar_swar},
    {"wm_params_and_filter_respect_quantized_interval_and_partition_additivity",
     "wrong bucket step selection, UB on negative/extreme timestamps, sub-step empty window returning points, or partition additivity broken at integer cuts (step 21)",
     wm_params_and_filter_respect_quantized_interval_and_partition_additivity},
    {"wm_roundtrip_boundaries_and_random_queries_match_linear_scan",
     "off-by-one errors at 448-bit line / 4 KiB chunk boundaries, broken rank0/rank1 or shared-prefix BFS range count, or wrong wm_access/wm_extract/wm_range_positions (step 21)",
     wm_roundtrip_boundaries_and_random_queries_match_linear_scan},
    {"wm_in_ram_and_streaming_builders_are_byte_identical",
     "4-handle out-of-core streaming WM builder diverging from in-RAM ping-pong builder on any bit depth (step 21)",
     wm_in_ram_and_streaming_builders_are_byte_identical},
    {"radix_sort_pairs_matches_qsort_with_heavy_duplicates",
     "parallel 128-bit (code, ts) radix sort dropping/reordering duplicate codes or mishandling signed timestamps (step 21)",
     radix_sort_pairs_matches_qsort_with_heavy_duplicates},
    {"corrupt_wm_sections_and_bad_headers_are_rejected",
     "corrupt WM header, chunk CRC, post-first-read disk corruption, forged interior prefix1 off-by-1, non-zero pad/tail bits, out-of-range timestamps, bad flags, temp-disk error, or out-of-range push silently accepted or crashing (step 21)",
     corrupt_wm_sections_and_bad_headers_are_rejected},
    {"hand_assembled_wm_binary_and_pts_framing_match_design_spec",
     "DESIGN.md §9.3 WM binary header offsets disagreeing with wm_open, legacy .pts starting with GPSTPTT\\0 rejected, or magic-corrupted timed .pts misread as coordinates (step 21)",
     hand_assembled_wm_binary_and_pts_framing_match_design_spec},
    {"timed_gpt2_render_area_and_export_match_brute_force_oracle",
     "multi-run timed build diverging from single-run, depth-step/4-quadrant parallel timed render differing from brute-force pixel counts, concurrent quadrant thread-claim races, lost worker error detail, or timed box count/export disagreeing with linear scan (step 21/24)",
     timed_gpt2_render_area_and_export_match_brute_force_oracle},
    {"concurrent_shared_gpt2_and_wm_readers_are_race_free",
     "data races on sb_verified/pidx_verified atomic bitsets over shared pread fds, zoom-1 count mismatch, cursor aliasing, or thread-local error races across concurrent .gpt2/WM readers under ThreadSanitizer (step 24)",
     concurrent_shared_gpt2_and_wm_readers_are_race_free},
    {"cached_gpt2_wm_parity_explain_corrupt_and_1mib_stress",
     "checked-data cache diverging from uncached results, failing to hit bytes_crc==0/chunk_reads==0 on warm repeats, admitting corrupt blocks on cold bit-flips, or racing under 8-worker 1 MiB shared cache contention (step 25)",
     cached_gpt2_wm_parity_explain_corrupt_and_1mib_stress},
};
const size_t wm_cases_count = sizeof wm_cases / sizeof wm_cases[0];
