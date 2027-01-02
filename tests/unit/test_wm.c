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
#include "radix_pair.h"
#include "read_batch.h"
#include "render.h"
#include "rows_in_box.h"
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

    /* Without a step of its own data gets the shortest of these in which its span fits, or beyond a year just what it needs. */
    static const uint32_t usual[] = {1u,    2u,    5u,    10u,    15u,    30u,    60u,    120u,    300u,    600u,     900u,
                                     1800u, 3600u, 7200u, 10800u, 21600u, 43200u, 86400u, 172800u, 604800u, 2592000u, 31536000u, 31536001u};
    for (size_t i = 0u; i + 1u < sizeof usual / sizeof usual[0]; i++) {
        const int64_t fits = 65536 * (int64_t)usual[i];
        CHECK(wm_choose_params(-7, -7 + fits - 1, 0u, &p, NULL) == 0 && p.t_step == usual[i] && p.max_bucket == 65535u && p.wm_bits == 16u);
        CHECK(wm_choose_params(-7, -7 + fits, 0u, &p, NULL) == 0 && p.t_step == usual[i + 1u]);
    }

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
    CHECK(wm_write_section(out, spool, n, &p, &tf, 64u << 20, NULL, &wm_bytes, &wm_crc) == BUILD_OK);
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
     * coalesce into at most 1 pread() per level (dropping early when intervals empty out) in
     * counting and exactly 1 pread() per level in extraction. */
    if (wm_bits >= 4u && n >= 448u * 11u) {
        uint32_t dlo = 1u, dhi = (1u << wm_bits) - 2u;
        struct wm_interval same_chk[2] = {{0u, 10u}, {448u * 10u, 448u * 10u + 5u}};
        uint64_t sc_cnt[2] = {0, 0};
        wm_cursor_reset_stats(cur);
        CHECK(wm_range_count_many(cur, same_chk, 2u, dlo, dhi, sc_cnt) == 0);
        CHECK_EQ_U64(0u, wm_cursor_level_regressions(cur));
        if (n <= 64u * 448u)
            CHECK(wm_cursor_io_reads(cur) >= 1u && wm_cursor_io_reads(cur) <= wm_bits);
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
        struct wm_params p = {0, 3, 0, 1u, 2u, 3u, 0};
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
        CHECK(wm_write_section(out, sp, big_n, &p, &tf, 64u << 20, NULL, &wb, &wcrc) == BUILD_OK);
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
    const int unused = dup(1);
    CHECK(unused >= 0 && close(unused) == 0);
    for (size_t c = 0; c < 240u; c++) {
        /* With few points the halves of a level, which lie in two files, meet anywhere in a word, and both can be in it. */
        const uint64_t n = c < 4u ? (c == 1u ? 600000u : 10000u) : 1u + check_rand() % 200u;
        uint32_t wb = bits_cases[c % 4u];
        uint32_t mask = (1u << wb) - 1u;
        FILE *spool = tmpfile();
        CHECK(spool != NULL);
        uint32_t max_b = 0;
        uint64_t sum = 0;
        for (uint64_t i = 0; i < n; i++) {
            uint16_t v = (uint16_t)(check_rand() & mask);
            if (v > max_b)
                max_b = v;
            sum += v;
            unsigned char b[2];
            store_le16(b, v);
            CHECK(fwrite(b, 1, 2, spool) == 2);
        }
        struct wm_params p = {0, (int64_t)max_b, 0, 1u, wb, max_b, 0};
        struct wm_tmp_factory tf = {open_tmp_cb, NULL};

        FILE *out_ram = tmpfile();
        FILE *out_stream = tmpfile();
        CHECK(out_ram != NULL && out_stream != NULL);
        uint64_t b_ram = 0, b_str = 0;
        uint32_t crc_ram = 0, crc_str = 0;
        /* The one with files first: it leaves the caller's file as it is, and the index's behind the index. */
        CHECK(wm_write_section(out_stream, spool, n, &p, &tf, 0u, &sum, &b_str, &crc_str) == BUILD_OK);
        CHECK(ftello(out_stream) == (off_t)b_str);
        CHECK(wm_write_section(out_ram, spool, n, &p, &tf, 64u << 20, &sum, &b_ram, &crc_ram) == BUILD_OK);
        CHECK(ftello(out_ram) == (off_t)b_ram);
        /* Buckets that don't add up to what the caller has counted have changed in the file. */
        const uint64_t wrong = c % 3u == 0u ? sum - 1u : sum + 1u;
        FILE *out_wrong = tmpfile();
        CHECK(out_wrong != NULL && wm_write_section(out_wrong, spool, n, &p, &tf, c / 4u % 2u == 0u ? 0u : 64u << 20, &wrong, NULL, NULL) == BUILD_TEMP_ERROR);
        fclose(out_wrong);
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
    const int now = dup(1);
    CHECK(now == unused && close(now) == 0); /* the number is free again: all temporary files are closed */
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
     *     and gpt2_writer_push_timed rejects a time outside of the file's with BUILD_BAD_TIME. */
    {
        FILE *sp = tmpfile(), *outf = tmpfile();
        CHECK(sp != NULL && outf != NULL);
        unsigned char b2[2] = {0, 0};
        for (int i = 0; i < 4; i++) {
            store_le16(b2, (uint16_t)i);
            CHECK(fwrite(b2, 1, 2, sp) == 2);
        }
        struct wm_params wp = {0, 3, 0, 1u, 2u, 3u, 0};
        struct wm_tmp_factory bad_tf = {fail_tmp_cb, NULL};
        uint64_t wb = 0;
        uint32_t wcrc = 0;
        errno = 0;
        CHECK(wm_write_section(outf, sp, 4u, &wp, &bad_tf, 0u, NULL, &wb, &wcrc) == BUILD_TEMP_ERROR);
        CHECK(errno == ENOSPC);
        /* Truncated spool also returns BUILD_TEMP_ERROR (never BUILD_READ_ERROR). */
        CHECK(ftruncate(fileno(sp), 4) == 0);
        struct wm_tmp_factory good_tf = {open_tmp_cb, NULL};
        CHECK(wm_write_section(outf, sp, 4u, &wp, &good_tf, 64u << 20, NULL, &wb, &wcrc) == BUILD_TEMP_ERROR);

        struct gpt2_writer *gw = NULL;
        CHECK(gpt2_writer_start_timed(outf, 2u, 0u, &wp, &good_tf, 64u << 20, &gw) == BUILD_OK);
        CHECK(gpt2_writer_push_timed(gw, 10u, 4) == BUILD_BAD_TIME); /* the last bucket is 3 */
        CHECK(gpt2_writer_push_timed(gw, 10u, -1) == BUILD_BAD_TIME);
        gpt2_writer_free(gw);

        /* No point in the first step or in the last one, though both have a bucket's number of two bits: a reader wouldn't see it. In steps of ten
         * seconds, one second beside the first or the last matters only to a file that knows its points' seconds. */
        const struct wm_params ten = {0, 39, 0, 10u, 2u, 3u, 0};
        for (int way = 0; way < 9; way++) {
            const struct build_header two = {.count = 2u, .max_x = 1u, .max_y = 3u};
            const struct wm_params *const p = way < 3 ? &wp : &ten;
            CHECK(ftruncate(fileno(outf), 0) == 0 && fseeko(outf, 0, SEEK_SET) == 0);
            CHECK(gpt2_writer_start_timed(outf, 2u, 0u, p, &good_tf, 64u << 20, &gw) == BUILD_OK);
            CHECK(way < 6 || gpt2_writer_set_seconds(gw) == BUILD_OK);
            CHECK(gpt2_writer_push_timed(gw, 10u, way % 3 == 1 ? 1 : 0) == BUILD_OK);
            CHECK(gpt2_writer_push_timed(gw, 11u, way % 3 == 2 ? p->t_max - 1 : p->t_max) == BUILD_OK);
            CHECK(gpt2_writer_finish(gw, &two) == (way % 3 == 0 || way / 3 == 1 ? BUILD_OK : BUILD_BAD_TIME));
            gpt2_writer_free(gw);
        }

        /* Points of one place come in the order of their times, also within a step. */
        CHECK(ftruncate(fileno(outf), 0) == 0 && fseeko(outf, 0, SEEK_SET) == 0);
        CHECK(gpt2_writer_start_timed(outf, 4u, 0u, &ten, &good_tf, 64u << 20, &gw) == BUILD_OK);
        CHECK(gpt2_writer_push_timed(gw, 10u, 25) == BUILD_OK);
        CHECK(gpt2_writer_push_timed(gw, 10u, 24) == BUILD_WRITE_ERROR);
        CHECK(gpt2_writer_push_timed(gw, 10u, 25) == BUILD_OK);
        CHECK(gpt2_writer_push_timed(gw, 11u, 0) == BUILD_OK);
        gpt2_writer_free(gw);

        /* A file can know its points' seconds if a time step has at most 65,536 of them, and says so also if each step is one second. */
        static const uint32_t steps[] = {1u, 2u, 65536u, 65537u};
        for (unsigned i = 0u; i < 4u; i++) {
            const struct wm_params time = {.t_max = 4 * (int64_t)steps[i] - 1, .t_step = steps[i], .wm_bits = 2u, .max_bucket = 3u};
            const struct build_header two = {.count = 2u, .max_x = 1u, .max_y = 3u};
            CHECK(ftruncate(fileno(outf), 0) == 0 && fseeko(outf, 0, SEEK_SET) == 0);
            CHECK(gpt2_writer_start_timed(outf, 2u, 0u, &time, &good_tf, 64u << 20, &gw) == BUILD_OK);
            CHECK(gpt2_writer_set_seconds(gw) == (i < 3u ? BUILD_OK : BUILD_STEP_TOO_LONG));
            if (i < 3u) {
                CHECK(gpt2_writer_push_timed(gw, 10u, 0) == BUILD_OK && gpt2_writer_push_timed(gw, 11u, time.t_max) == BUILD_OK);
                CHECK(gpt2_writer_finish(gw, &two) == BUILD_OK && fseeko(outf, 20, SEEK_SET) == 0);
                const int flags = fgetc(outf);
                CHECK(flags != EOF && ((unsigned)flags & GPT2_FLAG_SECONDS) != 0u);
            }
            gpt2_writer_free(gw);
        }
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
    const int64_t *want_times; /* NULL: not asked for */
    size_t want_n;
    size_t got_n;
    size_t stop_after;
    int mismatch;
};

static int export_check_cb(const struct area_row *row, void *ctx)
{
    struct export_check_ctx *c = ctx;
    uint64_t code = geo_code(row->x, row->y);
    if (c->got_n >= c->want_n || c->want_codes[c->got_n] != code || (c->want_times != NULL && c->want_times[c->got_n] != row->time)) {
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
     *    rows_in_box() vs brute-force C oracle over 120,000 points. */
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
    int64_t *want_times = malloc(n * sizeof *want_times);
    CHECK(want_exp != NULL && want_times != NULL);
    for (size_t bi = 0; bi < sizeof boxes / sizeof boxes[0]; bi++) {
        /* Without a window, too, each point has its time. */
        size_t full_n = 0;
        for (size_t i = 0; i < n; i++) {
            uint32_t wx, wy;
            geo_split(sorted[i].code, &wx, &wy);
            if (wx < boxes[bi].x0 || wx > boxes[bi].x1 || wy < boxes[bi].y0 || wy > boxes[bi].y1)
                continue;
            int64_t raw_ts = (int64_t)(sorted[i].tkey ^ (UINT64_C(1) << 63));
            want_exp[full_n] = sorted[i].code;
            want_times[full_n] = wp->t_epoch + (int64_t)wm_bucket_of(wp, raw_ts) * wp->t_step;
            full_n++;
        }
        struct export_check_ctx fctx = {want_exp, want_times, full_n, 0, 0, 0};
        uint64_t f_emitted = 0;
        CHECK(rows_in_box(&tf, NULL, &boxes[bi], 0, 0, 0, 1, UINT64_MAX, export_check_cb, &fctx, &f_emitted) == AREA_OK);
        CHECK(fctx.mismatch == 0);
        CHECK_EQ_U64(full_n, fctx.got_n);
        CHECK_EQ_U64(full_n, f_emitted);

        /* limit == 0 must emit 0 points. */
        struct export_check_ctx zctx = {want_exp, want_times, full_n, 0, 0, 0};
        uint64_t z_emitted = 99u;
        CHECK(rows_in_box(&tf, NULL, &boxes[bi], 0, 0, 0, 1, 0u, export_check_cb, &zctx, &z_emitted) ==
              AREA_OK);
        CHECK(zctx.got_n == 0u && z_emitted == 0u);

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
                if (!flt.empty && b >= flt.lo && b <= flt.hi) {
                    want_exp[wn] = sorted[i].code;
                    want_times[wn] = wp->t_epoch + (int64_t)b * wp->t_step;
                    wn++;
                }
            }
            uint64_t got_ac = UINT64_MAX;
            CHECK(area_count_checked_time(&tf, &boxes[bi], t0, t1, &got_ac, NULL) == 0);
            CHECK_EQ_U64(wn, got_ac);

            struct export_check_ctx ectx = {want_exp, NULL, wn, 0, 0, 0};
            uint64_t emitted = 0;
            CHECK(rows_in_box(&tf, NULL, &boxes[bi], 1, t0, t1, 0, UINT64_MAX, export_check_cb, &ectx, &emitted) ==
                  AREA_OK);
            CHECK(ectx.mismatch == 0);
            CHECK_EQ_U64(wn, ectx.got_n);
            CHECK_EQ_U64(wn, emitted);

            struct export_check_ctx bctx = {want_exp, want_times, wn, 0, 0, 0};
            uint64_t b_emitted = 0;
            CHECK(rows_in_box(&tf, NULL, &boxes[bi], 1, t0, t1, 1, UINT64_MAX, export_check_cb, &bctx, &b_emitted) == AREA_OK);
            CHECK(bctx.mismatch == 0);
            CHECK_EQ_U64(wn, bctx.got_n);
            CHECK_EQ_U64(wn, b_emitted);

            if (wn >= 5u) {
                struct export_check_ctx lim = {want_exp, NULL, wn, 0, 0, 0};
                uint64_t lim_emitted = 0;
                CHECK(rows_in_box(&tf, NULL, &boxes[bi], 1, t0, t1, 0, 5u, export_check_cb, &lim, &lim_emitted) ==
                      AREA_OK);
                CHECK(lim.mismatch == 0);
                CHECK_EQ_U64(5u, lim.got_n);
                CHECK_EQ_U64(5u, lim_emitted);

                struct export_check_ctx blim = {want_exp, want_times, wn, 0, 0, 0};
                uint64_t blim_emitted = 0;
                CHECK(rows_in_box(&tf, NULL, &boxes[bi], 1, t0, t1, 1, 5u, export_check_cb, &blim, &blim_emitted) == AREA_OK);
                CHECK(blim.mismatch == 0);
                CHECK_EQ_U64(5u, blim.got_n);
                CHECK_EQ_U64(5u, blim_emitted);
            }
        }
    }
    free(want_times);
    free(want_exp);
    free(sorted);
    tilefile_close(&tf);
    free(buf1);
    free(codes);
    free(ts);

    /* 2. Exercise the 1M+ dense pyramid timed tile solver (N >= 2^20 = 1,048,576) under release,
     *    ASan/UBSan, and TSan builds, checking pixel-exact parity vs ground truth and concurrency. */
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

    /* Concurrent callers sharing one .gpt2 under TSan (joins all started threads before CHECK). */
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

    /* Corrupt WM level-0 chunk 20 (strictly inside the tile's pixel partition, untouched by
     * wm_open or tile bounds) and verify error + "wm:" detail propagate. */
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
    /* Forget which popcount this CPU has, so the workers really race to find out (earlier suites have asked). */
    wm_set_sw_popcnt_for_test(0);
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

/* ---- Step 26 Unit & Differential Fuzz Tests (DESIGN §12.9, TESTING §9) ---- */

static unsigned char *build_timed_gpt2_pyr_buf(const uint64_t *sorted_codes, const int64_t *sorted_ts, size_t n,
                                               uint64_t pyr_thresh, uint32_t user_step, size_t *size_out,
                                               struct wm_params *wp_out)
{
    if (n == 0u)
        return NULL;
    int64_t t_min = sorted_ts[0], t_max = sorted_ts[0];
    for (size_t i = 1u; i < n; i++) {
        if (sorted_ts[i] < t_min)
            t_min = sorted_ts[i];
        if (sorted_ts[i] > t_max)
            t_max = sorted_ts[i];
    }
    struct wm_params wp;
    if (wm_choose_params(t_min, t_max, user_step, &wp, NULL) != 0)
        return NULL;
    if (wp_out != NULL)
        *wp_out = wp;

    struct build_header stats;
    memset(&stats, 0, sizeof stats);
    stats.count = (uint64_t)n;
    stats.min_x = stats.min_y = UINT32_MAX;
    uint64_t prev_pix[GEO_MAX_ZOOM + 1u];
    uint64_t cur_pix[GEO_MAX_ZOOM + 1u];
    memset(cur_pix, 0, sizeof cur_pix);
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++)
        prev_pix[z] = UINT64_MAX;
    for (size_t i = 0u; i < n; i++) {
        uint64_t c = sorted_codes[i];
        uint32_t wx, wy;
        geo_split(c, &wx, &wy);
        if (wx < stats.min_x)
            stats.min_x = wx;
        if (wx > stats.max_x)
            stats.max_x = wx;
        if (wy < stats.min_y)
            stats.min_y = wy;
        if (wy > stats.max_y)
            stats.max_y = wy;
        for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++) {
            uint64_t pk = c >> (48u - 2u * z);
            if (pk == prev_pix[z]) {
                cur_pix[z]++;
            } else {
                prev_pix[z] = pk;
                cur_pix[z] = 1u;
            }
            if (cur_pix[z] > stats.max_pixel_count[z])
                stats.max_pixel_count[z] = cur_pix[z];
        }
    }
    stats.view_min_x = stats.min_x;
    stats.view_min_y = stats.min_y;
    stats.view_max_x = stats.max_x;
    stats.view_max_y = stats.max_y;

    FILE *out = tmpfile();
    if (out == NULL)
        return NULL;
    struct wm_tmp_factory tf = {open_tmp_cb, NULL};
    struct gpt2_writer *gw = NULL;
    if (gpt2_writer_start_timed(out, (uint64_t)n, pyr_thresh, &wp, &tf, 64u << 20, &gw) != BUILD_OK) {
        fclose(out);
        return NULL;
    }
    for (size_t i = 0u; i < n; i++) {
        if (gpt2_writer_push_timed(gw, sorted_codes[i], sorted_ts[i]) != BUILD_OK) {
            gpt2_writer_free(gw);
            fclose(out);
            return NULL;
        }
    }
    if (gpt2_writer_finish(gw, &stats) != BUILD_OK) {
        gpt2_writer_free(gw);
        fclose(out);
        return NULL;
    }
    gpt2_writer_free(gw);
    unsigned char *buf = slurp_file(out, size_out);
    fclose(out);
    return buf;
}

/* Exercises wm_range_count_many, wm_range_count_total, and wm_range_count_partition across empty-dropping,
 * interval merging, trailing-zero early exit (last_one_level), touching/cross-seam endpoints, multi-chunk
 * 448-bit/28,672-bit boundaries, cached vs uncached parity, deterministic coalescing vs early-death I/O
 * counts, deep last-level chunk corruption, and invalid argument rejection. */
static void wm_batch_total_and_partition_edge_cases_match_oracle(void)
{
    static const uint32_t bits_list[] = {1u, 2u, 4u, 8u, 16u};
    for (size_t bi = 0u; bi < sizeof bits_list / sizeof bits_list[0]; bi++) {
        uint32_t wb = bits_list[bi];
        uint32_t max_val = UINT32_C(1) << wb;
        uint32_t max_b = max_val - 1u;
        uint64_t n = wb == 16u ? 57345u : (wb == 8u ? 6000u : 2048u);
        uint16_t *buckets = malloc((size_t)n * sizeof *buckets);
        CHECK(buckets != NULL);

        /* Mix dense clusters, gap-collapsing runs of identical buckets, and planted extremes so
         * both touching-interval merging AND full-depth live branches are thoroughly covered. */
        for (uint64_t i = 0u; i < n; i++) {
            if (i < 10u) {
                /* Plant 0, 1, max_b - 1, max_b inside [0, 10) for deterministic full-depth coalescing. */
                if (i == 0u)
                    buckets[i] = 0u;
                else if (i == 1u)
                    buckets[i] = 1u <= max_b ? 1u : 0u;
                else if (i == 2u)
                    buckets[i] = (uint16_t)(max_b > 0u ? max_b - 1u : 0u);
                else if (i == 3u)
                    buckets[i] = (uint16_t)max_b;
                else
                    buckets[i] = (uint16_t)(check_rand() & max_b);
            } else if (i >= 448u * 10u && i < 448u * 10u + 5u) {
                /* Same-chunk line 10 (> WM_GAP_LINES from line 0) also planted with 0, 1, max_b-1, max_b. */
                uint64_t k = i - 448u * 10u;
                buckets[i] = (uint16_t)(k == 0u   ? 0u
                                        : k == 1u ? (1u <= max_b ? 1u : 0u)
                                        : k == 2u ? (max_b > 0u ? max_b - 1u : 0u)
                                                  : max_b);
            } else if (i >= 100u && i < 160u) {
                buckets[i] = 0u; /* pure-zero block for early-death & gap collapse */
            } else if (i >= 160u && i < 220u) {
                buckets[i] = (uint16_t)max_b; /* pure-max block separating two bucket-0 regions */
            } else if (i >= 220u && i < 280u) {
                buckets[i] = 0u;
            } else {
                buckets[i] = (uint16_t)(check_rand() & max_b);
            }
        }
        /* Guarantee max_b actually appears so wm_open accepts wm_bits. */
        buckets[n - 1u] = (uint16_t)max_b;

        struct wm_params wp = {
            .t_min = 0,
            .t_max = (int64_t)max_b,
            .t_epoch = 0,
            .t_step = 1u,
            .wm_bits = wb,
            .max_bucket = max_b,
        };
        FILE *spool = tmpfile();
        FILE *out = tmpfile();
        CHECK(spool != NULL && out != NULL);
        for (uint64_t i = 0u; i < n; i++) {
            unsigned char b2[2];
            store_le16(b2, buckets[i]);
            CHECK(fwrite(b2, 1, 2, spool) == 2);
        }
        struct wm_tmp_factory tf = {open_tmp_cb, NULL};
        uint64_t wm_bytes = 0u;
        uint32_t wm_crc = 0u;
        CHECK(wm_write_section(out, spool, n, &wp, &tf, 64u << 20, NULL, &wm_bytes, &wm_crc) == BUILD_OK);
        fclose(spool);

        size_t buf_sz = 0u;
        unsigned char *buf = slurp_file(out, &buf_sz);
        CHECK(buf != NULL && buf_sz == wm_bytes);
        CHECK(fflush(out) == 0);
        int fd = fileno(out);
        CHECK(fd >= 0);

        struct wm_index *wm_unc = NULL, *wm_cac = NULL;
        CHECK(wm_open(fd, NULL, wm_bytes, n, 0u, wm_bytes, wp.t_epoch, wp.t_step, wp.wm_bits, wp.max_bucket == max_b ? wm_crc : 0u,
                      &wm_unc) == TILEFILE_OK);
        CHECK(wm_open(-1, buf, wm_bytes, n, 0u, wm_bytes, wp.t_epoch, wp.t_step, wp.wm_bits, wm_crc, &wm_cac) == TILEFILE_OK);
        struct blkcache *cache = blkcache_new(8u);
        CHECK(cache != NULL);
        wm_set_cache(wm_cac, cache, 9001u + bi);

        struct wm_cursor *c_unc = wm_cursor_new(wm_unc);
        struct wm_cursor *c_cac = wm_cursor_new(wm_cac);
        CHECK(c_unc != NULL && c_cac != NULL);

        /* Deterministic coalescing & early-death I/O read proofs (when 1 chunk covers lines 0..10). */
        if (wb == 8u && n <= 64u * 448u) {
            struct wm_interval same_chk[2] = {{0u, 10u}, {448u * 10u, 448u * 10u + 5u}};
            uint64_t got2[2] = {0, 0};
            wm_cursor_reset_stats(c_unc);
            CHECK(wm_range_count_many(c_unc, same_chk, 2u, 1u, max_b - 1u, got2) == 0);
            CHECK_EQ_U64(0u, wm_cursor_level_regressions(c_unc));
            CHECK_EQ_U64(wb, wm_cursor_io_reads(c_unc)); /* both branches live to level wb-1 -> exact wb reads */

            /* Early death: [100, 160) has ONLY bucket 0, query [129, 255] has last_one_level(129, 8) == 7
             * (all 8 levels WOULD run if empty intervals were not dropped), yet dies at level 0 -> 1 read! */
            struct wm_interval zero_only[1] = {{100u, 160u}};
            uint64_t zcnt[1] = {99u};
            wm_cursor_reset_stats(c_unc);
            CHECK(wm_range_count_many(c_unc, zero_only, 1u, 129u, 255u, zcnt) == 0);
            CHECK_EQ_U64(0u, zcnt[0]);
            CHECK_EQ_U64(1u, wm_cursor_io_reads(c_unc));
        }

        /* Boundary window matrix covering trailing-zero early exit, lcp==0, lo==hi, lo==0, hi==max, hi==UINT32_MAX. */
        uint32_t half = max_val >> 1;
        struct {
            uint32_t lo, hi;
        } wins[] = {
            {0u, max_b},
            {0u, UINT32_MAX},
            {max_b + 1u, max_b + 5u},
            {half, half > 0u ? half - 1u : 0u}, /* empty lo > hi when half > 0 */
            {max_b, 0u},
            {0u, 0u},
            {max_b, max_b},
            {0u, half > 0u ? half - 1u : 0u},   /* hi_excl == 2^(b-1) -> last_hi == 0 */
            {half, max_b},                      /* lo == 2^(b-1) -> last_lo == 0 */
            {1u, max_b > 0u ? max_b - 1u : 0u}, /* odd lo -> deep last level live */
            {half > 0u ? half - 1u : 0u, half}, /* straddles root lcp == 0 */
            {half > 1u ? half - 2u : 0u, half > 1u ? half - 1u : 0u},
            {half, half + (half > 1u ? 1u : 0u)},
            {1u, 1u <= max_b ? 1u : 0u},
            {max_b > 2u ? max_b - 2u : 0u, max_b > 1u ? max_b - 1u : 0u},
        };

        /* Build mixed touching, gapped, gap-collapsing, and zero-length intervals + contiguous partition. */
        struct wm_interval ivs[] = {
            {0u, 0u},
            {0u, 10u},
            {10u, 10u},
            {10u, 99u},
            {100u, 160u}, /* bucket 0 */
            {220u, 280u}, /* bucket 0 -> merges with [100,160) after level 0 when max_b goes to ones! */
            {447u, 449u}, /* crosses 448-bit line boundary */
            {449u, 896u}, /* touching previous! */
            {896u, n > 28673u ? 28672u : n / 2u},
            {n > 28673u ? 28672u : n / 2u, n > 28673u ? 28674u : n - 1u}, /* crosses 4 KiB chunk boundary */
            {n - 1u, n},
        };
        const size_t niv = sizeof ivs / sizeof ivs[0];
        uint64_t pts[16];
        size_t npart = 12u;
        pts[0] = 0u;
        pts[1] = 0u; /* zero-length piece inside partition */
        pts[2] = 10u;
        pts[3] = 100u;
        pts[4] = 160u;
        pts[5] = 220u;
        pts[6] = 448u;
        pts[7] = 448u; /* interior zero-length piece */
        pts[8] = 896u;
        pts[9] = n > 28673u ? 28671u : n / 2u;
        pts[10] = n > 28673u ? 28673u : n - 1u;
        pts[11] = n - 1u;
        pts[12] = n;

        for (size_t wi = 0u; wi < sizeof wins / sizeof wins[0]; wi++) {
            uint32_t lo = wins[wi].lo, hi = wins[wi].hi;
            uint64_t want_many[16], want_tot = 0u;
            for (size_t k = 0u; k < niv; k++) {
                uint64_t c = 0u;
                if (lo <= hi) {
                    for (uint64_t p = ivs[k].a; p < ivs[k].b; p++)
                        if (buckets[p] >= lo && buckets[p] <= hi)
                            c++;
                }
                want_many[k] = c;
                want_tot += c;
            }
            uint64_t got_u[16], got_c[16], tot_u = UINT64_MAX, tot_c = UINT64_MAX;
            CHECK(wm_range_count_many(c_unc, ivs, niv, lo, hi, got_u) == 0);
            CHECK(wm_range_count_many(c_cac, ivs, niv, lo, hi, got_c) == 0);
            CHECK(wm_range_count_total(c_unc, ivs, niv, lo, hi, &tot_u) == 0);
            CHECK(wm_range_count_total(c_cac, ivs, niv, lo, hi, &tot_c) == 0);
            CHECK_EQ_U64(want_tot, tot_u);
            CHECK_EQ_U64(want_tot, tot_c);
            for (size_t k = 0u; k < niv; k++) {
                CHECK_EQ_U64(want_many[k], got_u[k]);
                CHECK_EQ_U64(want_many[k], got_c[k]);
            }

            uint64_t want_p[16], want_psum = 0u;
            for (size_t k = 0u; k < npart; k++) {
                uint64_t c = 0u;
                if (lo <= hi) {
                    for (uint64_t p = pts[k]; p < pts[k + 1u]; p++)
                        if (buckets[p] >= lo && buckets[p] <= hi)
                            c++;
                }
                want_p[k] = c;
                want_psum += c;
            }
            uint64_t pu[16], pc[16], su = UINT64_MAX, sc = UINT64_MAX;
            tilefile_explain_reset();
            CHECK(wm_range_count_partition(c_unc, pts, npart, lo, hi, pu, &su) == 0);
            struct tilefile_explain ex_u, ex_c;
            tilefile_explain_get(&ex_u);
            tilefile_explain_reset();
            CHECK(wm_range_count_partition(c_cac, pts, npart, lo, hi, pc, &sc) == 0);
            tilefile_explain_get(&ex_c);
            CHECK_EQ_U64(want_psum, su);
            CHECK_EQ_U64(want_psum, sc);
            /* An end that two neighbors share is looked up once, with a cache as well as without one. */
            CHECK_EQ_U64(ex_u.ranks, ex_c.ranks);
            for (size_t k = 0u; k < npart; k++) {
                CHECK_EQ_U64(want_p[k], pu[k]);
                CHECK_EQ_U64(want_p[k], pc[k]);
            }
        }

        /* Bad-argument checks on total and partition APIs (separate fresh error checks). */
        uint64_t bad_pts[3] = {10u, 5u, 20u};
        uint64_t bad_out[2] = {0, 0};
        struct wm_interval bad_iv[2] = {{5u, 15u}, {10u, 20u}};
        uint64_t dummy = 0u;
        CHECK(wm_range_count_partition(c_unc, bad_pts, 2u, 0u, max_b, bad_out, &dummy) == -1);
        CHECK(wm_cursor_error(c_unc) == WM_E_ARG);
        struct wm_cursor *c_arg = wm_cursor_new(wm_unc);
        CHECK(c_arg != NULL);
        CHECK(wm_range_count_total(c_arg, bad_iv, 2u, 0u, max_b, &dummy) == -1);
        CHECK(wm_cursor_error(c_arg) == WM_E_ARG);
        wm_cursor_free(c_arg);

        /* Deep last-level (d = wb - 1) chunk corruption MUST be caught when lo is odd! */
        if (wb == 8u) {
            uint64_t lpl = n / WM_LINE_BITS + 1u;
            size_t last_lvl_off = (size_t)(WM_HEADER_SIZE + (uint64_t)(wb - 1u) * lpl * WM_LINE_BYTES + 12u);
            CHECK(last_lvl_off < buf_sz);
            buf[last_lvl_off] ^= 0x01u;
            /* Use uncached buffer handle so the mutated byte is read & verified fresh. */
            struct wm_index *wm_mut = NULL;
            CHECK(wm_open(-1, buf, wm_bytes, n, 0u, wm_bytes, wp.t_epoch, wp.t_step, wp.wm_bits, wm_crc, &wm_mut) ==
                  TILEFILE_OK);
            struct wm_cursor *c_mut1 = wm_cursor_new(wm_mut);
            struct wm_cursor *c_mut2 = wm_cursor_new(wm_mut);
            CHECK(c_mut1 != NULL && c_mut2 != NULL);
            uint64_t mut_sum = 0u;
            struct wm_interval all_iv[1] = {{0u, n}};
            CHECK(wm_range_count_total(c_mut1, all_iv, 1u, 1u, max_b, &mut_sum) == -1);
            CHECK(wm_cursor_error(c_mut1) == WM_E_CORRUPT);
            uint64_t mut_p[16];
            CHECK(wm_range_count_partition(c_mut2, pts, npart, 1u, max_b, mut_p, &mut_sum) == -1);
            CHECK(wm_cursor_error(c_mut2) == WM_E_CORRUPT);
            wm_cursor_free(c_mut1);
            wm_cursor_free(c_mut2);
            wm_close(wm_mut);
        }

        wm_cursor_free(c_unc);
        wm_cursor_free(c_cac);
        wm_set_cache(wm_cac, NULL, 0u);
        wm_close(wm_unc);
        wm_close(wm_cac);
        blkcache_free(cache);
        free(buf);
        fclose(out);
        free(buckets);
    }
}

/* 10,000-case random + adversarial differential fuzz of area_count_checked_time vs brute-force linear scan,
 * asserting exact equality AND wm_extracts == 0 on EVERY SINGLE CASE (TESTING §9, DESIGN §12.9). */
static void timed_bbox_10000_case_differential_fuzz_zero_extracts(void)
{
    const size_t n = 10000u; /* spans 3 FOR-64 superblocks (crosses 64-key scan callbacks mid-run!) */
    uint64_t *codes = malloc(n * sizeof *codes);
    int64_t *ts = malloc(n * sizeof *ts);
    CHECK(codes != NULL && ts != NULL);

    /* Plant 4 world corners, duplicate Morton codes, dense Beijing cluster, narrow 1-unit clusters,
     * and global scatter so every spatial & temporal edge case is densely populated. */
    uint32_t corner_xy[4][2] = {
        {0u, 0u}, {UINT32_MAX, 0u}, {0u, UINT32_MAX}, {UINT32_MAX, UINT32_MAX},
    };
    for (size_t i = 0u; i < n; i++) {
        uint32_t x, y;
        uint64_t r = check_rand();
        if (i < 16u) {
            x = corner_xy[i & 3u][0];
            y = corner_xy[i & 3u][1];
        } else if (i < 100u) {
            /* 84 identical Morton codes (> SCAN_LIMIT = 64!) force timed walk all the way to level 32! */
            x = (843u << 22) + 12345u;
            y = (388u << 22) + 67890u;
        } else if (i % 2u == 0u) {
            /* Dense cluster inside tile 10/843/388 */
            x = (843u << 22) + (uint32_t)(r & ((1u << 22) - 1u));
            y = (388u << 22) + (uint32_t)((r >> 22) & ((1u << 22) - 1u));
        } else {
            /* Global uniform scatter */
            x = (uint32_t)(r & 0xFFFFFFFFu);
            y = (uint32_t)((r >> 32) & 0xFFFFFFFFu);
        }
        codes[i] = geo_code(x, y);
        ts[i] = INT64_C(1700000000) + (int64_t)(check_rand() % 100000u);
    }

    /* Sort by (code, ts) for direct linear-scan oracle and custom pyr_thresh=4096 build. */
    struct radix_pair *pairs = malloc(n * sizeof *pairs);
    CHECK(pairs != NULL);
    for (size_t i = 0u; i < n; i++) {
        pairs[i].code = codes[i];
        pairs[i].tkey = (uint64_t)ts[i] ^ (UINT64_C(1) << 63);
    }
    qsort(pairs, n, sizeof *pairs, cmp_radix_pair);
    uint32_t *ox = malloc(n * sizeof *ox);
    uint32_t *oy = malloc(n * sizeof *oy);
    int64_t *oq = malloc(n * sizeof *oq);
    CHECK(ox != NULL && oy != NULL && oq != NULL);
    int64_t raw_tmin = INT64_MAX;
    for (size_t i = 0u; i < n; i++) {
        codes[i] = pairs[i].code;
        ts[i] = (int64_t)(pairs[i].tkey ^ (UINT64_C(1) << 63));
        if (ts[i] < raw_tmin)
            raw_tmin = ts[i];
        geo_split(codes[i], &ox[i], &oy[i]);
    }
    free(pairs);

    size_t sz = 0u;
    struct wm_params wp;
    unsigned char *buf = build_timed_gpt2_pyr_buf(codes, ts, n, 4096u, 10u, &sz, &wp);
    CHECK(buf != NULL);
    /* Independent quantized timestamps (never calls wm_bucket_of or wm_make_filter!). */
    for (size_t i = 0u; i < n; i++)
        oq[i] = raw_tmin + ((ts[i] - raw_tmin) / 10) * 10;

    struct tilefile tf;
    CHECK(tilefile_check(buf, sz, &tf) == TILEFILE_OK);
    struct blkcache *cache = blkcache_new(16u);
    CHECK(cache != NULL);
    tilefile_set_cache(&tf, cache);

    int64_t tmin = wm_time_min(&wp), tmax = wm_time_max(&wp);
    uint64_t tspan = (uint64_t)(tmax - tmin);

    /* Explicit adversarial edge cases first, then random boxes × windows to reach 10,000 cases. */
    const struct area_box edge_boxes[] = {
        {.x0 = 0u, .y0 = 0u, .x1 = UINT32_MAX, .y1 = UINT32_MAX},
        {.x0 = 0u, .y0 = 0u, .x1 = 0u, .y1 = 0u},
        {.x0 = UINT32_MAX, .y0 = UINT32_MAX, .x1 = UINT32_MAX, .y1 = UINT32_MAX},
        {.x0 = 0u, .y0 = UINT32_MAX, .x1 = 0u, .y1 = UINT32_MAX},
        {.x0 = UINT32_MAX, .y0 = 0u, .x1 = UINT32_MAX, .y1 = 0u},
        {.x0 = (843u << 22) + 12345u, .y0 = (388u << 22) + 67890u, .x1 = (843u << 22) + 12345u, .y1 = (388u << 22) + 67890u},
        {.x0 = 843u << 22, .y0 = 388u << 22, .x1 = (844u << 22) - 1u, .y1 = (389u << 22) - 1u},
        {.x0 = (843u << 22) + 1u, .y0 = (388u << 22) + 1u, .x1 = (844u << 22) - 2u, .y1 = (389u << 22) - 2u},
        {.x0 = 0u, .y0 = 0u, .x1 = UINT32_MAX, .y1 = 0u},
        {.x0 = 0u, .y0 = 0u, .x1 = 0u, .y1 = UINT32_MAX},
        {.x0 = UINT32_MAX - 10u, .y0 = 0u, .x1 = UINT32_MAX, .y1 = UINT32_MAX},
        {.x0 = 0u, .y0 = UINT32_MAX - 10u, .x1 = UINT32_MAX, .y1 = UINT32_MAX},
    };
    const size_t n_edge = sizeof edge_boxes / sizeof edge_boxes[0];

    const size_t total_cases = 10000u;
    for (size_t tc = 0u; tc < total_cases; tc++) {
        struct area_box box;
        memset(&box, 0, sizeof box);
        if (tc < n_edge * 8u) {
            box = edge_boxes[tc % n_edge];
        } else if ((tc & 3u) == 0u) {
            /* Random sub-box inside dense Beijing cluster */
            uint32_t a = (uint32_t)(check_rand() & ((1u << 22) - 1u));
            uint32_t b = (uint32_t)(check_rand() & ((1u << 22) - 1u));
            uint32_t c = (uint32_t)(check_rand() & ((1u << 22) - 1u));
            uint32_t d = (uint32_t)(check_rand() & ((1u << 22) - 1u));
            box.x0 = (843u << 22) + (a < b ? a : b);
            box.x1 = (843u << 22) + (a < b ? b : a);
            box.y0 = (388u << 22) + (c < d ? c : d);
            box.y1 = (388u << 22) + (c < d ? d : c);
        } else if ((tc & 3u) == 1u) {
            /* Narrow / 1-unit degenerate box anchored on an actual point */
            size_t pi = (size_t)(check_rand() % n);
            uint32_t pad_x = (uint32_t)(check_rand() & 3u);
            uint32_t pad_y = (uint32_t)(check_rand() & 3u);
            box.x0 = ox[pi] > pad_x ? ox[pi] - pad_x : 0u;
            box.x1 = UINT32_MAX - ox[pi] > pad_x ? ox[pi] + pad_x : UINT32_MAX;
            box.y0 = oy[pi] > pad_y ? oy[pi] - pad_y : 0u;
            box.y1 = UINT32_MAX - oy[pi] > pad_y ? oy[pi] + pad_y : UINT32_MAX;
        } else {
            /* Full 32-bit random box */
            uint32_t a = (uint32_t)check_rand();
            uint32_t b = (uint32_t)check_rand();
            uint32_t c = (uint32_t)check_rand();
            uint32_t d = (uint32_t)check_rand();
            box.x0 = a < b ? a : b;
            box.x1 = a < b ? b : a;
            box.y0 = c < d ? c : d;
            box.y1 = c < d ? d : c;
        }

        int64_t t0, t1;
        unsigned wmode = (unsigned)(tc % 10u);
        if (wmode == 0u) {
            t0 = tmin;
            t1 = tmax; /* full span */
        } else if (wmode == 1u) {
            int64_t pt = tmin + (int64_t)((check_rand() % (wp.max_bucket + 1u)) * wp.t_step);
            t0 = pt;
            t1 = pt; /* lo == hi single bucket */
        } else if (wmode == 2u) {
            t0 = tmin + 1;
            t1 = tmin + (int64_t)wp.t_step - 1; /* empty sub-step */
        } else if (wmode == 3u) {
            t0 = tmin - 500;
            t1 = tmin - 1; /* empty before */
        } else if (wmode == 4u) {
            t0 = tmax + 1;
            t1 = tmax + 500; /* empty after */
        } else {
            uint64_t r1 = check_rand() % (tspan + 1u);
            uint64_t r2 = check_rand() % (tspan + 1u);
            t0 = tmin + (int64_t)(r1 < r2 ? r1 : r2);
            t1 = tmin + (int64_t)(r1 < r2 ? r2 : r1);
        }

        /* Independent quantized-interval oracle (zero calls to wm_make_filter / wm_bucket_of). */
        uint64_t want = 0u;
        for (size_t i = 0u; i < n; i++) {
            if (ox[i] >= box.x0 && ox[i] <= box.x1 && oy[i] >= box.y0 && oy[i] <= box.y1 &&
                oq[i] >= t0 && oq[i] <= t1)
                want++;
        }

        /* Exercise BOTH cached and uncached on adversarial edge boxes (tc < n_edge*8) and tail cases! */
        int use_uncached = (tc >= 9900u) || (tc < n_edge * 8u && (tc & 1u) != 0u);
        tilefile_set_cache(&tf, use_uncached ? NULL : cache);

        tilefile_explain_reset();
        uint64_t got = UINT64_MAX;
        CHECK(area_count_checked_time(&tf, &box, t0, t1, &got, NULL) == 0);
        struct tilefile_explain ex;
        tilefile_explain_get(&ex);
        CHECK_EQ_U64(want, got);
        CHECK_EQ_U64(0u, ex.wm_extracts);
    }

    tilefile_set_cache(&tf, NULL);
    tilefile_close(&tf);
    blkcache_free(cache);
    free(buf);
    free(oq);
    free(oy);
    free(ox);
    free(ts);
    free(codes);

    /* Explicit mid-walk batch-flush test (18,000 disjoint alternating in/out runs > TIME_COUNT_BATCH_CAP=16384):
     * places 36,000 points as 18,000 pairs {(i<<8, y=1) [inside], (i<<8, y=2) [outside]} so every pair
     * shares top Morton bits and alternates strictly inside/outside in sorted Morton order -> forces
     * exactly 18,000 disjoint runs, pool growth 4096 -> 16384, a mid-walk flush, and final tail flush! */
    {
        const size_t fn = 36000u;
        uint64_t *fc = malloc(fn * sizeof *fc);
        int64_t *ft = malloc(fn * sizeof *ft);
        CHECK(fc != NULL && ft != NULL);
        for (size_t i = 0u; i < fn; i++) {
            uint32_t pair = (uint32_t)(i >> 1);
            uint32_t x = pair << 8;
            uint32_t y = (i & 1u) == 0u ? 1u : 2u;
            fc[i] = geo_code(x, y);
            ft[i] = INT64_C(1700000000) + (int64_t)((i % 100u) * 10u);
        }
        struct radix_pair *fp = malloc(fn * sizeof *fp);
        CHECK(fp != NULL);
        for (size_t i = 0u; i < fn; i++) {
            fp[i].code = fc[i];
            fp[i].tkey = (uint64_t)ft[i] ^ (UINT64_C(1) << 63);
        }
        qsort(fp, fn, sizeof *fp, cmp_radix_pair);
        for (size_t i = 0u; i < fn; i++) {
            fc[i] = fp[i].code;
            ft[i] = (int64_t)(fp[i].tkey ^ (UINT64_C(1) << 63));
        }
        free(fp);

        size_t fsz = 0u;
        unsigned char *fbuf = build_timed_gpt2_pyr_buf(fc, ft, fn, 4096u, 10u, &fsz, NULL);
        CHECK(fbuf != NULL);
        struct tilefile ftf;
        CHECK(tilefile_check(fbuf, fsz, &ftf) == TILEFILE_OK);
        struct area_box fbox = {.x0 = 0u, .y0 = 0u, .x1 = UINT32_MAX, .y1 = 1u};
        int64_t ft0 = INT64_C(1700000200), ft1 = INT64_C(1700000700);
        uint64_t fwant = 0u;
        for (size_t i = 0u; i < fn; i++) {
            uint32_t wx, wy;
            geo_split(fc[i], &wx, &wy);
            if (wy <= 1u && ft[i] >= ft0 && ft[i] <= ft1)
                fwant++;
        }
        tilefile_explain_reset();
        uint64_t fgot = UINT64_MAX;
        CHECK(area_count_checked_time(&ftf, &fbox, ft0, ft1, &fgot, NULL) == 0);
        struct tilefile_explain fex;
        tilefile_explain_get(&fex);
        CHECK_EQ_U64(fwant, fgot);
        CHECK_EQ_U64(0u, fex.wm_extracts);
        CHECK(fex.intervals > 16384u); /* proves pool growth & mid-walk batch flush actually occurred! */
        tilefile_close(&ftf);
        free(fbuf);
        free(ft);
        free(fc);
    }
}

/* Exercises the Step 26 pyramid-prefix-sum timed tile solver across all fast & adaptive paths
 * (all-match, ne==1, direct 1x1 partition, ultra-sparse 4x4->1x1, sparse tile + next_sb), including
 * non-zero tile_lo (z>=1), PLUS forged-CRC structural corruption proofs:
 *   1. Sum-preserving 5+5 -> 6+4 pixel redistribution rejected BOTH cold AND after untimed cache warm!
 *   2. Pyramid/superblock point-count mismatch rejected even on empty-window timed queries!
 *   3. Sparse timed tile successor superblock corruption rejected! */
static void timed_pyramid_solver_adaptive_and_cut_corruption_rejected(void)
{
    /* Build 25,000 points with pyr_thresh = 4096:
     *   - 2,000 points strictly BEFORE tile 10/843/388 (ensures tile_lo > 0!)
     *   - 12,000 points INSIDE tile 10/843/388 with:
     *       * pixel Morton cell 0 = 5 points, cell 1 = 5 points (enables exact 5+5 -> 6+4 forgery!)
     *       * remaining 11,990 points spread across > 600 distinct pixels (> 256, > 150 4x4 blocks!)
     *         so BOTH direct 1x1 (tile_total >= 2*nb4) AND ultra-sparse 4x4->1x1 (tile_total < 2*nb4) fire!
     *   - 5,000 points concentrated in ONE single pixel of tile 10/844/388 (dense ne==1 fast path!)
     *   - 2,000 points in sparse tile 10/845/388 (< pyr_thresh = 4096)
     *   - 4,000 points strictly AFTER tile 10/845/388 (provides a successor superblock next_sb!) */
    const size_t n = 25000u;
    uint64_t *codes = malloc(n * sizeof *codes);
    int64_t *ts = malloc(n * sizeof *ts);
    CHECK(codes != NULL && ts != NULL);

    size_t k = 0u;
    /* 1. 2,000 points before 10/843/388 (in tile 10/100/100) */
    for (size_t i = 0u; i < 2000u; i++, k++) {
        uint32_t x = (100u << 22) + (uint32_t)(i * 131u & ((1u << 22) - 1u));
        uint32_t y = (100u << 22) + (uint32_t)(i * 257u & ((1u << 22) - 1u));
        codes[k] = geo_code(x, y);
        ts[k] = INT64_C(1700000000) + (int64_t)(i % 500u);
    }
    /* 2. 12,000 points in dense tile 10/843/388 */
    uint64_t base_843 = geo_code(843u << 22, 388u << 22);
    /* Morton cell 0 (5 pts) and Morton cell 1 (5 pts) */
    for (size_t i = 0u; i < 5u; i++, k++) {
        codes[k] = base_843 + ((uint64_t)0u << 28) + i * 10u;
        ts[k] = INT64_C(1700000000) + (int64_t)(100u + i);
    }
    for (size_t i = 0u; i < 5u; i++, k++) {
        codes[k] = base_843 + ((uint64_t)1u << 28) + i * 10u;
        ts[k] = INT64_C(1700000000) + (int64_t)(200u + i);
    }
    /* Remaining 11,990 points inside tile 10/843/388 covering ALL adaptive 4x4 -> 1x1 branches:
     *   - Block 1 (cells 16, 17, 18 -> 3 pixels, 6 pts total): ALL 6 match rare window [450, 459]
     *     (proves multi-pixel full-match block shortcut cnt4 == raw4!).
     *   - Blocks 2..5 (cells 32+3*b+{0,1,2} -> 3 pixels per block, 12 pts each): 4 pts in rare
     *     window [450, 459] and 8 pts outside (proves multi-pixel MIXED block -> Stage 2
     *     wm_range_count_many + k-index bookkeeping + per-block child sum check!).
     *   - Remaining 11,936 points across 900+ distinct 4x4 blocks (cell = 256 + (i%900)*37) with
     *     20 rare points in single-pixel blocks (proves e-s == 1 shortcut!) and nb4 >= 500 so
     *     tile_total (~42) < 2*nb4 forces the 4x4 -> 1x1 path while dense window forces Direct 1x1! */
    for (size_t i = 0u; i < 6u; i++, k++) {
        uint16_t cell = (uint16_t)(16u + (i % 3u)); /* 4x4 block 1: 3 pixels, 100% rare match */
        codes[k] = base_843 + ((uint64_t)cell << 28) + (uint64_t)(i * 11u);
        ts[k] = INT64_C(1700000000) + (int64_t)(450u + (i % 10u));
    }
    for (size_t b = 0u; b < 4u; b++) {
        for (size_t j = 0u; j < 12u; j++, k++) {
            uint16_t cell = (uint16_t)((2u + b) * 16u + (j % 3u)); /* 3 pixels per block, mixed match */
            codes[k] = base_843 + ((uint64_t)cell << 28) + (uint64_t)(j * 13u);
            ts[k] = INT64_C(1700000000) + (int64_t)(j < 4u ? (450u + (j % 10u)) : (j * 20u));
        }
    }
    for (size_t i = 0u; i < 11936u; i++, k++) {
        uint16_t cell = (uint16_t)(256u + (i % 900u) * 37u);
        codes[k] = base_843 + ((uint64_t)cell << 28) + (uint64_t)(i & 0xFFFFu);
        if (i < 20u) {
            ts[k] = INT64_C(1700000000) + (int64_t)(450u + (i % 10u));
        } else {
            ts[k] = INT64_C(1700000000) + (int64_t)(i % 400u);
        }
    }
    /* 3. 5,000 points in ONE pixel of dense tile 10/844/388 (ne == 1 fast path) */
    uint64_t base_844 = geo_code(844u << 22, 388u << 22);
    for (size_t i = 0u; i < 5000u; i++, k++) {
        codes[k] = base_844 + ((uint64_t)42u << 28) + (uint64_t)i;
        ts[k] = INT64_C(1700000000) + (int64_t)(i % 500u);
    }
    /* 4. 2,000 points in sparse tile 10/845/388 (< pyr_thresh) */
    uint64_t base_845 = geo_code(845u << 22, 388u << 22);
    for (size_t i = 0u; i < 2000u; i++, k++) {
        uint16_t cell = (uint16_t)((i * 19u) & 0xFFFFu);
        codes[k] = base_845 + ((uint64_t)cell << 28) + (uint64_t)i;
        ts[k] = INT64_C(1700000000) + (int64_t)(i % 500u);
    }
    /* 5. 4,000 points after 10/845/388 (tile 10/950/950 -> guarantees next_sb AND extends dataset tmax to
     *    +600 so [tmin, tmin+499] is a truly ACTIVE WM filter matching 100% of 10/843/388!). */
    uint64_t base_950 = geo_code(950u << 22, 950u << 22);
    for (size_t i = 0u; i < 4000u; i++, k++) {
        codes[k] = base_950 + ((uint64_t)(i & 0xFFu) << 28) + (uint64_t)i;
        ts[k] = INT64_C(1700000000) + (int64_t)(i == 0u ? 600u : (i % 500u));
    }
    CHECK_EQ_U64(n, k);

    struct radix_pair *pairs = malloc(n * sizeof *pairs);
    CHECK(pairs != NULL);
    for (size_t i = 0u; i < n; i++) {
        pairs[i].code = codes[i];
        pairs[i].tkey = (uint64_t)ts[i] ^ (UINT64_C(1) << 63);
    }
    qsort(pairs, n, sizeof *pairs, cmp_radix_pair);
    for (size_t i = 0u; i < n; i++) {
        codes[i] = pairs[i].code;
        ts[i] = (int64_t)(pairs[i].tkey ^ (UINT64_C(1) << 63));
    }
    free(pairs);

    size_t sz = 0u;
    struct wm_params wp;
    unsigned char *buf = build_timed_gpt2_pyr_buf(codes, ts, n, 4096u, 1u, &sz, &wp);
    CHECK(buf != NULL);

    struct tilefile tf;
    CHECK(tilefile_check(buf, sz, &tf) == TILEFILE_OK);
    struct blkcache *cache = blkcache_new(16u);
    CHECK(cache != NULL);
    tilefile_set_cache(&tf, cache);

    uint64_t *got_px = malloc(RENDER_PIXELS * sizeof *got_px);
    uint64_t *want_px = malloc(RENDER_PIXELS * sizeof *want_px);
    CHECK(got_px != NULL && want_px != NULL);

    struct {
        unsigned z;
        uint32_t x, y;
    } test_tiles[] = {
        {0u, 0u, 0u},      /* dense, tile_lo == 0 */
        {10u, 843u, 388u}, /* dense, tile_lo > 0, > 256 pixels & > 200 4x4 blocks */
        {10u, 844u, 388u}, /* dense, ne == 1 fast path */
        {10u, 845u, 388u}, /* sparse (< pyr_thresh), has next_sb */
    };
    int64_t tmin = wm_time_min(&wp), tmax = wm_time_max(&wp);
    struct {
        int64_t t0, t1;
    } test_wins[] = {
        {tmin - 10, tmin - 1},       /* empty */
        {tmin, tmax},                /* all-match bypass */
        {tmin, tmin + 499},          /* all-match inside active WM filter */
        {tmin + 100, tmin + 350},    /* dense -> Direct 1x1 partition (tile_total >= 2*nb4) */
        {tmin + 450, tmin + 459},    /* ultra-sparse -> 4x4 -> 1x1 (tile_total == 42 < 2*nb4) */
        {tmin + 450, tmin + 450},    /* single rare bucket (5 pts) */
    };

    for (size_t ti = 0u; ti < sizeof test_tiles / sizeof test_tiles[0]; ti++) {
        unsigned z = test_tiles[ti].z;
        uint32_t tx = test_tiles[ti].x, ty = test_tiles[ti].y;
        uint64_t low = z == 0u ? 0u : geo_code((uint32_t)((uint64_t)tx << (32u - z)),
                                               (uint32_t)((uint64_t)ty << (32u - z)));
        uint64_t high = z == 0u ? UINT64_MAX : (low | (UINT64_MAX >> (2u * z)));
        unsigned shift = 24u - z;
        for (size_t wi = 0u; wi < sizeof test_wins / sizeof test_wins[0]; wi++) {
            int64_t t0 = test_wins[wi].t0, t1 = test_wins[wi].t1;
            struct wm_time_filter flt;
            CHECK(wm_make_filter(&wp, t0, t1, &flt) == 0);
            memset(want_px, 0, RENDER_PIXELS * sizeof *want_px);
            uint64_t want_tot = 0u;
            for (size_t i = 0u; i < n; i++) {
                if (codes[i] < low || codes[i] > high)
                    continue;
                uint16_t b = wm_bucket_of(&wp, ts[i]);
                if (!flt.empty && b >= flt.lo && b <= flt.hi) {
                    uint32_t wx, wy;
                    geo_split(codes[i], &wx, &wy);
                    want_px[(((wy >> shift) & 0xFFu) << 8) | ((wx >> shift) & 0xFFu)]++;
                    want_tot++;
                }
            }
            uint64_t got_tot = UINT64_MAX;
            CHECK(render_count_checked_time(&tf, z, tx, ty, t0, t1, got_px, &got_tot) == RENDER_OK);
            CHECK_EQ_U64(want_tot, got_tot);
            CHECK(memcmp(want_px, got_px, RENDER_PIXELS * sizeof *got_px) == 0);
        }
    }

    tilefile_set_cache(&tf, NULL);
    tilefile_close(&tf);
    blkcache_free(cache);

    /* Adversarial Corruption 1 (Codex Blocker #1): Forge sum-preserving 5+5 -> 6+4 pixel redistribution
     * in dense tile 10/843/388 with valid blob CRC-32, pidx CRC-32, and header CRC-32!
     * MUST be rejected BOTH cold AND after untimed render has already warmed blkcache & pidx_verified! */
    {
        unsigned char *forged = malloc(sz);
        CHECK(forged != NULL);
        memcpy(forged, buf, sz);
        uint64_t pidx_count = load_le64(forged + 288);
        uint64_t pidx_off = load_le64(forged + 320);
        uint64_t key_843 = ((uint64_t)10u << 48) | (base_843 >> 44);
        int found_843 = 0;
        for (uint64_t pi = 0u; pi < pidx_count; pi++) {
            unsigned char *ent = forged + pidx_off + pi * GPT2_PENTRY_WIRE_SIZE;
            if (load_le64(ent + 0) == key_843) {
                uint64_t foff = load_le64(ent + 8);
                uint32_t clen = load_le32(ent + 24);
                CHECK(clen >= 2u);
                /* First two bytes of blob encode cell 0 (val=5 -> 10) and cell 1 (val=5 -> 10). */
                CHECK_EQ_U64(10u, forged[foff + 0]);
                CHECK_EQ_U64(10u, forged[foff + 1]);
                forged[foff + 0] = 12u; /* 6 << 1 */
                forged[foff + 1] = 8u;  /* 4 << 1 (sum unchanged: 6 + 4 == 5 + 5!) */
                store_le32(ent + 28, crc32_all(forged + foff, clen));
                found_843 = 1;
                break;
            }
        }
        CHECK(found_843 == 1);
        store_le32(forged + 340, crc32_all(forged + pidx_off, (size_t)(pidx_count * GPT2_PENTRY_WIRE_SIZE)));
        recompute_gpt2_header_crc(forged);

        /* 1a. Cold timed render MUST fail with RENDER_DATA_ERROR on BOTH narrow AND full-span windows. */
        struct tilefile tf_cold;
        CHECK(tilefile_check(forged, sz, &tf_cold) == TILEFILE_OK);
        uint64_t pts_out = 0u;
        CHECK(render_count_checked_time(&tf_cold, 10u, 843u, 388u, tmin + 100, tmin + 350, got_px, &pts_out) ==
              RENDER_DATA_ERROR);
        CHECK(render_count_checked_time(&tf_cold, 10u, 843u, 388u, tmin, tmax, got_px, &pts_out) ==
              RENDER_DATA_ERROR);
        tilefile_close(&tf_cold);

        /* 1b. Untimed render warms blkcache + pidx_verified first; subsequent timed render (both full-span
         *     and narrow window) MUST STILL fail with RENDER_DATA_ERROR! */
        struct tilefile tf_warm;
        CHECK(tilefile_check(forged, sz, &tf_warm) == TILEFILE_OK);
        struct blkcache *wcache = blkcache_new(16u);
        CHECK(wcache != NULL);
        tilefile_set_cache(&tf_warm, wcache);
        CHECK(render_count_checked(&tf_warm, 10u, 843u, 388u, got_px, &pts_out) == RENDER_OK);
        CHECK(render_count_checked_time(&tf_warm, 10u, 843u, 388u, tmin, tmax, got_px, &pts_out) ==
              RENDER_DATA_ERROR);
        CHECK(render_count_checked_time(&tf_warm, 10u, 843u, 388u, tmin + 100, tmin + 350, got_px, &pts_out) ==
              RENDER_DATA_ERROR);
        tilefile_set_cache(&tf_warm, NULL);
        tilefile_close(&tf_warm);
        blkcache_free(wcache);
        free(forged);
    }

    /* Adversarial Corruption 2 (Codex Blocker #2): Corrupt a superblock overlapping dense tile 10/843/388
     * OR sparse tile 10/845/388's successor superblock and verify timed render rejects it BEFORE any
     * empty-window shortcut returns 0 points! */
    {
        unsigned char *bad_sb = malloc(sz);
        CHECK(bad_sb != NULL);
        memcpy(bad_sb, buf, sz);
        /* Flip a byte inside the first superblock overlapping 10/843/388 (tile_lo = 2000 -> SB 0). */
        bad_sb[GPT2_HEADER_SIZE + 16u] ^= 0xFFu;
        struct tilefile tf_bad;
        CHECK(tilefile_check(bad_sb, sz, &tf_bad) == TILEFILE_OK);
        uint64_t pts_out = 0u;
        /* Even on an EMPTY-RESULT window [tmin + 495, tmin + 499] (0 points in 10/843/388!), spatial
         * lower_bound / verification runs BEFORE tile_total == 0 return and catches the corrupt SB! */
        CHECK(render_count_checked_time(&tf_bad, 10u, 843u, 388u, tmin + 495, tmin + 499, got_px, &pts_out) ==
              RENDER_DATA_ERROR);
        tilefile_close(&tf_bad);
        free(bad_sb);

        /* 2b. Forged pe->tile_points (11999 instead of 12000, valid pidx/header CRCs) MUST fail on an
         *     empty-result timed window BEFORE tile_total == 0 can return an empty tile! */
        unsigned char *bad_pt = malloc(sz);
        CHECK(bad_pt != NULL);
        memcpy(bad_pt, buf, sz);
        uint64_t pidx_count = load_le64(bad_pt + 288);
        uint64_t pidx_off = load_le64(bad_pt + 320);
        uint64_t key_843 = ((uint64_t)10u << 48) | (base_843 >> 44);
        int patched_pt = 0;
        for (uint64_t pi = 0u; pi < pidx_count; pi++) {
            unsigned char *ent = bad_pt + pidx_off + pi * GPT2_PENTRY_WIRE_SIZE;
            if (load_le64(ent + 0) == key_843) {
                store_le64(ent + 16, load_le64(ent + 16) - 1u);
                patched_pt = 1;
                break;
            }
        }
        CHECK(patched_pt == 1);
        store_le32(bad_pt + 340, crc32_all(bad_pt + pidx_off, (size_t)(pidx_count * GPT2_PENTRY_WIRE_SIZE)));
        recompute_gpt2_header_crc(bad_pt);
        struct tilefile tf_pt;
        CHECK(tilefile_check(bad_pt, sz, &tf_pt) == TILEFILE_OK);
        CHECK(render_count_checked_time(&tf_pt, 10u, 843u, 388u, tmin + 495, tmin + 499, got_px, &pts_out) ==
              RENDER_DATA_ERROR);
        tilefile_close(&tf_pt);
        free(bad_pt);
    }

    /* Adversarial Corruption 3: Corrupt successor superblock (next_sb = 6) of sparse tile 10/845/388
     * (points [19000, 21000) end in SB 5, next_sb = 20999 / 4096 + 1 = 6) and verify rejection! */
    {
        unsigned char *bad_next = malloc(sz);
        CHECK(bad_next != NULL);
        memcpy(bad_next, buf, sz);
        uint64_t dir_off = load_le64(bad_next + 312);
        uint64_t block_count = load_le64(bad_next + 280);
        uint64_t next_sb = 20999u / FOR64_SUPER + 1u;
        CHECK(next_sb < block_count);
        /* block_offs[] starts after first_keys[block_count] (8 * block_count bytes) at dir_off. */
        uint64_t sb6_off = load_le64(bad_next + dir_off + block_count * 8u + next_sb * 8u);
        CHECK(sb6_off + 8u < dir_off);
        bad_next[sb6_off + 4u] ^= 0xFFu;
        struct tilefile tf_next;
        CHECK(tilefile_check(bad_next, sz, &tf_next) == TILEFILE_OK);
        uint64_t pts_out = 0u;
        CHECK(render_count_checked_time(&tf_next, 10u, 845u, 388u, tmin + 100, tmin + 350, got_px, &pts_out) ==
              RENDER_DATA_ERROR);
        tilefile_close(&tf_next);
        free(bad_next);
    }

    free(got_px);
    free(want_px);
    free(buf);
    free(ts);
    free(codes);
}

/* Brute-force histogram oracle for wm_histogram_window over iv[0..k) and all top-`depth` MSB prefixes. */
static void brute_wm_histogram(const uint16_t *buckets, const struct wm_interval *iv, size_t k, uint32_t wm_bits,
                               uint32_t depth, uint64_t *want)
{
    size_t nbins = (size_t)1u << depth;
    memset(want, 0, nbins * sizeof *want);
    uint32_t shift = wm_bits - depth;
    for (size_t i = 0u; i < k; i++) {
        for (uint64_t p = iv[i].a; p < iv[i].b; p++)
            want[(size_t)(buckets[p] >> shift)]++;
    }
}

/* Builds a standalone in-memory WM section from buckets[0..n) and opens it with wm_open(). */
static unsigned char *build_raw_wm_index(const uint16_t *buckets, uint64_t n, uint32_t wm_bits, uint32_t max_bucket,
                                         int64_t t_epoch, uint32_t t_step, struct wm_index **wm_out,
                                         size_t *sec_len_out)
{
    FILE *spool = tmpfile(), *out = tmpfile();
    if (spool == NULL || out == NULL) {
        if (spool != NULL)
            fclose(spool);
        if (out != NULL)
            fclose(out);
        return NULL;
    }
    unsigned char b2[2];
    for (uint64_t i = 0u; i < n; i++) {
        store_le16(b2, buckets[i]);
        if (fwrite(b2, 1, 2, spool) != 2) {
            fclose(spool);
            fclose(out);
            return NULL;
        }
    }
    struct wm_params wp = {0};
    wp.t_min = t_epoch;
    wp.t_max = (int64_t)((uint64_t)t_epoch + (uint64_t)max_bucket * (uint64_t)t_step);
    wp.t_epoch = t_epoch;
    wp.t_step = t_step;
    wp.wm_bits = wm_bits;
    wp.max_bucket = max_bucket;
    struct wm_tmp_factory tf = {open_tmp_cb, NULL};
    uint64_t wm_bytes = 0u;
    uint32_t wm_crc = 0u;
    if (wm_write_section(out, spool, n, &wp, &tf, 64u << 20, NULL, &wm_bytes, &wm_crc) != BUILD_OK) {
        fclose(spool);
        fclose(out);
        return NULL;
    }
    fclose(spool);
    size_t sz = 0u;
    unsigned char *sec = slurp_file(out, &sz);
    fclose(out);
    if (sec == NULL || sz != (size_t)wm_bytes) {
        free(sec);
        return NULL;
    }
    if (wm_open(-1, sec, sz, n, 0u, wm_bytes, t_epoch, t_step, wm_bits, wm_crc, wm_out) != TILEFILE_OK) {
        free(sec);
        return NULL;
    }
    if (sec_len_out != NULL)
        *sec_len_out = sz;
    return sec;
}

static int by_u16(const void *a, const void *b)
{
    return (int)*(const uint16_t *)a - (int)*(const uint16_t *)b;
}

/* The points of random intervals in the order of time, against sorting them. */
static void wm_order_many_matches_sorting(void)
{
    enum { SMALL = 6000, LARGE = 600000, ASK = 4000, PIECES = 60000 };
    static uint16_t b[LARGE], sorted[LARGE];
    static struct wm_order ask[ASK];
    static struct wm_interval iv[PIECES];
    unsigned one_walk = 0u, several_walks = 0u, read = 0u, empty = 0u;
    for (unsigned round = 0u; round < 166u; round++) {
        const int large = round >= 160u, short_ones = round % 2u == 0u; /* large: more points than one walk has room for */
        const size_t N = large ? LARGE : SMALL, most = large ? PIECES : 300u;
        const uint32_t bits = large ? 16u - round % 3u : 1u + round % 16u, all = UINT32_C(1) << bits;
        const uint32_t lo = round == 162u ? 0u : (uint32_t)(check_rand() % all), span = 1u + (uint32_t)(check_rand() % (all - lo)); /* 162: many points at the first time */
        const uint32_t kinds = round % 3u == 0u ? 1u + (uint32_t)(check_rand() % 5u) : span; /* few times, or all of them */
        for (size_t i = 0u; i < N; i++)
            b[i] = (uint16_t)(lo + check_rand() % kinds * (span / kinds));
        b[N - 1] = (uint16_t)(all - 1u); /* so that the index needs all its bits */
        struct wm_index *wm = NULL;
        unsigned char *sec = build_raw_wm_index(b, N, bits, all - 1u, 0, 60u, &wm, NULL);
        CHECK(sec != NULL && wm != NULL);
        struct wm_cursor *c = wm_cursor_new(wm);
        CHECK(c != NULL);
        size_t k = 0u, n = 0u;
        const uint64_t gap = large ? 6u : 1u + round % 40u, longest = large ? (short_ones ? 8u : 400u) : round % 7u == 0u ? 2000u : 30u;
        for (uint64_t at = 0u; k < most && at < N; k++) {
            uint64_t a = at + check_rand() % gap, e = a + check_rand() % longest;
            if (large && short_ones && k == 100u)
                e = a + WM_EXTRACT_LIMIT + 5000u; /* one that isn't read at once */
            iv[k] = (struct wm_interval){a < N ? a : N, e < N ? e : N};
            at = iv[k].b;
            for (uint64_t p = iv[k].a; p < iv[k].b; p++)
                sorted[n++] = b[p];
        }
        qsort(sorted, n, sizeof sorted[0], by_u16);
        CHECK(round != 162u || sorted[n / 6u] == 0u);

        const size_t m = large && !short_ones ? 100u : large || round % 4u == 0u ? ASK : 1u + check_rand() % 40u;
        one_walk += n <= 65536u && m * k > 65536u;
        several_walks += n > 65536u && m * k > 65536u && n / k >= m / 8u;
        struct wm_work_budget left = {.wm_positions_left = UINT64_MAX, .payload_bytes_left = UINT64_MAX};
        wm_cursor_set_budget(c, &left);
        for (size_t i = 0u; i < m; i++) /* ascending, with repetitions: which point, or which bucket up to 2^bits */
            ask[i] = (struct wm_order){.rank = i * n / m, .bucket = 77u};
        CHECK(n > 0u && wm_order_many(c, iv, k, ask, m, 1) == 0);
        const int each = UINT64_MAX - left.wm_positions_left == (uint64_t)n * bits; /* that is what looking at every point costs */
        CHECK(!large || each == short_ones);
        read += large && each;
        for (size_t i = 0u; i < m; i++)
            CHECK(ask[i].bucket == sorted[ask[i].rank]);
        for (size_t i = 0u; i < m; i++)
            ask[i] = (struct wm_order){.rank = 77u, .bucket = (uint32_t)((uint64_t)i * all / (m > 1u ? m - 1u : 1u))};
        left.wm_positions_left = UINT64_MAX;
        CHECK(wm_order_many(c, iv, k, ask, m, 0) == 0);
        CHECK(UINT64_MAX - left.wm_positions_left <= 2u * (uint64_t)n * bits); /* two for a point at each level, or fewer */
        size_t below = 0u;
        for (size_t i = 0u; i < m; i++) {
            while (below < n && sorted[below] < ask[i].bucket)
                below++;
            CHECK_EQ_U64(ask[i].rank, below);
        }

        /* Without a point every rank is 0 and there is no bucket to ask for; wrong questions are refused. */
        ask[0] = (struct wm_order){.rank = 5u, .bucket = all};
        CHECK(wm_order_many(c, iv, 0u, ask, 1u, 0) == 0 && ask[0].rank == 0u);
        empty++;
        ask[0].rank = 0u;
        CHECK(wm_order_many(c, iv, 0u, ask, 1u, 1) == -1 && wm_cursor_error(c) == WM_E_ARG);
        ask[0].rank = n;
        CHECK(wm_order_many(c, iv, k, ask, 1u, 1) == -1 && wm_cursor_error(c) == WM_E_ARG);
        ask[0].bucket = all + 1u;
        CHECK(wm_order_many(c, iv, k, ask, 1u, 0) == -1 && wm_cursor_error(c) == WM_E_ARG);
        ask[0] = (struct wm_order){.rank = 1u, .bucket = 1u};
        ask[1] = (struct wm_order){.rank = 0u, .bucket = 0u};
        CHECK(wm_order_many(c, iv, k, ask, 2u, 0) == -1 && wm_order_many(c, iv, k, ask, 2u, 1) == -1);
        wm_cursor_free(c);
        wm_close(wm);
        free(sec);
    }
    CHECK(one_walk > 10u && several_walks == 3u && read == 3u && empty == 166u); /* or the test shows nothing */
}

/* 1 if what wm_extract_many() gave for a point in bucket `b` is right. */
static int extracted_right(uint16_t got, uint16_t b, uint32_t lo, uint32_t hi, int exact)
{
    const int inside = b >= lo && b <= hi;
    return inside == (got >= lo && got <= hi) && (!inside || !exact || got == b);
}

/* The buckets of many intervals at once, all of them or a window of time, against the points one by one: without a cache, with
 * a cold one, a warm one and one that is too small. */
static void wm_extract_many_matches_the_points(void)
{
    enum { N = 130000, IV = 5000 }; /* a chunk has 28,672 points: five of them in every level */
    static uint16_t b[N], got[N];
    static struct wm_interval iv[IV];
    unsigned merged = 0u, empty = 0u, over_chunks = 0u, half = 0u;
    for (unsigned round = 0u; round < 64u; round++) {
        const uint32_t bits = 1u + round % 16u, all = UINT32_C(1) << bits, most = all - 1u - (uint32_t)(check_rand() % (all / 2u));
        const int in_order = round % 5u == 0u; /* as in data that was sorted by time: whole chunks of 0s and of 1s */
        for (size_t i = 0u; i < N; i++)
            b[i] = (uint16_t)(in_order ? i * (most + 1u) / N : check_rand() % (most + 1u));
        b[check_rand() % N] = (uint16_t)most;
        struct wm_index *wm = NULL;
        unsigned char *sec = build_raw_wm_index(b, N, bits, most, 0, 60u, &wm, NULL);
        CHECK(sec != NULL && wm != NULL);
        struct wm_cursor *c = wm_cursor_new(wm);
        struct blkcache *cache = blkcache_new(1u); /* 1 MiB: a level takes 18 KiB, so 16 of them fit */
        CHECK(c != NULL && cache != NULL);

        size_t k = 0u, n = 0u;
        const uint64_t gap = round % 3u == 0u ? 1u : 1u + check_rand() % 300u;
        const uint64_t len = round % 7u == 0u ? 60000u : 1u + check_rand() % 200u;
        for (uint64_t at = 0u; k < IV && at < N; k++) {
            const uint64_t a = at + check_rand() % gap, e = a + check_rand() % (len + 1u);
            iv[k] = (struct wm_interval){a < N ? a : N, e < N ? e : N};
            merged += k > 0u && iv[k].a == iv[k - 1u].b;
            empty += iv[k].a == iv[k].b;
            over_chunks += iv[k].b > iv[k].a && iv[k].a / 28672u != (iv[k].b - 1u) / 28672u;
            at = iv[k].b;
            n += (size_t)(iv[k].b - iv[k].a);
        }
        for (unsigned ask = 0u; ask < 12u; ask++) {
            const int exact = ask % 2u == 0u;
            const uint32_t x = (uint32_t)(check_rand() % all), y = (uint32_t)(check_rand() % all);
            const uint32_t lo = ask < 4u ? 0u : ask < 6u ? x : x < y ? x : y;
            const uint32_t hi = ask < 2u ? UINT32_MAX : ask < 4u ? y : ask < 6u ? all - 1u : x < y ? y : x;
            wm_set_cache(wm, ask % 3u == 0u ? NULL : cache, 77u + round);
            memset(got, 0xee, sizeof got);
            CHECK(wm_extract_many(c, iv, k, lo, hi, exact, got) == 0);
            size_t at = 0u, wrong = 0u;
            for (size_t i = 0u; i < k; i++) {
                for (uint64_t p = iv[i].a; p < iv[i].b; p++, at++) {
                    wrong += !extracted_right(got[at], b[p], lo, hi, exact);
                    half += b[p] < lo || b[p] > hi;
                }
            }
            CHECK(at == n && wrong == 0u && (n == N || got[n] == 0xeeeeu));
        }
        wm_set_cache(wm, NULL, 0u);

        /* Neighbouring chunks take one read, and a point one position of the budget for each bit. */
        tilefile_explain_reset();
        CHECK(wm_extract(c, 0u, N, got) == 0 && memcmp(got, b, sizeof b) == 0);
        struct tilefile_explain ex;
        tilefile_explain_get(&ex);
        CHECK(ex.chunk_reads == bits && ex.wm_extracts == 1u);
        struct wm_work_budget left = {.wm_positions_left = (uint64_t)N * bits, .payload_bytes_left = UINT64_MAX};
        wm_cursor_set_budget(c, &left);
        CHECK(wm_extract(c, 0u, N, got) == 0 && left.wm_positions_left == 0u);
        CHECK(wm_extract(c, 0u, 1u, got) == -1 && wm_cursor_error(c) == WM_E_LIMIT);
        wm_cursor_set_budget(c, NULL);

        /* Wrong questions. */
        const struct wm_interval back[2] = {{10u, 20u}, {19u, 30u}}, turned = {5u, 4u}, beyond = {N - 1u, N + 1u};
        CHECK(wm_extract_many(c, back, 2u, 0u, 1u, 1, got) == -1 && wm_cursor_error(c) == WM_E_ARG);
        CHECK(wm_extract_many(c, &turned, 1u, 0u, 1u, 1, got) == -1 && wm_cursor_error(c) == WM_E_ARG);
        CHECK(wm_extract_many(c, &beyond, 1u, 0u, 1u, 1, got) == -1 && wm_cursor_error(c) == WM_E_ARG);
        CHECK(wm_extract_many(c, back, 1u, 1u, 0u, 1, got) == -1 && wm_extract_many(c, back, 1u, 0u, 1u, 1, NULL) == -1);
        CHECK(wm_extract_many(c, NULL, 0u, 0u, 1u, 1, NULL) == 0 && wm_cursor_error(c) == WM_OK);

        /* A wrong bit: whoever needs its chunk is told, also after others had right answers from the cache. */
        const unsigned d = (unsigned)(check_rand() % bits);
        const uint64_t lines = N / WM_LINE_BITS + 1u, chunk = check_rand() % 4u;
        const uint64_t at = WM_HEADER_SIZE + d * lines * WM_LINE_BYTES + chunk * 4096u + check_rand() % 4096u;
        sec[at] ^= 0x10u;
        const struct wm_interval all_points = {0u, N};
        CHECK(wm_extract_many(c, &all_points, 1u, 0u, UINT32_MAX, 1, got) == -1 && wm_cursor_error(c) == WM_E_CORRUPT);
        wm_set_cache(wm, cache, 1077u + round); /* another number: nothing is in the cache */
        CHECK(wm_extract_many(c, &all_points, 1u, 0u, UINT32_MAX, 1, got) == -1 && wm_cursor_error(c) == WM_E_CORRUPT);
        CHECK(wm_extract_many(c, &all_points, 1u, 0u, UINT32_MAX, 1, got) == -1 && wm_cursor_error(c) == WM_E_CORRUPT);
        sec[at] ^= 0x10u;
        CHECK(wm_extract_many(c, &all_points, 1u, 0u, UINT32_MAX, 1, got) == 0 && memcmp(got, b, sizeof b) == 0);
        wm_set_cache(wm, NULL, 0u);
        wm_cursor_free(c);
        wm_close(wm);
        blkcache_free(cache);
        free(sec);
    }
    CHECK(merged > 100u && empty > 100u && over_chunks > 20u && half > 1000000u); /* or the test shows nothing */
}

static void wm_window_up_to_the_last_bucket_has_one_border(void)
{
    enum { N = 130000, BITS = 16 };
    static uint16_t b[N], got[N];
    const uint32_t most = 40000u, lo = 23457u; /* both borders end with a 1: they are looked for down to the last level */
    for (size_t i = 0u; i < N; i++)
        b[i] = (uint16_t)(i % 1000u == 7u ? most : check_rand() % (most + 1u));
    struct wm_index *wm = NULL;
    unsigned char *sec = build_raw_wm_index(b, N, BITS, most, 0, 60u, &wm, NULL);
    CHECK(sec != NULL && wm != NULL);
    struct wm_cursor *c = wm_cursor_new(wm);
    CHECK(c != NULL);
    const struct wm_interval iv[2] = {{1000u, 1900u}, {70001u, 129000u}};
    struct tilefile_explain ex;
    uint64_t ranks[3], reads[3], n[2], total;
    const uint32_t end[3] = {most - 2u, most, UINT32_MAX};
    for (unsigned ask = 0u; ask < 3u; ask++) {
        uint64_t want[2] = {0u, 0u};
        for (unsigned j = 0u; j < 2u; j++)
            for (uint64_t p = iv[j].a; p < iv[j].b; p++)
                want[j] += b[p] >= lo && b[p] <= end[ask];
        tilefile_explain_reset();
        CHECK(wm_range_count_many(c, iv, 2u, lo, end[ask], n) == 0 && n[0] == want[0] && n[1] == want[1]);
        CHECK(wm_range_count_total(c, iv, 2u, lo, end[ask], &total) == 0 && total == want[0] + want[1]);
        tilefile_explain_get(&ex);
        ranks[ask] = ex.ranks;
        tilefile_explain_reset();
        CHECK(wm_extract_many(c, iv, 2u, 32768u, end[ask], 0, got) == 0);
        tilefile_explain_get(&ex);
        reads[ask] = ex.chunk_reads;
        for (size_t i = 0u; i < 900u; i++)
            CHECK((got[i] >= 32768u && got[i] <= end[ask]) == (b[1000u + i] >= 32768u && b[1000u + i] <= end[ask]));
    }
    CHECK(ranks[1] <= 2u * 2u * 2u * BITS && ranks[2] == ranks[1] && ranks[0] > ranks[1] * 3u / 2u); /* two calls, two ends each */
    CHECK(reads[1] <= 2u && reads[2] == reads[1] && reads[0] >= BITS); /* the first bit says it all */
    tilefile_explain_reset();
    CHECK(wm_range_count_total(c, iv, 2u, 0u, most, &total) == 0 && total == 900u + 58999u);
    tilefile_explain_get(&ex);
    CHECK_EQ_U64(0u, ex.ranks);
    wm_cursor_free(c);
    wm_close(wm);
    free(sec);
}

/* 65,536 answers fit in one walk: 65 pieces with 1,000 questions each. More pieces do if all their points together are no more than that. */
static void wm_walks_go_by_the_pieces_sizes(void)
{
    static struct wm_interval iv[1000];
    for (size_t i = 0u; i < 1000u; i++)
        iv[i] = (struct wm_interval){i * 1000u, i * 1000u + 1000u};
    CHECK_EQ_U64(0u, wm_walks(iv, 0u, 1000u));
    CHECK_EQ_U64(1u, wm_walks(iv, 65u, 1000u));
    CHECK_EQ_U64(2u, wm_walks(iv, 66u, 1000u));
    CHECK_EQ_U64(16u, wm_walks(iv, 1000u, 4000u)); /* 65 have 65,000 points */
    iv[0] = (struct wm_interval){0u, 1000000u};    /* now nearly all points lie in one piece: that one and 15 small ones, then the others */
    for (size_t i = 1u; i < 1000u; i++)
        iv[i] = (struct wm_interval){1000000u + 20u * i, 1000010u + 20u * i};
    CHECK_EQ_U64(2u, wm_walks(iv, 1000u, 4000u));
}

/* Which span of time a point lies in is known after a few levels, if the spans are long; and what a question says it costs goes by the chunks that it reads. */
static void wm_extract_spans_reads_little_and_says_how_much(void)
{
    enum { N = 6000000, BITS = 16, ASKED = 3000 };
    uint16_t *const b = malloc(N * sizeof *b);
    static uint16_t got[ASKED];
    static struct wm_interval iv[ASKED];
    CHECK(b != NULL);
    for (size_t i = 0u; i < N; i++)
        b[i] = (uint16_t)check_rand();
    b[5] = 0xffffu;
    struct wm_index *wm = NULL;
    unsigned char *sec = build_raw_wm_index(b, N, BITS, 0xffffu, 0, 60u, &wm, NULL);
    CHECK(sec != NULL && wm != NULL);
    struct wm_cursor *c = wm_cursor_new(wm);
    CHECK(c != NULL);
    for (size_t i = 0u; i < ASKED; i++) /* lone points, far from each other */
        iv[i] = (struct wm_interval){i * 2000u, i * 2000u + 1u};
    const struct wm_time_filter all = {.lo = 0u, .hi = UINT32_MAX, .share = 1.0}, some = {.active = 1, .lo = 10000u, .hi = 10999u, .share = 1000.0 / 65536.0};
    static const struct {
        uint64_t every; /* seconds */
        int64_t begin;
        unsigned levels; /* after so many of them it is known */
    } asks[] = {{1u, 0, BITS}, {60u, 0, BITS}, {120u, 60, BITS}, {120u, 120, BITS - 1u}, {60u << 8, 0, 8u}, {60u << 8, -(INT64_C(60) << 9), 8u}, {60u << 13, 0, 3u},
                {86400u, 0, BITS - 5u}, {UINT64_C(60) << 16, 0, 0u}, {UINT64_C(1) << 62, -(INT64_C(1) << 61), 0u}, {0u, 0, 0u}};
    uint64_t before = UINT64_MAX;
    for (size_t i = 0u; i < sizeof asks / sizeof *asks; i++) {
        struct tilefile_explain ex;
        tilefile_explain_reset();
        CHECK(wm_extract_spans(c, iv, ASKED, &all, asks[i].begin, asks[i].every, got, NULL) == 0);
        tilefile_explain_get(&ex);
        const uint64_t most = asks[i].levels * (N / 28672u + 1u), chunks = ex.bytes_crc / 4096u; /* most: the chunks of so many levels */
        const uint64_t says = wm_walk_ns(wm, &all, asks[i].begin, asks[i].every, ASKED, ASKED, N, 0);
        if (chunks > most || (asks[i].levels > 0u && chunks == 0u) || says < chunks * 700u || says > chunks * 1500u + ASKED * 150u)
            printf("  spans of %llu s: %llu chunks read, at most %llu wanted, says %llu ns\n", (unsigned long long)asks[i].every, (unsigned long long)chunks, (unsigned long long)most, (unsigned long long)says);
        CHECK(chunks <= most && (asks[i].levels == 0u) == (chunks == 0u));
        CHECK(says >= chunks * 700u && says <= chunks * 1500u + ASKED * 150u);
        CHECK(says <= before || asks[i].every == 86400u);
        before = says;
        for (size_t j = 0u; j < ASKED && asks[i].every != 0u; j++)
            CHECK(((uint64_t)(got[j] * INT64_C(60) - asks[i].begin)) / asks[i].every == ((uint64_t)(b[iv[j].a] * INT64_C(60) - asks[i].begin)) / asks[i].every);
    }
    /* A window: only its points go on, and those near its ends for longer. */
    struct tilefile_explain ex;
    tilefile_explain_reset();
    CHECK(wm_extract_spans(c, iv, ASKED, &some, 0, 0u, got, NULL) == 0);
    tilefile_explain_get(&ex);
    const uint64_t window = wm_walk_ns(wm, &some, 0, 0u, ASKED, ASKED, N, 0);
    CHECK(ex.bytes_crc > 0u && window >= ex.bytes_crc / 4096u * 700u && window <= ex.bytes_crc / 4096u * 1500u + ASKED * 150u);
    /* With a cache that holds the whole index a chunk costs less; twice as many points take more, and as many in fewer pieces take less. */
    struct blkcache *const cache = blkcache_new(64u);
    CHECK(cache != NULL);
    const uint64_t read = wm_walk_ns(wm, &all, 0, 1u, ASKED, ASKED, N, 0);
    wm_set_cache(wm, cache, 1u);
    const uint64_t kept = wm_walk_ns(wm, &all, 0, 1u, ASKED, ASKED, N, 0);
    const uint64_t twice = wm_walk_ns(wm, &all, 0, 1u, 2u * ASKED, 2u * ASKED, N, 0), close = wm_walk_ns(wm, &all, 0, 1u, ASKED, 1u, ASKED, 0);
    CHECK(kept < read / 2u && twice > kept * 6u / 5u && close < kept);
    CHECK(wm_walk_ns(wm, &all, 0, 1u, 0u, 0u, 0u, 0) == 0u);
    /* Who only counts goes through all 65,536 borders at each of 16 levels, whoever asks: some 3 borders in 2 ns, and half of that. */
    const uint64_t borders = wm_walk_ns(wm, &all, 0, 60u, 1u, 1u, 1u, 1u), few = wm_walk_ns(wm, &all, 0, 60u << 13, 1u, 1u, 1u, 1u);
    CHECK(borders > 65536u * 16u / 3u && borders < 65536u * 16u / 2u && few < 20000u);
    wm_set_cache(wm, NULL, 0u);
    blkcache_free(cache);
    wm_cursor_free(c);
    wm_close(wm);
    free(sec);
    free(b);
}

/* More points than WM_EXTRACT_MOST at once are refused, and that many are not. */
static void wm_extract_many_has_a_limit(void)
{
    enum { N = WM_EXTRACT_MOST + 1 };
    uint16_t *b = malloc(N * sizeof *b), *got = malloc(N * sizeof *got);
    CHECK(b != NULL && got != NULL);
    for (size_t i = 0u; b != NULL && i < N; i++)
        b[i] = (uint16_t)(check_rand() % 1000u);
    b[7] = 999u;
    struct wm_index *wm = NULL;
    unsigned char *sec = build_raw_wm_index(b, N, 10u, 999u, 0, 1u, &wm, NULL);
    CHECK(sec != NULL && wm != NULL);
    struct wm_cursor *c = wm_cursor_new(wm);
    CHECK(c != NULL);
    const struct wm_interval too_many[2] = {{0u, 5u}, {5u, N}}, most[2] = {{0u, 5u}, {6u, N}};
    CHECK(wm_extract_many(c, too_many, 2u, 0u, UINT32_MAX, 1, got) == -1 && wm_cursor_error(c) == WM_E_ARG);
    CHECK(wm_extract_many(c, most, 2u, 0u, UINT32_MAX, 1, got) == 0);
    CHECK(memcmp(got, b, 5u * sizeof *b) == 0 && memcmp(got + 5, b + 6, (N - 6u) * sizeof *b) == 0);
    wm_cursor_free(c);
    wm_close(wm);
    free(sec);
    free(got);
    free(b);
}

/* Windows of prefixes, down to the last level (depth 16 has 65,536 prefixes, only 256 of which are asked for). */
static void wm_histogram_window_matches_brute_force_and_refuses_points_outside(void)
{
    enum { N = 3000 };
    static uint16_t b[N];
    uint64_t got[256], want[256];
    unsigned refused = 0u, deep = 0u;
    for (unsigned round = 0u; round < 60u; round++) {
        const uint32_t bits = 1u + round % 16u, all = UINT32_C(1) << bits;
        /* Data in buckets lo..hi only, as in a file whose first and last bucket are known. */
        uint32_t lo = (uint32_t)(check_rand() % all), hi = lo + (uint32_t)(check_rand() % (all - lo)) / (1u + round % 5u);
        for (size_t i = 0u; i < N; i++)
            b[i] = (uint16_t)(i == 0u ? lo : i == 1u ? hi : lo + check_rand() % (hi - lo + 1u));
        struct wm_index *wm = NULL;
        uint32_t top = hi >= all / 2u ? hi : all - 1u; /* the index needs all its bits: one point more, outside the intervals */
        b[N - 1] = (uint16_t)top;
        unsigned char *sec = build_raw_wm_index(b, N, bits, top, 0, 60u, &wm, NULL);
        CHECK(sec != NULL && wm != NULL);
        struct wm_cursor *c = wm_cursor_new(wm);
        CHECK(c != NULL);
        struct wm_interval iv[40];
        size_t k = 0u;
        for (uint64_t at = 0u; k < 40u && at < N - 1u; k++) {
            uint64_t a = at + check_rand() % 60u, e = a + check_rand() % 90u;
            iv[k] = (struct wm_interval){a < N - 1u ? a : N - 1u, e < N - 1u ? e : N - 1u};
            at = iv[k].b;
        }
        for (uint32_t depth = 1u; depth <= bits; depth++) {
            const uint32_t shift = bits - depth, first = lo >> shift, n = (hi >> shift) - first + 1u;
            if (n > 256u)
                continue;
            memset(want, 0, sizeof want);
            for (size_t i = 0u; i < k; i++)
                for (uint64_t p = iv[i].a; p < iv[i].b; p++)
                    want[((uint32_t)b[p] >> shift) - first]++;
            CHECK(wm_histogram_window(c, iv, k, depth, first, n, got) == 0);
            CHECK(memcmp(got, want, n * sizeof got[0]) == 0);
            deep += depth > 8u;
            /* One prefix less on either side: the points there must stop the query, never vanish or land in another bin. */
            for (unsigned side = 0u; side < 2u && n > 1u; side++) {
                memset(got, 0xAA, sizeof got);
                int rc = wm_histogram_window(c, iv, k, depth, first + (side == 0u), n - 1u, got);
                if (want[side == 0u ? 0u : n - 1u] > 0u) {
                    CHECK(rc == -1 && wm_cursor_error(c) == WM_E_CORRUPT && got[0] == UINT64_C(0xAAAAAAAAAAAAAAAA));
                    refused++;
                } else {
                    CHECK(rc == 0 && memcmp(got, want + (side == 0u), (n - 1u) * sizeof got[0]) == 0);
                }
            }
        }
        CHECK(wm_histogram_window(c, iv, k, bits, all - 1u, 2u, got) == -1 && wm_cursor_error(c) == WM_E_ARG);
        CHECK(wm_histogram_window(c, iv, k, bits, 0u, 0u, got) == -1 && wm_cursor_error(c) == WM_E_ARG);
        CHECK(wm_histogram_window(c, iv, k, bits, 0u, 257u, got) == -1 && wm_cursor_error(c) == WM_E_ARG);
        CHECK(wm_histogram_window(c, iv, k, bits + 1u, 0u, 1u, got) == -1 && wm_cursor_error(c) == WM_E_ARG);
        wm_cursor_free(c);
        wm_close(wm);
        free(sec);
    }
    CHECK(refused > 100u && deep > 20u); /* or the test shows nothing */
}

static void wm_histogram_window_all_depths_bit_order_boundaries_and_corrupt(void)
{
    uint64_t got[256], want[256];
    const uint64_t SENTINEL = UINT64_C(0xDEADBEEFCAFEBABE);

    /* 1. Skewed distinct power-of-2 frequencies per logical prefix [0..3] and [0..15] catch ANY
     *    physical-vs-logical MSB bit reversal or 0/1 swap (where sum(bins) == total still passes!). */
    {
        /* 2-bit: prefix 0 -> 1, prefix 1 -> 2, prefix 2 -> 4, prefix 3 -> 8 (shuffled in input). */
        static const uint16_t b2[15] = {3, 2, 3, 1, 3, 2, 3, 0, 3, 2, 3, 1, 3, 2, 3};
        struct wm_index *wm = NULL;
        unsigned char *sec = build_raw_wm_index(b2, 15u, 2u, 3u, 1000, 1u, &wm, NULL);
        CHECK(sec != NULL && wm != NULL);
        struct wm_cursor *c = wm_cursor_new(wm);
        CHECK(c != NULL);
        struct wm_interval all = {0u, 15u};
        CHECK(wm_histogram_window(c, &all, 1u, 1u, 0u, 2u, got) == 0);
        CHECK_EQ_U64(3u, got[0]);  /* 1 + 2 */
        CHECK_EQ_U64(12u, got[1]); /* 4 + 8 */
        CHECK(wm_histogram_window(c, &all, 1u, 2u, 0u, 4u, got) == 0);
        CHECK_EQ_U64(1u, got[0]);
        CHECK_EQ_U64(2u, got[1]);
        CHECK_EQ_U64(4u, got[2]);
        CHECK_EQ_U64(8u, got[3]);

        /* 4-bit skewed counts across 16 bins: bin p gets (p + 1) occurrences. */
        uint16_t b4[136];
        size_t idx = 0u;
        for (uint16_t p = 0u; p < 16u; p++) {
            for (uint16_t r = 0u; r <= p; r++)
                b4[idx++] = p;
        }
        /* Deterministic Fisher-Yates shuffle. */
        for (size_t i = 135u; i > 0u; i--) {
            size_t j = (size_t)(check_rand() % (i + 1u));
            uint16_t t = b4[i];
            b4[i] = b4[j];
            b4[j] = t;
        }
        wm_cursor_free(c);
        wm_close(wm);
        free(sec);

        sec = build_raw_wm_index(b4, 136u, 4u, 15u, -500000, 60u, &wm, NULL);
        CHECK(sec != NULL && wm != NULL);
        c = wm_cursor_new(wm);
        CHECK(c != NULL);
        struct wm_interval all4 = {0u, 136u};
        for (uint32_t d = 1u; d <= 4u; d++) {
            brute_wm_histogram(b4, &all4, 1u, 4u, d, want);
            CHECK(wm_histogram_window(c, &all4, 1u, d, 0u, 1u << d, got) == 0);
            CHECK(memcmp(got, want, ((size_t)1u << d) * sizeof got[0]) == 0);
        }
        wm_cursor_free(c);
        wm_close(wm);
        free(sec);
    }

    /* 2. Hand-checked negative-timestamp 6-row example: ts = {-1000, -990, -990, -970, -950, -950},
     *    t_step = 10 -> buckets = {0, 1, 1, 3, 5, 5}, wm_bits = 3, max_bucket = 5. */
    {
        static const uint16_t neg_b[6] = {5u, 0u, 3u, 1u, 5u, 1u};
        struct wm_index *wm = NULL;
        unsigned char *sec = build_raw_wm_index(neg_b, 6u, 3u, 5u, -1000, 10u, &wm, NULL);
        CHECK(sec != NULL && wm != NULL);
        struct wm_cursor *c = wm_cursor_new(wm);
        CHECK(c != NULL);
        struct wm_interval all6 = {0u, 6u};
        CHECK(wm_histogram_window(c, &all6, 1u, 1u, 0u, 2u, got) == 0);
        CHECK_EQ_U64(4u, got[0]); /* buckets 0..3: {0, 1, 1, 3} */
        CHECK_EQ_U64(2u, got[1]); /* buckets 4..7: {5, 5} */
        CHECK(wm_histogram_window(c, &all6, 1u, 2u, 0u, 4u, got) == 0);
        CHECK_EQ_U64(3u, got[0]); /* 0..1 */
        CHECK_EQ_U64(1u, got[1]); /* 2..3 */
        CHECK_EQ_U64(2u, got[2]); /* 4..5 */
        CHECK_EQ_U64(0u, got[3]); /* 6..7 (beyond max_bucket) */
        CHECK(wm_histogram_window(c, &all6, 1u, 3u, 0u, 8u, got) == 0);
        static const uint64_t want3[8] = {1, 2, 0, 1, 0, 2, 0, 0};
        CHECK(memcmp(got, want3, sizeof want3) == 0);
        wm_cursor_free(c);
        wm_close(wm);
        free(sec);
    }

    /* 3. Exhaustive wm_bits = 1..16 (including max_bucket = 0, 1, 2^(w-1), 2^w - 1) across every
     *    valid depth 1..min(8, wm_bits), k=0, touching/empty/gapped intervals, and 400-interval stress. */
    for (uint32_t w = 1u; w <= WM_MAX_BITS; w++) {
        uint32_t max_possible = (UINT32_C(1) << w) - 1u;
        uint32_t mb_cases[3];
        size_t nmb = 0u;
        if (w == 1u) {
            mb_cases[nmb++] = 0u;
            mb_cases[nmb++] = 1u;
        } else {
            mb_cases[nmb++] = UINT32_C(1) << (w - 1u);
            mb_cases[nmb++] = max_possible;
        }
        for (size_t mi = 0u; mi < nmb; mi++) {
            uint32_t mb = mb_cases[mi];
            const uint64_t n = 1024u;
            uint16_t *b = malloc((size_t)n * sizeof *b);
            CHECK(b != NULL);
            b[0] = 0u;
            b[1] = (uint16_t)mb;
            for (uint64_t i = 2u; i < n; i++)
                b[i] = (uint16_t)(mb == 0u ? 0u : (check_rand() % ((uint64_t)mb + 1u)));
            struct wm_index *wm = NULL;
            unsigned char *sec = build_raw_wm_index(b, n, w, mb, 1700000000, 5u, &wm, NULL);
            CHECK(sec != NULL && wm != NULL);
            struct wm_cursor *c = wm_cursor_new(wm);
            CHECK(c != NULL);

            uint32_t max_d = w < 8u ? w : 8u;
            for (uint32_t d = 1u; d <= max_d; d++) {
                size_t nb = (size_t)1u << d;
                /* k = 0 -> all zeros */
                memset(got, 0xAB, nb * sizeof got[0]);
                CHECK(wm_histogram_window(c, NULL, 0u, d, 0u, 1u << d, got) == 0);
                for (size_t i = 0u; i < nb; i++)
                    CHECK_EQ_U64(0u, got[i]);

                /* Touching + empty intervals covering [0, n) */
                struct wm_interval touch[6] = {
                    {0u, 0u}, {0u, 17u}, {17u, 17u}, {17u, 513u}, {513u, n}, {n, n},
                };
                brute_wm_histogram(b, touch, 6u, w, d, want);
                CHECK(wm_histogram_window(c, touch, 6u, d, 0u, 1u << d, got) == 0);
                CHECK(memcmp(got, want, nb * sizeof got[0]) == 0);

                /* Random gapped/touching/empty intervals */
                struct wm_interval rnd[24];
                uint64_t p = 0u;
                size_t rk = 1u + (size_t)(check_rand() % 24u);
                for (size_t i = 0u; i < rk; i++) {
                    uint64_t rem = n - p;
                    uint64_t gap = (rem > 0u && (check_rand() & 3u) != 0u) ? (check_rand() % (rem / (rk - i) + 1u)) : 0u;
                    p += gap;
                    uint64_t a = p;
                    rem = n - p;
                    uint64_t len = rem > 0u ? (check_rand() % (rem / (rk - i) + 1u)) : 0u;
                    p += len;
                    rnd[i] = (struct wm_interval){a, p};
                }
                brute_wm_histogram(b, rnd, rk, w, d, want);
                CHECK(wm_histogram_window(c, rnd, rk, d, 0u, 1u << d, got) == 0);
                CHECK(memcmp(got, want, nb * sizeof got[0]) == 0);
            }

            /* Large fragmented k = 400 non-touching intervals to force WM_HIST_NODE_CAP slicing. */
            if (w == 8u && mb == max_possible) {
                struct wm_interval frag[400];
                for (size_t i = 0u; i < 400u; i++)
                    frag[i] = (struct wm_interval){(uint64_t)i * 2u, (uint64_t)i * 2u + 1u};
                brute_wm_histogram(b, frag, 400u, w, 8u, want);
                CHECK(wm_histogram_window(c, frag, 400u, 8u, 0u, 256u, got) == 0);
                CHECK(memcmp(got, want, 256u * sizeof got[0]) == 0);
            }

            wm_cursor_free(c);
            wm_close(wm);
            free(sec);
            free(b);
        }
    }

    /* 4. Multi-chunk 448-bit line / 4 KiB chunk boundary stress (n = 448*64 + 13 = 28,685, 2 chunks),
     *    both uncached and with blkcache, checking level_regressions == 0, plus bad-arg & corrupt checks
     *    that MUST leave caller's counts[] completely untouched! */
    {
        const uint64_t n = WM_LINE_BITS * WM_CHUNK_LINES + 13u; /* 28,685 */
        const uint32_t w = 12u, mb = 3100u;
        uint16_t *b = malloc((size_t)n * sizeof *b);
        CHECK(b != NULL);
        b[0] = 0u;
        b[n - 1u] = (uint16_t)mb;
        for (uint64_t i = 1u; i + 1u < n; i++)
            b[i] = (uint16_t)((i * 997u + (i >> 3)) % (mb + 1u));
        struct wm_index *wm = NULL;
        size_t sec_len = 0u;
        unsigned char *sec = build_raw_wm_index(b, n, w, mb, 1600000000, 10u, &wm, &sec_len);
        CHECK(sec != NULL && wm != NULL);

        struct wm_interval spans[5] = {
            {0u, 448u},
            {448u, 449u}, /* touching at line 1 boundary */
            {WM_LINE_BITS * WM_CHUNK_LINES - 5u, WM_LINE_BITS * WM_CHUNK_LINES + 5u}, /* spans chunk 0->1 */
            {n - 6u, n}, /* non-overlapping tail past chunk 0->1 */
            {n, n},
        };
        struct wm_cursor *c = wm_cursor_new(wm);
        CHECK(c != NULL);
        for (uint32_t d = 6u; d <= 8u; d++) {
            size_t nb = (size_t)1u << d;
            brute_wm_histogram(b, spans, 5u, w, d, want);
            wm_cursor_reset_stats(c);
            CHECK(wm_histogram_window(c, spans, 5u, d, 0u, 1u << d, got) == 0);
            CHECK(memcmp(got, want, nb * sizeof got[0]) == 0);
            /* Single-slice query must never regress levels (when WM_HIST_NODE_CAP >= 1024). */
#if !defined(WM_HIST_NODE_CAP) || (WM_HIST_NODE_CAP >= 1024u)
            CHECK_EQ_U64(0u, wm_cursor_level_regressions(c));
#endif
        }

        /* Cached parity (cold populate + warm hit). */
        struct blkcache *cache = blkcache_new(16u);
        CHECK(cache != NULL);
        wm_set_cache(wm, cache, 77u);
        for (int pass = 0; pass < 2; pass++) {
            brute_wm_histogram(b, spans, 5u, w, 8u, want);
            CHECK(wm_histogram_window(c, spans, 5u, 8u, 0u, 256u, got) == 0);
            CHECK(memcmp(got, want, 256u * sizeof got[0]) == 0);
        }
        wm_set_cache(wm, NULL, 0u);
        blkcache_free(cache);

        /* Bad-argument matrix: every call must fail with WM_E_ARG and leave counts[] untouched! */
        for (size_t i = 0u; i < 256u; i++)
            got[i] = SENTINEL;
        CHECK(wm_histogram_window(NULL, spans, 5u, 6u, 0u, 64u, got) == -1);
        CHECK(wm_histogram_window(c, spans, 5u, 6u, 0u, 64u, NULL) == -1 && wm_cursor_error(c) == WM_E_ARG);
        CHECK(wm_histogram_window(c, NULL, 1u, 6u, 0u, 64u, got) == -1 && wm_cursor_error(c) == WM_E_ARG);
        CHECK(wm_histogram_window(c, spans, 5u, 0u, 0u, 1u, got) == -1 && wm_cursor_error(c) == WM_E_ARG);
        CHECK(wm_histogram_window(c, spans, 5u, 9u, 0u, 512u, got) == -1 && wm_cursor_error(c) == WM_E_ARG);
        struct wm_interval bad_rev[1] = {{10u, 9u}};
        struct wm_interval bad_oob[1] = {{0u, n + 1u}};
        struct wm_interval bad_ovl[2] = {{0u, 10u}, {9u, 20u}};
        CHECK(wm_histogram_window(c, bad_rev, 1u, 6u, 0u, 64u, got) == -1 && wm_cursor_error(c) == WM_E_ARG);
        CHECK(wm_histogram_window(c, bad_oob, 1u, 6u, 0u, 64u, got) == -1 && wm_cursor_error(c) == WM_E_ARG);
        CHECK(wm_histogram_window(c, bad_ovl, 2u, 6u, 0u, 64u, got) == -1 && wm_cursor_error(c) == WM_E_ARG);
        for (size_t i = 0u; i < 256u; i++)
            CHECK_EQ_U64(SENTINEL, got[i]);

        /* Corrupt deep level (level 7, chunk 0) in place -> WM_E_CORRUPT and counts[] untouched! */
        uint64_t lpl = n / WM_LINE_BITS + 1u;
        size_t lvl7_off = (size_t)(WM_HEADER_SIZE + 7u * lpl * WM_LINE_BYTES + 12u);
        CHECK(lvl7_off < sec_len);
        sec[lvl7_off] ^= 0x55u;
        CHECK(wm_histogram_window(c, spans, 5u, 8u, 0u, 256u, got) == -1);
        CHECK(wm_cursor_error(c) == WM_E_CORRUPT);
        for (size_t i = 0u; i < 256u; i++)
            CHECK_EQ_U64(SENTINEL, got[i]);

        wm_cursor_free(c);
        wm_close(wm);
        free(sec);
        free(b);
    }
}

struct hist_par_arg {
    const struct tilefile *tf;
    const struct area_box *box;
    const struct area_histogram *want64;
    const struct area_histogram *want256;
    _Atomic int *go;
    int tid;
    int failed;
};

static int hist_equal(const struct area_histogram *a, const struct area_histogram *b)
{
    return a->requested_bins == b->requested_bins && a->bins == b->bins && a->active_bins == b->active_bins &&
           a->t_epoch == b->t_epoch && a->t_step == b->t_step && a->t_max == b->t_max &&
           a->max_bucket == b->max_bucket && a->bin_buckets == b->bin_buckets && a->bin_seconds == b->bin_seconds &&
           a->total == b->total && memcmp(a->counts, b->counts, sizeof a->counts) == 0;
}

static void *hist_par_worker(void *arg)
{
    struct hist_par_arg *a = arg;
    while (atomic_load_explicit(a->go, memory_order_acquire) == 0) {
    }
    for (int iter = 0; iter < 8 && !a->failed; iter++) {
        uint32_t req = ((a->tid + iter) & 1) ? 256u : 64u;
        const struct area_histogram *want = req == 256u ? a->want256 : a->want64;
        struct area_histogram got;
        if (area_histogram_checked(a->tf, a->box, req, &got, NULL) != AREA_OK || !hist_equal(&got, want))
            a->failed = 1;
    }
    return NULL;
}

static void area_histogram_matches_oracle_trims_bins_flushes_batches_and_is_thread_safe(void)
{
    /* 1. Untimed .gpt2 and v1 .gpt must return AREA_DATA_ERROR. */
    {
        unsigned char v1[BUILD_HEADER_SIZE + 8];
        struct build_header h;
        memset(&h, 0, sizeof h);
        h.count = 1u;
        h.max_x = h.max_y = h.view_max_x = h.view_max_y = UINT32_MAX;
        for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++)
            h.max_pixel_count[z] = 1u;
        build_encode_header(&h, v1);
        store_le64(v1 + BUILD_HEADER_SIZE, geo_code(100u, 200u));
        struct tilefile tf_v1;
        CHECK(tilefile_check(v1, sizeof v1, &tf_v1) == TILEFILE_OK);
        struct area_box world = {.x0 = 0u, .y0 = 0u, .x1 = UINT32_MAX, .y1 = UINT32_MAX};
        struct area_histogram hist;
        CHECK(area_histogram_checked(&tf_v1, &world, 64u, &hist, NULL) == AREA_DATA_ERROR);
        tilefile_close(&tf_v1);
    }

    /* 2. Single-bucket negative pre-1970 dataset (max_bucket = 0, ts = -500000000):
     *    req_bins = 64/128/256 -> active bins == 1, counts[0] == N, counts[1..255] == 0. */
    {
        uint64_t c1[5] = {geo_code(10u, 10u), geo_code(20u, 20u), geo_code(30u, 30u),
                          geo_code(40u, 40u), geo_code(50u, 50u)};
        int64_t t1[5] = {-500000000, -500000000, -500000000, -500000000, -500000000};
        size_t sz1 = 0u;
        unsigned char *buf1 = build_timed_gpt2_buf(c1, t1, 5u, 4u << 20, 60u, &sz1, NULL);
        CHECK(buf1 != NULL);
        struct tilefile tf1;
        CHECK(tilefile_check(buf1, sz1, &tf1) == TILEFILE_OK);
        struct area_box world = {.x0 = 0u, .y0 = 0u, .x1 = UINT32_MAX, .y1 = UINT32_MAX};
        static const uint32_t valid_bins[3] = {64u, 128u, 256u};
        for (size_t i = 0u; i < 3u; i++) {
            struct area_histogram h;
            CHECK(area_histogram_checked(&tf1, &world, valid_bins[i], &h, NULL) == AREA_OK);
            CHECK_EQ_U64(valid_bins[i], h.requested_bins);
            CHECK_EQ_U64(valid_bins[i], h.bins);
            CHECK_EQ_U64(1u, h.active_bins);
            CHECK(h.t_epoch == -500000000 && h.t_max == -500000000);
            CHECK_EQ_U64(60u, h.t_step);
            CHECK_EQ_U64(0u, h.max_bucket);
            CHECK_EQ_U64(1u, h.bin_buckets);
            CHECK_EQ_U64(60u, h.bin_seconds);
            CHECK_EQ_U64(5u, h.total);
            CHECK_EQ_U64(5u, h.counts[0]);
            for (size_t b = 1u; b < AREA_HIST_MAX_BINS; b++)
                CHECK_EQ_U64(0u, h.counts[b]);
        }
        /* Reject unsupported req_bins values. */
        static const uint32_t bad_bins[] = {0u, 1u, 32u, 63u, 65u, 127u, 129u, 255u, 257u, 512u};
        for (size_t i = 0u; i < sizeof bad_bins / sizeof bad_bins[0]; i++) {
            struct area_histogram h;
            CHECK(area_histogram_checked(&tf1, &world, bad_bins[i], &h, NULL) == AREA_DATA_ERROR);
        }
        tilefile_close(&tf1);
        free(buf1);
    }

    /* 3. Non-power-of-two max_bucket = 100 (wm_bits = 7, t_step = 30), fragmented spatial boxes
     *    (world, partial, thin sliver forcing edge-leaf batch flushes, corners, empty box),
     *    exact per-bin parity vs brute-force scan + area_count_checked, TSan concurrent stress,
     *    and corrupt WM chunk rejection. */
    const size_t n = 40000u;
    uint64_t *codes = malloc(n * sizeof *codes);
    int64_t *ts = malloc(n * sizeof *ts);
    CHECK(codes != NULL && ts != NULL);
    const int64_t epoch = INT64_C(1700000000);
    const uint32_t step = 30u;
    const uint32_t max_bkt = 100u;
    for (size_t i = 0u; i < n; i++) {
        uint32_t x, y;
        if (i == 0u) {
            x = 0u;
            y = 0u;
        } else if (i == 1u) {
            x = UINT32_MAX;
            y = UINT32_MAX;
        } else {
            uint64_t r = check_rand();
            x = (uint32_t)(r & 0xFFFFFFFFu);
            y = (uint32_t)((r >> 32) & 0xFFFFFFFFu);
        }
        codes[i] = geo_code(x, y);
        uint32_t bkt = i == 0u ? 0u : (i == 1u ? max_bkt : (uint32_t)((i * 73u + (x & 31u)) % (max_bkt + 1u)));
        ts[i] = epoch + (int64_t)bkt * (int64_t)step;
    }

    size_t sz = 0u;
    unsigned char *buf = build_timed_gpt2_buf(codes, ts, n, 16u << 20, step, &sz, NULL);
    CHECK(buf != NULL);
    struct tilefile tf;
    CHECK(tilefile_check(buf, sz, &tf) == TILEFILE_OK);
    struct blkcache *cache = blkcache_new(16u);
    CHECK(cache != NULL);
    tilefile_set_cache(&tf, cache);

    struct area_box boxes[] = {
        {.x0 = 0u, .y0 = 0u, .x1 = UINT32_MAX, .y1 = UINT32_MAX},
        {.x0 = 0x20000000u, .y0 = 0x30000000u, .x1 = 0x90000000u, .y1 = 0xB0000000u},
        /* Thin horizontal sliver crossing many Z-order squares (forces many edge intervals / batch flush). */
        {.x0 = 0x05000000u, .y0 = 0x7FF00000u, .x1 = 0xF5000000u, .y1 = 0x80500000u},
        {.x0 = 0u, .y0 = 0u, .x1 = 100u, .y1 = 100u},
        {.x0 = UINT32_MAX - 100u, .y0 = UINT32_MAX - 100u, .x1 = UINT32_MAX, .y1 = UINT32_MAX},
        {.x0 = 10u, .y0 = 10u, .x1 = 10u, .y1 = 10u}, /* empty point box */
    };
    static const uint32_t reqs[3] = {64u, 128u, 256u};
    const uint32_t want_bins[3] = {51u, 101u, 101u};
    const uint32_t want_bb[3] = {2u, 1u, 1u};

    struct area_histogram saved_sliver_64, saved_sliver_256;
    memset(&saved_sliver_64, 0, sizeof saved_sliver_64);
    memset(&saved_sliver_256, 0, sizeof saved_sliver_256);

    for (size_t bi = 0u; bi < sizeof boxes / sizeof boxes[0]; bi++) {
        uint64_t cnt_exact = UINT64_MAX;
        CHECK(area_count_checked(&tf, &boxes[bi], &cnt_exact, NULL) == AREA_OK);
        for (size_t ri = 0u; ri < 3u; ri++) {
            uint64_t want_c[AREA_HIST_MAX_BINS];
            memset(want_c, 0, sizeof want_c);
            uint64_t want_tot = 0u;
            for (size_t i = 0u; i < n; i++) {
                uint32_t wx, wy;
                geo_split(codes[i], &wx, &wy);
                if (wx < boxes[bi].x0 || wx > boxes[bi].x1 || wy < boxes[bi].y0 || wy > boxes[bi].y1)
                    continue;
                uint32_t bkt = (uint32_t)((ts[i] - epoch) / (int64_t)step);
                want_c[bkt / want_bb[ri]]++;
                want_tot++;
            }
            CHECK_EQ_U64(cnt_exact, want_tot);

            struct area_histogram got;
            struct area_stats st;
            CHECK(area_histogram_checked(&tf, &boxes[bi], reqs[ri], &got, &st) == AREA_OK);
            CHECK_EQ_U64(reqs[ri], got.requested_bins);
            CHECK_EQ_U64(reqs[ri], got.bins);
            CHECK_EQ_U64(want_bins[ri], got.active_bins);
            CHECK_EQ_U64(want_bb[ri], got.bin_buckets);
            CHECK_EQ_U64((uint64_t)want_bb[ri] * (uint64_t)step, got.bin_seconds);
            CHECK(got.t_epoch == epoch);
            CHECK(got.t_max == epoch + (int64_t)max_bkt * (int64_t)step);
            CHECK_EQ_U64(max_bkt, got.max_bucket);
            CHECK_EQ_U64(want_tot, got.total);
            uint64_t sum_got = 0u;
            for (size_t k = 0u; k < got.bins; k++) {
                sum_got += got.counts[k];
                if (k >= got.active_bins)
                    CHECK_EQ_U64(0u, got.counts[k]);
            }
            CHECK_EQ_U64(want_tot, sum_got);
            CHECK(memcmp(got.counts, want_c, sizeof want_c) == 0);
            if (bi == 2u && ri == 0u)
                saved_sliver_64 = got;
            if (bi == 2u && ri == 2u)
                saved_sliver_256 = got;
        }
    }

    /* Concurrent 8-thread area_histogram_checked on shared .gpt2 + blkcache under TSan. */
    {
        _Atomic int go = 0;
        pthread_t tids[8];
        struct hist_par_arg args[8];
        int started = 0;
        for (int i = 0; i < 8; i++) {
            args[i] = (struct hist_par_arg){
                .tf = &tf,
                .box = &boxes[2],
                .want64 = &saved_sliver_64,
                .want256 = &saved_sliver_256,
                .go = &go,
                .tid = i,
                .failed = 0,
            };
            if (pthread_create(&tids[i], NULL, hist_par_worker, &args[i]) != 0)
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
            CHECK(args[i].failed == 0);
    }

    tilefile_set_cache(&tf, NULL);
    tilefile_close(&tf);
    blkcache_free(cache);

    /* Corrupt WM data byte after open -> area_histogram_checked fails closed with AREA_DATA_ERROR. */
    struct tilefile tf_bad;
    CHECK(tilefile_check(buf, sz, &tf_bad) == TILEFILE_OK);
    uint64_t wm_off = load_le64(buf + 344);
    CHECK(wm_off + WM_HEADER_SIZE + 12u < sz);
    buf[wm_off + WM_HEADER_SIZE + 12u] ^= 0xFFu;
    struct area_histogram bad_h;
    CHECK(area_histogram_checked(&tf_bad, &boxes[0], 64u, &bad_h, NULL) == AREA_DATA_ERROR);
    tilefile_close(&tf_bad);

    free(buf);
    free(ts);
    free(codes);
}

/* Step 35: ReadBatch planner contract, 8-run batch + 9th-run + byte-cap carry, tail sentinel,
 * hit fence, warm 0-read repeat, epoch rotation & bypass, mid-batch CRC/prefix1 corruption,
 * and wasm32-safe buffer copy. */
static void wm_read_batch_spans_carry_hit_fence_generation_and_corrupt(void)
{
    /* 1. Direct ReadBatch contract (RB_MAX=8, byte cap, ordering, overlap, overflow, rb_copy_buf). */
    ReadBatch rb = {0};
    for (uint32_t i = 0u; i < RB_MAX; i++)
        CHECK(rb_push(&rb, 1000000u, 100000u, (uint64_t)i * 8192u, 4096u, i + 1u) == RB_OK);
    CHECK(rb.n == RB_MAX && rb.used == RB_MAX * 4096u);
    /* 9th span -> RB_FULL leaving batch intact */
    CHECK(rb_push(&rb, 1000000u, 100000u, (uint64_t)RB_MAX * 8192u, 4096u, RB_MAX + 1u) == RB_FULL);
    CHECK(rb.n == RB_MAX && rb.used == RB_MAX * 4096u);
    /* Invalid candidates -> RB_BAD */
    ReadBatch bad = {0};
    CHECK(rb_push(NULL, 100u, 100u, 0u, 10u, 1u) == RB_BAD);
    CHECK(rb_push(&bad, 100u, 100u, 0u, 0u, 1u) == RB_BAD);
    CHECK(rb_push(&bad, 100u, 50u, 0u, 60u, 1u) == RB_BAD);
    CHECK(rb_push(&bad, 100u, 100u, 90u, 20u, 1u) == RB_BAD);
    CHECK(rb_push(&bad, UINT64_MAX, 100u, (uint64_t)INT64_MAX + 1u, 10u, 1u) == RB_BAD);
    CHECK(rb_push(&bad, 100u, 100u, 0u, 10u, 0u) == RB_BAD);
    CHECK(rb_push(&bad, 1000u, 100u, 100u, 60u, 2u) == RB_OK);
    CHECK(rb_push(&bad, 1000u, 100u, 150u, 10u, 3u) == RB_BAD); /* overlap */
    CHECK(rb_push(&bad, 1000u, 100u, 200u, 10u, 2u) == RB_BAD); /* non-increasing end */
    CHECK(rb_push(&bad, 1000u, 100u, 200u, 50u, 3u) == RB_FULL); /* 60 + 50 > cap 100 */
    CHECK(rb_push(&bad, 1000u, 100u, 160u, 40u, 3u) == RB_OK);   /* adjacent non-overlapping */
    CHECK(bad.n == 2u && bad.used == 100u);
    ReadBatch corrupt_b = {0};
    corrupt_b.n = RB_MAX + 1u;
    CHECK(rb_push(&corrupt_b, 1000u, 100u, 0u, 10u, 1u) == RB_BAD);

    unsigned char src_b[32], dst_b[32];
    for (size_t i = 0u; i < sizeof src_b; i++)
        src_b[i] = (unsigned char)(i * 7u + 3u);
    ReadSpan ok_sp = {8u, 12u, 1u};
    CHECK(rb_copy_buf(src_b, sizeof src_b, &ok_sp, dst_b) == 0);
    CHECK(memcmp(dst_b, src_b + 8, 12u) == 0);
    ReadSpan oob_sp = {24u, 12u, 1u};
    CHECK(rb_copy_buf(src_b, sizeof src_b, &oob_sp, dst_b) != 0);
    ReadSpan z_sp = {0u, 0u, 1u};
    CHECK(rb_copy_buf(src_b, sizeof src_b, &z_sp, dst_b) != 0);
    CHECK(rb_copy_buf(NULL, sizeof src_b, &ok_sp, dst_b) != 0);
    CHECK(rb_copy_buf(src_b, sizeof src_b, NULL, dst_b) != 0);
    CHECK(rb_copy_buf(src_b, sizeof src_b, &ok_sp, NULL) != 0);
    ReadSpan wrap_sp = {UINT64_MAX - 4u, 16u, 1u};
    CHECK(rb_copy_buf(src_b, UINT64_MAX, &wrap_sp, dst_b) != 0);
    ReadSpan huge_sp = {(uint64_t)SIZE_MAX, 8u, 1u};
    CHECK(rb_copy_buf(src_b, UINT64_MAX, &huge_sp, dst_b) != 0);

    /* 2. Build a 550,000-point WM (wm_bits=4 -> 20 chunks/level) for 10 noncontiguous spans! */
    const uint64_t n = 550000u;
    const uint64_t chk_span = (uint64_t)WM_CHUNK_LINES * WM_LINE_BITS; /* 28,672 */
    uint16_t *bkt = malloc((size_t)n * sizeof *bkt);
    CHECK(bkt != NULL);
    FILE *spool = tmpfile();
    FILE *wmf = tmpfile();
    CHECK(spool != NULL && wmf != NULL);
    for (uint64_t i = 0u; i < n; i++) {
        uint16_t v = (uint16_t)((i * 13u + (i >> 7)) & 15u);
        bkt[i] = v;
        unsigned char le[2] = {(unsigned char)(v & 0xFFu), (unsigned char)(v >> 8)};
        CHECK(fwrite(le, 1, 2, spool) == 2u);
    }
    CHECK(fflush(spool) == 0 && fseeko(spool, 0, SEEK_SET) == 0);
    struct wm_params params = {.t_min = 1700000000,
                               .t_max = 1700000000 + 15 * 60,
                               .t_epoch = 1700000000,
                               .t_step = 60u,
                               .wm_bits = 4u,
                               .max_bucket = 15u};
    uint64_t wm_bytes = 0u;
    uint32_t wm_crc = 0u;
    CHECK(wm_write_section(wmf, spool, n, &params, NULL, 64u << 20, NULL, &wm_bytes, &wm_crc) == BUILD_OK);
    fclose(spool);

    size_t wm_sz = 0u;
    unsigned char *wm_raw = slurp_file(wmf, &wm_sz);
    CHECK(wm_raw != NULL && (uint64_t)wm_sz == wm_bytes);

    /* 10 separated intervals landing in chunks 0,2,4,6,8,10,12,14,16,18..19 (last ends at sentinel n). */
    struct wm_interval ivs[10];
    uint64_t want[10] = {0};
    for (size_t k = 0u; k < 10u; k++) {
        uint64_t a = (uint64_t)(k * 2u) * chk_span + 100u;
        uint64_t b = (k == 9u) ? n : (a + 500u);
        ivs[k] = (struct wm_interval){a, b};
        uint64_t cnt = 0u;
        for (uint64_t p = a; p < b; p++) {
            if (bkt[p] >= 3u && bkt[p] <= 11u)
                cnt++;
        }
        want[k] = cnt;
    }

    struct blkcache *cache = blkcache_new(16u);
    CHECK(cache != NULL);
    struct wm_index *wm = NULL;
    CHECK(wm_open(fileno(wmf), NULL, wm_bytes, n, 0u, wm_bytes, params.t_epoch, params.t_step, params.wm_bits,
                  wm_crc, &wm) == TILEFILE_OK);
    wm_set_cache(wm, cache, 101u);

    /* 2a. Cold 10-span query: MUST trigger multi-span ReadBatch (RB_MAX=8 + remaining spans + tail)! */
    struct wm_cursor *c = wm_cursor_new(wm);
    CHECK(c != NULL);
    uint64_t got[10] = {0};
    wm_cursor_reset_stats(c);
    CHECK(wm_range_count_many(c, ivs, 10u, 3u, 11u, got) == 0);
    CHECK(memcmp(got, want, sizeof want) == 0);
    CHECK(wm_cursor_multi_span_batches(c) >= 1u);
    CHECK(wm_cursor_io_reads(c) >= 10u);

    /* 2b. Warm repeat: 0 demand reads & 0 multi-span batches! */
    wm_cursor_reset_stats(c);
    memset(got, 0, sizeof got);
    CHECK(wm_range_count_many(c, ivs, 10u, 3u, 11u, got) == 0);
    CHECK(memcmp(got, want, sizeof want) == 0);
    CHECK(wm_cursor_io_reads(c) == 0u);
    CHECK(wm_cursor_multi_span_batches(c) == 0u);

    /* 2c. Hit fence: purge, warm chunk 6 only, then query all 10 intervals -> splits batch around chunk 6! */
    blkcache_purge(cache, 101u);
    wm_cursor_free(c);
    c = wm_cursor_new(wm);
    CHECK(c != NULL);
    uint64_t single_cnt = 0u;
    CHECK(wm_range_count(c, ivs[3].a, ivs[3].b, 3u, 11u, &single_cnt) == 0);
    CHECK(single_cnt == want[3]);
    wm_cursor_reset_stats(c);
    memset(got, 0, sizeof got);
    CHECK(wm_range_count_many(c, ivs, 10u, 3u, 11u, got) == 0);
    CHECK(memcmp(got, want, sizeof want) == 0);
    CHECK(wm_cursor_multi_span_batches(c) >= 2u);

    /* 2d. Epoch rotation on the SAME reused cursor with 16 MiB lvl_pin active!
     *     Warm chunk 0 twice on epoch 101 so chunk 0 is pinned in c->lvl_pin[0][0], rotate
     *     101 -> 102 WITHOUT freeing c, and assert a single-level [0, 7] query on chunk 0
     *     MUST re-read from disk (io_reads == 1u, NOT 0u from stale lvl_pin)! */
    {
        uint64_t pin_cnt = 0u;
        CHECK(wm_range_count(c, ivs[0].a, ivs[0].b, 0u, 7u, &pin_cnt) == 0);
        CHECK(wm_range_count(c, ivs[0].a, ivs[0].b, 0u, 7u, &pin_cnt) == 0); /* hits cache -> pins lvl_pin[0][0] */
        wm_set_dataset_id(wm, 102u);
        wm_cursor_reset_stats(c);
        CHECK(wm_range_count(c, ivs[0].a, ivs[0].b, 0u, 7u, &pin_cnt) == 0);
        CHECK(wm_cursor_io_reads(c) == 1u);
    }
    wm_cursor_reset_stats(c);
    memset(got, 0, sizeof got);
    CHECK(wm_range_count_many(c, ivs, 10u, 3u, 11u, got) == 0);
    CHECK(memcmp(got, want, sizeof want) == 0);
    CHECK(wm_cursor_io_reads(c) >= 9u);
    CHECK(wm_cursor_multi_span_batches(c) >= 1u);

    /* Bypass cache mode on the SAME reused cursor MUST unpin lvl_pin, read from disk, and skip ReadBatch. */
    wm_set_bypass_cache(wm, 1);
    wm_cursor_reset_stats(c);
    memset(got, 0, sizeof got);
    CHECK(wm_range_count_many(c, ivs, 10u, 3u, 11u, got) == 0);
    CHECK(memcmp(got, want, sizeof want) == 0);
    CHECK(wm_cursor_io_reads(c) >= 10u);
    CHECK(wm_cursor_multi_span_batches(c) == 0u);
    wm_set_bypass_cache(wm, 0);

    /* Stale error reset before NULL-arg validation in wm_range_count & wm_histogram_window:
     * seed WM_E_ARG/WM_E_CORRUPT on a bad call first (tested via corrupt handle below too). */
    CHECK(wm_range_count(c, 0u, 10u, 0u, 1u, NULL) != 0 && wm_cursor_error(c) == WM_E_ARG);
    CHECK(wm_histogram_window(c, ivs, 1u, 1u, 0u, 2u, NULL) != 0 && wm_cursor_error(c) == WM_E_ARG);

    wm_cursor_free(c);
    wm_close(wm);

    /* 2e. Buffer-mode multi-span ReadBatch parity! */
    struct wm_index *wm_buf = NULL;
    CHECK(wm_open(-1, wm_raw, wm_bytes, n, 0u, wm_bytes, params.t_epoch, params.t_step, params.wm_bits, wm_crc,
                  &wm_buf) == TILEFILE_OK);
    wm_set_cache(wm_buf, cache, 103u);
    c = wm_cursor_new(wm_buf);
    CHECK(c != NULL);
    wm_cursor_reset_stats(c);
    CHECK(wm_range_count_many(c, ivs, 10u, 3u, 11u, got) == 0);
    CHECK(memcmp(got, want, sizeof want) == 0);
    CHECK(wm_cursor_multi_span_batches(c) >= 1u);
    wm_cursor_free(c);
    wm_close(wm_buf);

    /* 2f. Mid-batch CRC corruption (span 4 = chunk 8 of level 0): MUST fail closed & stop later reads! */
    unsigned char *corrupt_raw = malloc(wm_sz);
    CHECK(corrupt_raw != NULL);
    memcpy(corrupt_raw, wm_raw, wm_sz);
    uint64_t lpl = n / WM_LINE_BITS + 1u;
    uint64_t cpl = (lpl + WM_CHUNK_LINES - 1u) / WM_CHUNK_LINES;
    size_t chk8_off = WM_HEADER_SIZE + (size_t)(8u * WM_CHUNK_LINES * WM_LINE_BYTES);
    corrupt_raw[chk8_off + 12u] ^= 0x55u;
    CHECK(wm_open(-1, corrupt_raw, wm_bytes, n, 0u, wm_bytes, params.t_epoch, params.t_step, params.wm_bits, wm_crc,
                  &wm_buf) == TILEFILE_OK);
    wm_set_cache(wm_buf, cache, 104u);
    c = wm_cursor_new(wm_buf);
    CHECK(c != NULL);
    wm_cursor_reset_stats(c);
    CHECK(wm_range_count_many(c, ivs, 10u, 3u, 11u, got) != 0);
    CHECK(wm_cursor_error(c) == WM_E_CORRUPT);
    CHECK(wm_cursor_io_reads(c) == 5u); /* stopped right at span 4 (chunks 0,2,4,6,8); NEVER read 10,12,14! */
    /* Reusing c after WM_E_CORRUPT with NULL out MUST reset c->err to WM_E_ARG (not stay WM_E_CORRUPT)! */
    CHECK(wm_range_count(c, 0u, 10u, 0u, 1u, NULL) != 0 && wm_cursor_error(c) == WM_E_ARG);
    CHECK(wm_range_count_many(c, ivs, 10u, 3u, 11u, got) != 0 && wm_cursor_error(c) == WM_E_CORRUPT);
    CHECK(wm_histogram_window(c, ivs, 1u, 1u, 0u, 2u, NULL) != 0 && wm_cursor_error(c) == WM_E_ARG);
    wm_cursor_free(c);
    wm_close(wm_buf);

    /* 2g. Mid-batch FORGED valid CRC with corrupted interior prefix1 on span 4 -> caught & stopped! */
    memcpy(corrupt_raw, wm_raw, wm_sz);
    uint64_t p1 = load_le64(corrupt_raw + chk8_off + WM_LINE_BYTES);
    store_le64(corrupt_raw + chk8_off + WM_LINE_BYTES, p1 + 1u);
    uint64_t crc_off = WM_HEADER_SIZE + (uint64_t)params.wm_bits * lpl * WM_LINE_BYTES;
    uint32_t new_cc = crc32_all(corrupt_raw + chk8_off, WM_CHUNK_LINES * WM_LINE_BYTES);
    store_le32(corrupt_raw + crc_off + 8u * 4u, new_cc);
    uint32_t new_sec_crc = crc32_all(corrupt_raw, WM_HEADER_SIZE);
    new_sec_crc = (uint32_t)crc32(new_sec_crc, corrupt_raw + crc_off, (uInt)((uint64_t)params.wm_bits * cpl * 6u));
    CHECK(wm_open(-1, corrupt_raw, wm_bytes, n, 0u, wm_bytes, params.t_epoch, params.t_step, params.wm_bits,
                  new_sec_crc, &wm_buf) == TILEFILE_OK);
    wm_set_cache(wm_buf, cache, 105u);
    c = wm_cursor_new(wm_buf);
    CHECK(c != NULL);
    wm_cursor_reset_stats(c);
    CHECK(wm_range_count_many(c, ivs, 10u, 3u, 11u, got) != 0);
    CHECK(wm_cursor_error(c) == WM_E_CORRUPT);
    CHECK(wm_cursor_io_reads(c) == 5u);
    wm_cursor_free(c);
    wm_close(wm_buf);

    /* 2h. The header's tables say of chunk 0 that it has a 1-bit less than it has, and of chunk 1 that it has one more; chunk 1's own running counts
     *     fit that, and all checksums are right. Whoever reads chunk 0 alone must notice: a rank there and one in chunk 1 wouldn't fit each other. */
    memcpy(corrupt_raw, wm_raw, wm_sz);
    unsigned char *const ones = corrupt_raw + crc_off + (uint64_t)params.wm_bits * cpl * 4u, *const chk1 = corrupt_raw + WM_HEADER_SIZE + WM_CHUNK_LINES * WM_LINE_BYTES;
    store_le16(ones, (uint16_t)((ones[0] | ones[1] << 8) - 1));
    store_le16(ones + 2, (uint16_t)((ones[2] | ones[3] << 8) + 1));
    for (size_t ln = 0u; ln < WM_CHUNK_LINES; ln++)
        store_le64(chk1 + ln * WM_LINE_BYTES, load_le64(chk1 + ln * WM_LINE_BYTES) - 1u);
    store_le32(corrupt_raw + crc_off + 4u, crc32_all(chk1, WM_CHUNK_LINES * WM_LINE_BYTES));
    new_sec_crc = crc32_all(corrupt_raw, WM_HEADER_SIZE);
    new_sec_crc = (uint32_t)crc32(new_sec_crc, corrupt_raw + crc_off, (uInt)((uint64_t)params.wm_bits * cpl * 6u));
    CHECK(wm_open(-1, corrupt_raw, wm_bytes, n, 0u, wm_bytes, params.t_epoch, params.t_step, params.wm_bits, new_sec_crc, &wm_buf) == TILEFILE_OK);
    for (uint64_t chk = 0u; chk < 6u; chk++) { /* with the cache and without; the third pair: a count that reads both chunks at once */
        wm_set_cache(wm_buf, chk % 2u == 0u ? cache : NULL, 106u + chk);
        c = wm_cursor_new(wm_buf);
        CHECK(c != NULL);
        const uint64_t a = chk / 2u == 1u ? chk_span + 100u : 100u, b = chk / 2u == 0u ? 600u : chk_span + 600u;
        CHECK(wm_range_count(c, a, b, 0u, 7u, &single_cnt) != 0 && wm_cursor_error(c) == WM_E_CORRUPT);
        wm_cursor_free(c);
    }
    wm_close(wm_buf);
    free(corrupt_raw);
    free(wm_raw);
    fclose(wmf);
    free(bkt);

    /* 3. Byte-cap RB_FULL carry + carried hit fence (2,100,000 pts, wm_bits=2 -> 74 chunks/level):
     *    span 0 covers 50 chunks (200 KiB), gap 2 chunks, span 1 covers 20 chunks (80 KiB -> 280 KiB > 256 KiB)! */
    const uint64_t n2 = 2100000u;
    FILE *spool2 = tmpfile();
    FILE *wmf2 = tmpfile();
    CHECK(spool2 != NULL && wmf2 != NULL);
    unsigned char blk[4096];
    uint64_t written = 0u;
    while (written < n2) {
        size_t take = (n2 - written) > 2048u ? 2048u : (size_t)(n2 - written);
        for (size_t i = 0u; i < take; i++) {
            uint16_t v = (uint16_t)(((written + i) * 3u + ((written + i) >> 5)) & 3u);
            blk[2u * i] = (unsigned char)v;
            blk[2u * i + 1u] = 0u;
        }
        CHECK(fwrite(blk, 1, take * 2u, spool2) == take * 2u);
        written += take;
    }
    CHECK(fflush(spool2) == 0 && fseeko(spool2, 0, SEEK_SET) == 0);
    struct wm_params p2 = {.t_min = 1700000000,
                           .t_max = 1700000000 + 3 * 60,
                           .t_epoch = 1700000000,
                           .t_step = 60u,
                           .wm_bits = 2u,
                           .max_bucket = 3u};
    uint64_t wm2_bytes = 0u;
    uint32_t wm2_crc = 0u;
    CHECK(wm_write_section(wmf2, spool2, n2, &p2, NULL, 64u << 20, NULL, &wm2_bytes, &wm2_crc) == BUILD_OK);
    fclose(spool2);

    struct wm_index *wm2 = NULL;
    CHECK(wm_open(fileno(wmf2), NULL, wm2_bytes, n2, 0u, wm2_bytes, p2.t_epoch, p2.t_step, p2.wm_bits, wm2_crc,
                  &wm2) == TILEFILE_OK);
    /* Build 71 intervals whose endpoints span nearly full chunks so consecutive chunks stay within
     * WM_GAP_LINES (<= 8 lines): chunks 0..49 coalesce into ONE 200 KiB span, gap of 2 chunks (50..51),
     * chunks 52..71 coalesce into ONE 80 KiB span (200 + 80 = 280 KiB > 256 KiB WM_IO_MAX -> RB_FULL
     * byte-cap carry!), followed by pre-warmed chunk 72 (so the carried span ALSO carries a hit fence!). */
    struct wm_interval iv2[71];
    size_t m2 = 0u;
    for (uint64_t ch = 0u; ch < 50u; ch++)
        iv2[m2++] = (struct wm_interval){ch * chk_span + 10u, (ch + 1u) * chk_span - 10u};
    for (uint64_t ch = 52u; ch < 72u; ch++)
        iv2[m2++] = (struct wm_interval){ch * chk_span + 10u, (ch + 1u) * chk_span - 10u};
    iv2[m2++] = (struct wm_interval){72u * chk_span + 10u, 72u * chk_span + 200u};
    CHECK(m2 == 71u);

    uint64_t ref2[71] = {0}, got2[71] = {0};
    struct wm_cursor *c2 = wm_cursor_new(wm2);
    CHECK(c2 != NULL);
    /* Oracle via uncached path: [0, 1] on wm_bits=2 touches level 0 ONLY (exact 2-read proof!) */
    CHECK(wm_range_count_many(c2, iv2, m2, 0u, 1u, ref2) == 0);
    /* Cached path: pre-warm chunk 72 so the carried 80 KiB span ALSO carries a hit fence! */
    wm_set_cache(wm2, cache, 106u);
    uint64_t w72 = 0u;
    CHECK(wm_range_count(c2, iv2[70].a, iv2[70].b, 0u, 1u, &w72) == 0);
    CHECK(w72 == ref2[70]);
    wm_cursor_reset_stats(c2);
    CHECK(wm_range_count_many(c2, iv2, m2, 0u, 1u, got2) == 0);
    CHECK(memcmp(got2, ref2, sizeof ref2) == 0);
    /* Exact non-vacuity proof: 200 KiB + 80 KiB > 256 KiB triggers 1 byte-cap carry AND
     * level 0 issues EXACTLY 2 demand reads (chunks 0..49 and 52..71; chunk 72 served from cache)! */
    CHECK(wm_cursor_byte_cap_carries(c2) == 1u);
    CHECK(wm_cursor_io_reads(c2) == 2u);
    /* Also cross-check full 2-level dual-path [1, 2] against uncached oracle! */
    wm_set_cache(wm2, NULL, 106u);
    CHECK(wm_range_count_many(c2, iv2, m2, 1u, 2u, ref2) == 0);
    wm_set_cache(wm2, cache, 107u);
    CHECK(wm_range_count_many(c2, iv2, m2, 1u, 2u, got2) == 0);
    CHECK(memcmp(got2, ref2, sizeof ref2) == 0);

    wm_cursor_free(c2);
    wm_close(wm2);
    fclose(wmf2);
    blkcache_free(cache);
}

/* Intel's and AMD's first processors with 64 bits can't count bits by themselves: the same questions once more in the way that they are asked there.
 * (Elsewhere there is only one way.) */
static void the_index_is_right_without_the_instruction_that_counts_bits(void)
{
    const int asks = wm_has_hw_popcnt();
    wm_set_sw_popcnt_for_test(1);
    if (wm_has_hw_popcnt() != asks) {
        wm_roundtrip_boundaries_and_random_queries_match_linear_scan();
        cached_gpt2_wm_parity_explain_corrupt_and_1mib_stress();
        wm_batch_total_and_partition_edge_cases_match_oracle();
        wm_histogram_window_matches_brute_force_and_refuses_points_outside();
        wm_extract_many_matches_the_points();
    }
    wm_set_sw_popcnt_for_test(0);
}

const struct check_case wm_cases[] = {
    {"wm_popcount_dispatch_matches_scalar_swar",
     "broken x86-64 popcnt dispatch, wrong SWAR bitmask, untested software fallback, unsafe error sanitization, or a data race when threads first ask which popcount the CPU has (step 24)",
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
     "multi-run timed build diverging from single-run, 1M+ dense pyramid timed render differing from brute-force pixel counts, concurrent shared-dataset races, lost WM error detail, or timed box count/export disagreeing with linear scan (step 21/24/26)",
     timed_gpt2_render_area_and_export_match_brute_force_oracle},
    {"concurrent_shared_gpt2_and_wm_readers_are_race_free",
     "data races on sb_verified/pidx_verified/pidx_cuts_verified atomic bitsets over shared pread fds, zoom-1 count mismatch, cursor aliasing, or thread-local error races across concurrent .gpt2/WM readers under ThreadSanitizer (step 24/26)",
     concurrent_shared_gpt2_and_wm_readers_are_race_free},
    {"cached_gpt2_wm_parity_explain_corrupt_and_1mib_stress",
     "checked-data cache diverging from uncached results, failing to hit bytes_crc==0/chunk_reads==0 on warm repeats, admitting corrupt blocks on cold bit-flips, or racing under 8-worker 1 MiB shared cache contention (step 25)",
     cached_gpt2_wm_parity_explain_corrupt_and_1mib_stress},
    {"wm_batch_total_and_partition_edge_cases_match_oracle",
     "empty-interval dropping, touching-interval merging, trailing-zero early exit (last_one_level), Kernel B wpfx rank evaluation, or deep last-level chunk corruption mishandled across cached and uncached WM batch/total/partition calls (step 26)",
     wm_batch_total_and_partition_edge_cases_match_oracle},
    {"timed_bbox_10000_case_differential_fuzz_zero_extracts",
     "coalesced timed /count edge-leaf run collection, 64-key scan boundary state, Morton spread check, batch flush, UINT32_MAX corners, or lo==hi single-bucket filter disagreeing with brute force or invoking wm_extract (step 26)",
     timed_bbox_10000_case_differential_fuzz_zero_extracts},
    {"timed_pyramid_solver_adaptive_and_cut_corruption_rejected",
     "missing tile_lo offset on z>=1 dense pyramid tiles, direct 1x1 or 4x4->1x1 adaptive solver bug, forged sum-preserving 5+5->6+4 pyramid redistribution slipping past cold or post-untimed-warm verify_pyr_pixel_cuts, or corrupt superblock skipped on empty-window/sparse timed tiles (step 26)",
     timed_pyramid_solver_adaptive_and_cut_corruption_rejected},
    {"wm_extract_many_matches_the_points",
     "a row with another row's time, a row in the time window taken for one outside, or a time read from a damaged part (step 43)",
     wm_extract_many_matches_the_points},
    {"wm_window_up_to_the_last_bucket_has_one_border",
     "the last seven days counted without the last bucket's points, or their end looked for in every level though nothing is later: a request each in the browser reader (step 45)",
     wm_window_up_to_the_last_bucket_has_one_border},
    {"wm_walks_go_by_the_pieces_sizes",
     "a price for counting spans by the index that goes by the average piece: with one large one and many small ones it was 8 times too high, and the slower way was taken (step 50)",
     wm_walks_go_by_the_pieces_sizes},
    {"wm_extract_spans_reads_little_and_says_how_much",
     "a question about weeks that follows each point down to its minute, spans that begin elsewhere counted as if they began with the file, or an estimate that lets a question run for minutes (step 50)",
     wm_extract_spans_reads_little_and_says_how_much},
    {"wm_extract_many_has_a_limit",
     "more points than there is room for (step 43)",
     wm_extract_many_has_a_limit},
    {"wm_order_many_matches_sorting",
     "a time quantile one point too early or late, equal times or questions answered differently, a bucket number whose last bits are zero counted one level too early, or questions lost when they need several walks (step 43)",
     wm_order_many_matches_sorting},
    {"wm_histogram_window_matches_brute_force_and_refuses_points_outside",
     "a histogram of a segment that starts inside its slot shifted by a bin, points outside the asked window dropped or counted elsewhere, or a node limit too small for a window's levels (step 41)",
     wm_histogram_window_matches_brute_force_and_refuses_points_outside},
    {"wm_histogram_window_all_depths_bit_order_boundaries_and_corrupt",
     "physical-vs-logical MSB prefix bit swap in wm_histogram_window, line/chunk/WM_HIST_NODE_CAP slice boundary bugs across wm_bits 1..16 and depth 1..8, or bad args/corrupt chunks mutating caller counts[] (step 28)",
     wm_histogram_window_all_depths_bit_order_boundaries_and_corrupt},
    {"area_histogram_matches_oracle_trims_bins_flushes_batches_and_is_thread_safe",
     "wrong bin trimming past max_bucket, sum(counts) != /count, multi-batch edge-leaf flush loss, untimed/bad-bins acceptance, corrupt WM bypass, or TSan cursor race in area_histogram_checked (step 28)",
     area_histogram_matches_oracle_trims_bins_flushes_batches_and_is_thread_safe},
    {"wm_read_batch_spans_carry_hit_fence_generation_and_corrupt",
     "ReadBatch rb_push/rb_copy_buf overflow or overlap bug, scalar fallback skipping multi-span ReadBatch, broken 9th-run or byte-cap carry across WM_IO_MAX, wrong hit-fence handling, stale cache epoch after rotation, or mid-batch CRC/prefix1 corruption failing to halt remaining demand reads (step 35)",
     wm_read_batch_spans_carry_hit_fence_generation_and_corrupt},
    {"the_index_is_right_without_the_instruction_that_counts_bits",
     "wrong numbers on processors without POPCNT, the first ones with 64 bits, which no machine that runs these tests is (step 47)",
     the_index_is_right_without_the_instruction_that_counts_bits},
};
const size_t wm_cases_count = sizeof wm_cases / sizeof wm_cases[0];
