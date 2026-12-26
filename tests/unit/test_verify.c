/* test_verify.c: unit tests for streaming O(1)-RAM v1/v2 integrity verifier (DESIGN §12.9, step 29).
 * Covers exhaustive single-bit flips with exact section attribution, CRC-repaired semantic attacks
 * (pyramid swaps, missing dense tiles, WM extrema/tail bits), fingerprint parity, unfinished placeholders,
 * and v1 sortedness + legacy 1% view-box compatibility. */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "build.h"
#include "check.h"
#include "for64.h"
#include "geo.h"
#include "gpt2.h"
#include "import.h"
#include "tilefile.h"
#include "verify.h"
#include "wm.h"

static uint32_t le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t le64(const unsigned char *p)
{
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

static void put32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

static void put64(unsigned char *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

static FILE *test_open_tmp(void *ctx)
{
    (void)ctx;
    return tmpfile();
}

static unsigned char *read_entire_stream(FILE *f, size_t *len_out)
{
    if (fseeko(f, 0, SEEK_END) != 0)
        return NULL;
    off_t sz = ftello(f);
    if (sz < 0)
        return NULL;
    if (fseeko(f, 0, SEEK_SET) != 0)
        return NULL;
    unsigned char *buf = malloc((size_t)sz + 1u);
    if (buf == NULL)
        return NULL;
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        return NULL;
    }
    *len_out = (size_t)sz;
    return buf;
}

/* Builds a v1 .gpt or v2 .gpt2 (untimed or timed) in memory via the real build pipeline. */
static unsigned char *build_mem(const uint64_t *codes, const int64_t *ts, size_t n, struct build_finish_opts opts, size_t *len_out)
{
    FILE *in = tmpfile();
    FILE *runs = tmpfile();
    FILE *out = tmpfile();
    if (in == NULL || runs == NULL || out == NULL) {
        if (in)
            fclose(in);
        if (runs)
            fclose(runs);
        if (out)
            fclose(out);
        return NULL;
    }
    if (ts != NULL) {
        unsigned char thdr[IMPORT_TIMED_HEADER_SIZE];
        import_encode_timed_header(thdr, (uint64_t)n);
        if (fwrite(thdr, 1, sizeof thdr, in) != sizeof thdr)
            goto fail;
        for (size_t i = 0u; i < n; i++) {
            unsigned char rec[16];
            put64(rec, codes[i]);
            put64(rec + 8, (uint64_t)ts[i]);
            if (fwrite(rec, 1, sizeof rec, in) != sizeof rec)
                goto fail;
        }
    } else {
        for (size_t i = 0u; i < n; i++) {
            unsigned char rec[8];
            put64(rec, codes[i]);
            if (fwrite(rec, 1, sizeof rec, in) != sizeof rec)
                goto fail;
        }
    }
    if (fflush(in) != 0 || fseeko(in, 0, SEEK_SET) != 0)
        goto fail;

    struct build *b = build_start(65536u, runs);
    if (b == NULL)
        goto fail;
    enum build_status st = build_add_mode(b, in, ts != NULL ? 2 : 1);
    struct build_header hdr;
    size_t runs_used = 0u;
    if (st == BUILD_OK) {
        opts.open_tmp = test_open_tmp;
        st = build_finish_opts(b, out, &opts, &hdr, &runs_used);
    }
    build_free(b);
    if (st != BUILD_OK)
        goto fail;
    unsigned char *buf = read_entire_stream(out, len_out);
    fclose(in);
    fclose(runs);
    fclose(out);
    return buf;

fail:
    fclose(in);
    fclose(runs);
    fclose(out);
    return NULL;
}

static unsigned char *build_mem_file(const uint64_t *codes, const int64_t *ts, size_t n, enum build_format fmt,
                                     uint64_t pyr_thresh, uint32_t time_step, size_t *len_out)
{
    return build_mem(codes, ts, n, (struct build_finish_opts){.format = fmt, .pyr_thresh = pyr_thresh, .time_step = time_step}, len_out);
}

static void repair_v2_header_crc(unsigned char *buf)
{
    unsigned char copy[GPT2_HEADER_SIZE];
    memcpy(copy, buf, GPT2_HEADER_SIZE);
    memset(copy + 16, 0, 4);
    uint32_t c = (uint32_t)crc32(0u, copy, GPT2_HEADER_SIZE);
    put32(buf + 16, c);
}

static void repair_all_v2_crcs(unsigned char *buf, size_t size)
{
    uint64_t B = le64(buf + 280);
    uint64_t P = le64(buf + 288);
    uint64_t dir_off = le64(buf + 312);
    uint64_t pidx_off = le64(buf + 320);
    uint32_t flags = le32(buf + 20);

    /* 1. Superblock CRCs -> directory block_crcs */
    uint64_t bo_off = dir_off + B * 8u;
    uint64_t bc_off = bo_off + (B + 1u) * 8u;
    for (uint64_t b = 0u; b < B; b++) {
        uint64_t o0 = le64(buf + bo_off + b * 8u);
        uint64_t o1 = le64(buf + bo_off + (b + 1u) * 8u);
        uint32_t c = (uint32_t)crc32(0u, buf + o0, (uInt)(o1 - o0));
        put32(buf + bc_off + b * 4u, c);
    }
    uint32_t dcrc = (uint32_t)crc32(0u, buf + dir_off, (uInt)(B * 20u + 8u));
    put32(buf + 336, dcrc);

    /* 2. Pyramid blob CRCs -> pidx[].crc32 -> pidx_crc32 */
    for (uint64_t i = 0u; i < P; i++) {
        unsigned char *rec = buf + pidx_off + i * GPT2_PENTRY_WIRE_SIZE;
        uint64_t foff = le64(rec + 8);
        uint32_t clen = le32(rec + 24);
        uint32_t bc = (uint32_t)crc32(0u, buf + foff, (uInt)clen);
        put32(rec + 28, bc);
    }
    uint32_t pcrc = P > 0u ? (uint32_t)crc32(0u, buf + pidx_off, (uInt)(P * GPT2_PENTRY_WIRE_SIZE)) : 0u;
    put32(buf + 340, pcrc);

    /* 3. WM chunk CRCs -> wm_crc32 */
    if ((flags & GPT2_FLAG_WM_TIME) != 0u) {
        uint64_t wm_off = le64(buf + 344);
        uint64_t wm_bytes = le64(buf + 352);
        uint32_t wm_bits = le32(buf + 376);
        uint64_t lpl = le64(buf + wm_off + 24);
        uint64_t cpl = (lpl + WM_CHUNK_LINES - 1u) / WM_CHUNK_LINES;
        uint64_t crc_off = wm_off + WM_HEADER_SIZE + (uint64_t)wm_bits * lpl * WM_LINE_BYTES;
        for (uint32_t d = 0u; d < wm_bits; d++) {
            uint64_t lvl_off = wm_off + WM_HEADER_SIZE + (uint64_t)d * lpl * WM_LINE_BYTES;
            for (uint64_t chk = 0u; chk < cpl; chk++) {
                uint64_t fl = chk * WM_CHUNK_LINES;
                uint64_t nl = lpl - fl < WM_CHUNK_LINES ? lpl - fl : WM_CHUNK_LINES;
                uint32_t cc = (uint32_t)crc32(0u, buf + lvl_off + fl * WM_LINE_BYTES, (uInt)(nl * WM_LINE_BYTES));
                put32(buf + crc_off + ((uint64_t)d * cpl + chk) * 4u, cc);
            }
        }
        uint32_t wc = (uint32_t)crc32(0u, buf + wm_off, WM_HEADER_SIZE);
        wc = (uint32_t)crc32(wc, buf + crc_off, (uInt)(wm_off + wm_bytes - crc_off));
        put32(buf + 372, wc);
    }

    /* 4. Header CRC last */
    (void)size;
    repair_v2_header_crc(buf);
}

static void flip_range_check(unsigned char *buf, size_t size, size_t off_lo, size_t off_hi,
                             const char *expect_sec1, const char *expect_sec2)
{
    for (size_t off = off_lo; off < off_hi; off++) {
        for (unsigned bit = 0u; bit < 8u; bit++) {
            buf[off] ^= (unsigned char)(1u << bit);
            struct verify_result r;
            enum verify_status st = tilefile_verify_buf(buf, size, &r);
            buf[off] ^= (unsigned char)(1u << bit);
            CHECK(st == VERIFY_CORRUPT);
            int sec_ok = strcmp(r.section, expect_sec1) == 0 ||
                         (expect_sec2 != NULL && strcmp(r.section, expect_sec2) == 0);
            CHECK(sec_ok);
        }
    }
}

static void verify_empty_v1_v2_and_fingerprint_parity(void)
{
    size_t len = 0u;
    unsigned char *v1_empty = build_mem_file(NULL, NULL, 0u, BUILD_FORMAT_V1, 0u, 0u, &len);
    CHECK(v1_empty != NULL && len == BUILD_HEADER_SIZE);
    struct verify_result r;
    CHECK(tilefile_verify_buf(v1_empty, len, &r) == VERIFY_OK);
    CHECK(r.format == 1 && r.count == 0u && r.legacy_1pct == 0);
    /* Every bit flip in empty v1 header is rejected (byte 8 bit 0 turns empty v1 into the exact
     * unfinished v1 placeholder, so VERIFY_UNFINISHED is exact there; all other 2,047 bits -> VERIFY_CORRUPT). */
    for (size_t off = 0u; off < len; off++) {
        for (unsigned bit = 0u; bit < 8u; bit++) {
            v1_empty[off] ^= (unsigned char)(1u << bit);
            enum verify_status st = tilefile_verify_buf(v1_empty, len, &r);
            v1_empty[off] ^= (unsigned char)(1u << bit);
            if (off == 8u && bit == 0u)
                CHECK(st == VERIFY_UNFINISHED);
            else
                CHECK(st == VERIFY_CORRUPT);
            CHECK(strcmp(r.section, "header") == 0);
        }
    }
    free(v1_empty);

    unsigned char *v2_empty = build_mem_file(NULL, NULL, 0u, BUILD_FORMAT_V2, 0u, 0u, &len);
    CHECK(v2_empty != NULL && len == 520u);
    CHECK(tilefile_verify_buf(v2_empty, len, &r) == VERIFY_OK);
    CHECK(r.format == 2 && r.count == 0u && r.superblocks == 0u && r.pyramid_tiles == 0u && r.has_time == 0);

    /* Verify exact fingerprint parity against gpt2_open_buf + gpt2_header_fingerprint. */
    struct gpt2_file *g = NULL;
    struct build_header gh;
    CHECK(gpt2_open_buf(v2_empty, len, &g, &gh) == TILEFILE_OK);
    uint64_t fp1 = 0u, fp2 = 0u;
    gpt2_header_fingerprint(g, &fp1, &fp2);
    CHECK_EQ_U64(fp1, r.fp1);
    CHECK_EQ_U64(fp2, r.fp2);
    gpt2_close(g);

    /* Every single bit of empty 520-byte .gpt2 caught (header 0..511, dir 512..519). */
    flip_range_check(v2_empty, len, 0u, 512u, "header", NULL);
    flip_range_check(v2_empty, len, 512u, 520u, "directory", NULL);
    free(v2_empty);

    /* Unfinished placeholders report VERIFY_UNFINISHED; flipped version=2->0 reports VERIFY_CORRUPT. */
    unsigned char ph_v1[BUILD_HEADER_SIZE];
    memset(ph_v1, 0, sizeof ph_v1);
    memcpy(ph_v1, BUILD_MAGIC, 8);
    put32(ph_v1 + 12, BUILD_HEADER_SIZE);
    CHECK(tilefile_verify_buf(ph_v1, sizeof ph_v1, &r) == VERIFY_UNFINISHED);

    unsigned char ph_v2[GPT2_HEADER_SIZE];
    memset(ph_v2, 0, sizeof ph_v2);
    memcpy(ph_v2, GPT2_MAGIC, 8);
    put32(ph_v2 + 12, GPT2_HEADER_SIZE);
    put32(ph_v2 + 264, FOR64_SUPER);
    put32(ph_v2 + 268, FOR64_BLOCK);
    CHECK(tilefile_verify_buf(ph_v2, sizeof ph_v2, &r) == VERIFY_UNFINISHED);
}

static void verify_single_bit_flips_across_every_v2_section(void)
{
    /* Fixture A: 4,500 timed points, pyr_thresh=4096 -> B=2 superblocks, multi-zoom pyramid blobs,
     * non-zero alignment padding (end_pidx % 64 != 0 when pidx_count is odd), and WM with max_bucket=199. */
    const size_t n = 4500u;
    uint64_t *codes = malloc(n * sizeof *codes);
    int64_t *ts = malloc(n * sizeof *ts);
    CHECK(codes != NULL && ts != NULL);
    /* Cluster 4,200 points in one z2 tile (creating dense root z=0, z=1, z=2 -> odd pidx_count=3 so pad=32!)
     * plus 300 spread points. */
    for (size_t i = 0u; i < n; i++) {
        uint32_t x, y;
        if (i < 4200u) {
            x = UINT32_C(0x10000000) + (uint32_t)((i * 7919u) & 0x00FFFFFFu);
            y = UINT32_C(0x10000000) + (uint32_t)((i * 6271u) & 0x00FFFFFFu);
        } else {
            x = UINT32_C(0xC0000000) + (uint32_t)((i * 104729u) & 0x1FFFFFFFu);
            y = UINT32_C(0x90000000) + (uint32_t)((i * 8191u) & 0x1FFFFFFFu);
        }
        codes[i] = geo_code(x, y);
        ts[i] = INT64_C(1700000000) + (int64_t)((i % 200u) * 60u);
    }

    size_t size = 0u;
    unsigned char *buf = build_mem_file(codes, ts, n, BUILD_FORMAT_V2, 4096u, 60u, &size);
    CHECK(buf != NULL && size > GPT2_HEADER_SIZE);

    struct verify_result r;
    CHECK(tilefile_verify_buf(buf, size, &r) == VERIFY_OK);
    CHECK(r.format == 2 && r.count == n && r.superblocks == 2u && r.pyramid_tiles >= 3u && r.has_time == 1 &&
          r.wm_bits == 8u);

    /* Exact fingerprint parity vs gpt2_open_buf. */
    struct gpt2_file *g = NULL;
    struct build_header gh;
    CHECK(gpt2_open_buf(buf, size, &g, &gh) == TILEFILE_OK);
    uint64_t fp1 = 0u, fp2 = 0u;
    gpt2_header_fingerprint(g, &fp1, &fp2);
    CHECK_EQ_U64(fp1, r.fp1);
    CHECK_EQ_U64(fp2, r.fp2);
    gpt2_close(g);

    uint64_t pyr_off = le64(buf + 304);
    uint64_t dir_off = le64(buf + 312);
    uint64_t pidx_off = le64(buf + 320);
    uint64_t pidx_cnt = le64(buf + 288);
    uint64_t end_pidx = pidx_off + pidx_cnt * GPT2_PENTRY_WIRE_SIZE;
    uint64_t wm_off = le64(buf + 344);
    uint64_t wm_bytes = le64(buf + 352);
    uint64_t lpl = le64(buf + wm_off + 24);
    uint64_t crc_off = wm_off + WM_HEADER_SIZE + (uint64_t)r.wm_bits * lpl * WM_LINE_BYTES;
    CHECK(wm_off > end_pidx); /* guarantees non-zero alignment padding bytes are exercised */

    int exhaustive = getenv("GPSTILES_VERIFY_EXHAUSTIVE") != NULL && getenv("GPSTILES_VERIFY_EXHAUSTIVE")[0] == '1';

    /* 1. Header (every single bit of bytes 0..511, including version=2 -> version=0 bit flip!). */
    flip_range_check(buf, size, 0u, GPT2_HEADER_SIZE, "header", NULL);
    /* 2. Directory (every single bit of first_keys, block_offs, block_crcs). */
    flip_range_check(buf, size, (size_t)dir_off, (size_t)pidx_off, "directory", NULL);
    /* 3. Pyramid index (every single bit). */
    flip_range_check(buf, size, (size_t)pidx_off, (size_t)end_pidx, "pyramid_index", NULL);
    /* 4. Zero alignment padding between pidx and wm_off (every single bit). */
    flip_range_check(buf, size, (size_t)end_pidx, (size_t)wm_off, "padding", NULL);
    /* 5. WM header (192 B) and WM tables (chunk_crcs + chunk_ones) — every single bit. */
    flip_range_check(buf, size, (size_t)wm_off, (size_t)(wm_off + WM_HEADER_SIZE), "wm_header", "wm_table");
    flip_range_check(buf, size, (size_t)crc_off, (size_t)(wm_off + wm_bytes), "wm_table", NULL);

    /* 6. Superblocks, pyramid blobs, WM chunks: full range if exhaustive, else full first section + last bytes. */
    if (exhaustive) {
        flip_range_check(buf, size, GPT2_HEADER_SIZE, (size_t)pyr_off, "superblock", NULL);
        flip_range_check(buf, size, (size_t)pyr_off, (size_t)dir_off, "pyramid_blob", NULL);
        flip_range_check(buf, size, (size_t)(wm_off + WM_HEADER_SIZE), (size_t)crc_off, "wm_chunk", NULL);
    } else {
        uint64_t sb0_end = le64(buf + dir_off + 2u * 8u + 8u);
        size_t sb_sample = (size_t)(sb0_end - GPT2_HEADER_SIZE);
        if (sb_sample > 256u)
            sb_sample = 256u;
        flip_range_check(buf, size, GPT2_HEADER_SIZE, GPT2_HEADER_SIZE + sb_sample, "superblock", NULL);
        flip_range_check(buf, size, (size_t)pyr_off - 16u, (size_t)pyr_off, "superblock", NULL);

        size_t pyr_sample = (size_t)(dir_off - pyr_off);
        if (pyr_sample > 256u)
            pyr_sample = 256u;
        flip_range_check(buf, size, (size_t)pyr_off, (size_t)pyr_off + pyr_sample, "pyramid_blob", NULL);
        flip_range_check(buf, size, (size_t)dir_off - 16u, (size_t)dir_off, "pyramid_blob", NULL);

        flip_range_check(buf, size, (size_t)(wm_off + WM_HEADER_SIZE), (size_t)(wm_off + WM_HEADER_SIZE + 256u),
                         "wm_chunk", NULL);
        flip_range_check(buf, size, (size_t)(crc_off - 64u), (size_t)crc_off, "wm_chunk", NULL);
    }

    free(buf);
    free(codes);
    free(ts);

    /* Fixture B: N = 4480 (exact multiple of 448 -> forces all-zero WM sentinel line!) */
    const size_t n2 = 4480u;
    uint64_t *c2 = malloc(n2 * sizeof *c2);
    int64_t *t2 = malloc(n2 * sizeof *t2);
    CHECK(c2 != NULL && t2 != NULL);
    for (size_t i = 0u; i < n2; i++) {
        c2[i] = geo_code((uint32_t)(i * 100000u), (uint32_t)(i * 50000u));
        t2[i] = INT64_C(1700000000) + (int64_t)((i % 3u) * 10u);
    }
    size_t s2 = 0u;
    unsigned char *b2 = build_mem_file(c2, t2, n2, BUILD_FORMAT_V2, 4096u, 10u, &s2);
    CHECK(b2 != NULL && tilefile_verify_buf(b2, s2, &r) == VERIFY_OK);
    uint64_t wm2_off = le64(b2 + 344);
    uint64_t lpl2 = le64(b2 + wm2_off + 24);
    CHECK_EQ_U64(n2 / WM_LINE_BITS + 1u, lpl2);
    /* Flip every bit of the all-zero sentinel line (last 64 B of level 0), BOTH raw AND CRC-repaired! */
    uint64_t sent_off = wm2_off + WM_HEADER_SIZE + (lpl2 - 1u) * WM_LINE_BYTES;
    flip_range_check(b2, s2, (size_t)sent_off, (size_t)(sent_off + WM_LINE_BYTES), "wm_chunk", NULL);
    /* CRC-repaired non-zero bit in sentinel line word 0 MUST STILL be caught structurally! */
    b2[sent_off + 8u] ^= 0x01u;
    repair_all_v2_crcs(b2, s2);
    CHECK(tilefile_verify_buf(b2, s2, &r) == VERIFY_CORRUPT);
    CHECK(strcmp(r.section, "wm_chunk") == 0);
    free(b2);
    free(c2);
    free(t2);
}

static void verify_catches_crc_repaired_semantic_forgeries(void)
{
    /* Build a timed .gpt2 with 4,200 points across two adjacent pixels in root z=0, buckets in {0, 1, 2}
     * (wm_bits = 2, max_bucket = 2 < 3 = domain_max). */
    const size_t n = 4200u;
    uint64_t *codes = malloc(n * sizeof *codes);
    int64_t *ts = malloc(n * sizeof *ts);
    CHECK(codes != NULL && ts != NULL);
    for (size_t i = 0u; i < n; i++) {
        /* Cell 0 gets 2,100 points, cell 1 gets 2,100 points at z=0. */
        uint64_t c = (i < 2100u) ? UINT64_C(0) : (UINT64_C(1) << 48);
        codes[i] = c | (uint64_t)i;
        ts[i] = INT64_C(1700000000) + (int64_t)((i % 3u) * 10u);
    }
    size_t size = 0u;
    unsigned char *orig = build_mem_file(codes, ts, n, BUILD_FORMAT_V2, 4096u, 10u, &size);
    CHECK(orig != NULL);
    struct verify_result r;
    CHECK(tilefile_verify_buf(orig, size, &r) == VERIFY_OK);

    /* Attack 1: CRC-repaired +1/-1 pixel count swap inside root pyramid blob (total tile_points unchanged!). */
    {
        unsigned char *bad = malloc(size);
        CHECK(bad != NULL);
        memcpy(bad, orig, size);
        uint64_t pidx_off = le64(bad + 320);
        uint64_t root_off = le64(bad + pidx_off + 8);
        uint32_t root_len = le32(bad + pidx_off + 24);
        /* Root blob starts with LEB128(2100 << 1 = 4200), LEB128(2100 << 1 = 4200), trailing zrun.
         * Encode 4202 (= 2101 << 1) and 4198 (= 2099 << 1) — same byte length (2+2 bytes)! */
        CHECK(root_len >= 4u);
        bad[root_off + 0] = (unsigned char)((4202u & 0x7Fu) | 0x80u);
        bad[root_off + 1] = (unsigned char)(4202u >> 7);
        bad[root_off + 2] = (unsigned char)((4198u & 0x7Fu) | 0x80u);
        bad[root_off + 3] = (unsigned char)(4198u >> 7);
        repair_all_v2_crcs(bad, size);
        CHECK(tilefile_verify_buf(bad, size, &r) == VERIFY_CORRUPT);
        CHECK(strcmp(r.section, "pyramid_blob") == 0);
        free(bad);
    }

    /* Attack 2: CRC-repaired WM claiming max_bucket=3 (while actual points only have buckets {0,1,2} -> 0 in max_bucket!). */
    {
        unsigned char *bad = malloc(size);
        CHECK(bad != NULL);
        memcpy(bad, orig, size);
        uint64_t wm_off = le64(bad + 344);
        /* Set t_max = t_epoch + 3 * 10 and max_bucket = 3 (still wm_bits=2!). */
        put64(bad + wm_off + 40, (uint64_t)(INT64_C(1700000000) + 30));
        put32(bad + wm_off + 48, 3u);
        repair_all_v2_crcs(bad, size);
        CHECK(tilefile_verify_buf(bad, size, &r) == VERIFY_CORRUPT);
        CHECK(strcmp(r.section, "wm_header") == 0);
        free(bad);
    }

    /* Attack 3: CRC-repaired WM containing bucket 3 > max_bucket=2 (flip 1 bit in level 1 where level 0 was 1). */
    {
        unsigned char *bad = malloc(size);
        CHECK(bad != NULL);
        memcpy(bad, orig, size);
        uint64_t wm_off = le64(bad + 344);
        uint64_t lpl = le64(bad + wm_off + 24);
        uint64_t zeros0 = le64(bad + wm_off + 64);
        uint64_t zeros1 = le64(bad + wm_off + 72);
        /* At level 1, positions >= zeros0 belong to bucket 2 (bit0=1, bit1=0). Set bit at pos=zeros0 to 1,
         * update prefix1 of all following lines in level 1, update chunk_ones, and decrement zeros[1]. */
        uint64_t lvl1_off = wm_off + WM_HEADER_SIZE + lpl * WM_LINE_BYTES;
        uint64_t ln = zeros0 / WM_LINE_BITS;
        unsigned off_in = (unsigned)(zeros0 % WM_LINE_BITS);
        uint64_t w_off = lvl1_off + ln * WM_LINE_BYTES + 8u + 8u * (off_in >> 6);
        uint64_t word = le64(bad + w_off);
        CHECK(((word >> (off_in & 63u)) & 1u) == 0u);
        put64(bad + w_off, word | (UINT64_C(1) << (off_in & 63u)));
        for (uint64_t li = ln + 1u; li < lpl; li++) {
            uint64_t p_off = lvl1_off + li * WM_LINE_BYTES;
            put64(bad + p_off, le64(bad + p_off) + 1u);
        }
        put64(bad + wm_off + 72, zeros1 - 1u);
        uint64_t cpl = (lpl + WM_CHUNK_LINES - 1u) / WM_CHUNK_LINES;
        uint64_t ones_off = wm_off + WM_HEADER_SIZE + 2u * lpl * WM_LINE_BYTES + 2u * cpl * 4u;
        uint64_t chk = ln / WM_CHUNK_LINES;
        unsigned char *co_p = bad + ones_off + (cpl + chk) * 2u;
        uint16_t co = (uint16_t)((uint16_t)co_p[0] | ((uint16_t)co_p[1] << 8));
        co++;
        co_p[0] = (unsigned char)co;
        co_p[1] = (unsigned char)(co >> 8);
        repair_all_v2_crcs(bad, size);
        CHECK(tilefile_verify_buf(bad, size, &r) == VERIFY_CORRUPT);
        CHECK(strcmp(r.section, "wm_chunk") == 0);
        free(bad);
    }

    /* Attack 4: CRC-repaired forged max_pixel_count in header. */
    {
        unsigned char *bad = malloc(size);
        CHECK(bad != NULL);
        memcpy(bad, orig, size);
        put64(bad + 64, le64(bad + 64) + 1u);
        repair_all_v2_crcs(bad, size);
        CHECK(tilefile_verify_buf(bad, size, &r) == VERIFY_CORRUPT);
        CHECK(strcmp(r.section, "stats") == 0);
        free(bad);
    }

    free(orig);
    free(codes);
    free(ts);
}

/* Points at one place must be in time order. The order is broken here at the start of the run, inside a block, on both
 * sides of a block's edge and of a batch's edge (15 blocks are read together), and at the run's end. */
static void verify_finds_equal_codes_out_of_time_order(void)
{
    enum { N = 70000, FIRST = 700, LAST = 69500 }; /* the run of equal codes: points FIRST to LAST */
    uint64_t *codes = malloc(N * sizeof *codes);
    int64_t *ts = malloc(N * sizeof *ts);
    CHECK(codes != NULL && ts != NULL);
    static const unsigned at[] = {FIRST + 1u, 2000u, 4095u, 4096u, 4097u, 61439u, 61440u, 61441u, LAST};
    for (size_t k = 0u; k < sizeof at / sizeof at[0]; k++) {
        /* Time bucket 0 before point at[k] and 1 from there on, so that two swapped bits break the order. */
        for (unsigned i = 0u; i < N; i++) {
            codes[i] = i < FIRST ? i : i <= LAST ? 5000u : i;
            ts[i] = INT64_C(1700000000) + (i < at[k] ? 0 : 10);
        }
        size_t size = 0u;
        unsigned char *f = build_mem_file(codes, ts, N, BUILD_FORMAT_V2, 4096u, 10u, &size);
        CHECK(f != NULL);
        struct verify_result r;
        struct tilefile_explain ex;
        tilefile_explain_reset();
        CHECK(tilefile_verify_buf(f, size, &r) == VERIFY_OK);
        tilefile_explain_get(&ex);
        CHECK(ex.chunk_reads < 100u); /* not a read for each of the 68,801 points */
        const uint64_t line = le64(f + 344) + WM_HEADER_SIZE + (at[k] / WM_LINE_BITS) * WM_LINE_BYTES + 8u;
        const unsigned bit = at[k] % WM_LINE_BITS;
        CHECK(bit > 0u); /* both bits in one line: its count of ones stays */
        const unsigned char one = (unsigned char)(1u << (bit % 8u)), zero = (unsigned char)(1u << ((bit - 1u) % 8u));
        CHECK((f[line + bit / 8u] & one) != 0u && (f[line + (bit - 1u) / 8u] & zero) == 0u);
        f[line + bit / 8u] ^= one;
        f[line + (bit - 1u) / 8u] ^= zero;
        repair_all_v2_crcs(f, size);
        CHECK(tilefile_verify_buf(f, size, &r) == VERIFY_CORRUPT);
        char want[32];
        snprintf(want, sizeof want, "at index %u", at[k]);
        CHECK(strcmp(r.section, "wm_chunk") == 0 && strstr(r.message, want) != NULL);
        free(f);
    }
    free(codes);
    free(ts);
}

/* Every bit of the points' seconds counts, also those that are no point's (FORMAT.md 4.9). */
static void verify_notices_every_flipped_bit_of_the_seconds(void)
{
    enum { N = 300 };
    uint64_t codes[N];
    int64_t ts[N];
    for (unsigned i = 0u; i < N; i++) {
        codes[i] = check_rand();
        ts[i] = INT64_C(1700000000) + (i == 0u ? 0 : (int64_t)(check_rand() % 7200u));
    }
    size_t size = 0u;
    unsigned char *f = build_mem(codes, ts, N, (struct build_finish_opts){.format = BUILD_FORMAT_V2, .time_step = 60u, .seconds = 1}, &size);
    struct verify_result r;
    CHECK(f != NULL && tilefile_verify_buf(f, size, &r) == VERIFY_OK && r.has_seconds);
    const size_t at = (size_t)le64(f + 416), wm = (size_t)le64(f + 344);
    CHECK(memcmp(f + 408, GPT2_SECONDS, 4u) == 0 && le64(f + 424) == 4096u && wm == at + 4096u);
    flip_range_check(f, size, 0u, GPT2_HEADER_SIZE, "header", NULL);
    const size_t used = (N * 6u + 7u) / 8u;
    flip_range_check(f, size, at, at + used + 8u, "seconds", NULL);
    for (size_t b = at + used + 8u; b + 16u < wm; b += 19u) /* zeros behind the last point's second */
        flip_range_check(f, size, b, b + 1u, "seconds", NULL);
    flip_range_check(f, size, wm - 16u, wm, "seconds", NULL);
    free(f);
}

/* The section SECS of a file: its offset, its size, and where the header has them. */
static unsigned char *seconds_of(unsigned char *f, size_t *size)
{
    unsigned char *record = f + 408;
    while (memcmp(record, GPT2_SECONDS, 4u) != 0)
        record += 24;
    *size = (size_t)le64(record + 16);
    return record;
}

/* The right checksums for that section, after its numbers were changed here. */
static void repair_seconds(unsigned char *f)
{
    size_t size;
    unsigned char *record = seconds_of(f, &size), *from = f + le64(record + 8), word[8];
    uint32_t all = 0u;
    for (unsigned char *chunk = from; chunk < from + size; chunk += 4096) {
        put32(word, (uint32_t)crc32(0u, chunk, 4092u));
        all = (uint32_t)crc32(all, word, 4u);
    }
    put32(record + 4, all);
    for (unsigned char *chunk = from; chunk < from + size; chunk += 4096) {
        put32(word, all);
        put32(word + 4, (uint32_t)((chunk - from) / 4096));
        put32(chunk + 4092, (uint32_t)crc32(crc32(0u, chunk, 4092u), word, 8u));
    }
    repair_v2_header_crc(f);
}

/* The same as the test before the last one, but the points of one place are of one time step or of two, so that only their seconds tell the order of two
 * neighbors. With two of them: steps 1 and 2 of four, and in the section step 2 comes before step 1 (their bits are reversed). */
static void verify_finds_equal_codes_out_of_the_order_of_their_seconds(void)
{
    enum { N = 70000, FIRST = 700, SECOND = 30000, LAST = 69500 };
    static const struct {
        uint32_t step, bits;
        int two, by_time;
    } files[] = {{3600u, 12u, 0, 0}, {2u, 1u, 1, 0}, {4096u, 12u, 1, 1}, {65536u, 16u, 0, 1}, {65536u, 16u, 1, 0}};
    uint64_t *codes = malloc(N * sizeof *codes);
    int64_t *ts = malloc(N * sizeof *ts);
    CHECK(codes != NULL && ts != NULL);
    for (size_t k = 0u; k < 30u; k++) {
        const uint32_t step = files[k % 5u].step, bits = files[k % 5u].bits, late = step == 3600u ? 3000u : step - 1u, each = 4092u * 8u / bits;
        const int two = files[k % 5u].two;
        const unsigned at[] = {FIRST + 1u, each < SECOND ? each : 2000u, 4096u, 61439u, 61440u + (unsigned)k / 15u, LAST};
        const unsigned here = at[k / 5u];
        for (unsigned i = 0u; i < N; i++) {
            codes[i] = i < FIRST ? i : i <= LAST ? 5000u : i;
            const uint32_t bucket = !two || i == 0u ? 0u : i < SECOND ? 1u : i + 1u < N ? 2u : 3u;
            ts[i] = INT64_C(1700000000) + (int64_t)bucket * step + (i < here ? 0 : (int64_t)late);
        }
        size_t size = 0u, bytes = 0u;
        const struct build_finish_opts opts = {.format = BUILD_FORMAT_V2, .time_step = step, .seconds = 1, .by_time = files[k % 5u].by_time};
        unsigned char *f = build_mem(codes, ts, N, opts, &size);
        struct verify_result r;
        CHECK(f != NULL && tilefile_verify_buf(f, size, &r) == VERIFY_OK && r.has_seconds);
        for (unsigned i = here - 1u; i <= here; i++) { /* the point before gets the later second, this one gets 0 */
            const unsigned place = !two ? i : i >= SECOND ? 1u + i - SECOND : N - 1u - SECOND + i;
            unsigned char *chunk = f + le64(seconds_of(f, &bytes) + 8) + place / each * 4096u;
            for (unsigned b = 0u; b < bits; b++) {
                const unsigned bit = place % each * bits + b;
                CHECK(((unsigned)chunk[bit / 8u] >> (bit % 8u) & 1u) == (i == here ? late >> b & 1u : 0u));
                chunk[bit / 8u] ^= (unsigned char)((late >> b & 1u) << (bit % 8u));
            }
        }
        CHECK(bytes == ((size_t)N + each - 1u) / each * 4096u);
        CHECK(tilefile_verify_buf(f, size, &r) == VERIFY_CORRUPT && strcmp(r.section, "header") != 0);
        repair_seconds(f);
        CHECK(tilefile_verify_buf(f, size, &r) == VERIFY_CORRUPT);
        char want[32];
        snprintf(want, sizeof want, "at index %u", here);
        CHECK(strcmp(r.section, "seconds") == 0 && strstr(r.message, want) != NULL);
        free(f);
    }
    free(codes);
    free(ts);
}

static void verify_v1_order_stats_and_legacy_1pct_view_box(void)
{
    /* 100 points: 3 outliers at each end so 1% trim (cut=1) != 5% trim (cut=5)! */
    const size_t n = 100u;
    uint64_t codes[100];
    for (size_t i = 0u; i < n; i++) {
        uint32_t x, y;
        if (i < 3u) {
            x = UINT32_C(0x01000000);
            y = UINT32_C(0x01000000);
        } else if (i >= 97u) {
            x = UINT32_C(0xF0000000);
            y = UINT32_C(0xF0000000);
        } else {
            x = UINT32_C(0x50000000) + (uint32_t)i * 1000u;
            y = UINT32_C(0x50000000) + (uint32_t)i * 1000u;
        }
        codes[i] = geo_code(x, y);
    }
    size_t size = 0u;
    unsigned char *v1 = build_mem_file(codes, NULL, n, BUILD_FORMAT_V1, 0u, 0u, &size);
    CHECK(v1 != NULL);

    struct verify_result r;
    CHECK(tilefile_verify_buf(v1, size, &r) == VERIFY_OK);
    CHECK(r.format == 1 && r.count == n && r.legacy_1pct == 0);

    /* Rewrite view_box to Step 11's legacy 1% trim (cut = 1 -> bucket 0x0100 .. 0xF000): accepted & labeled! */
    unsigned char *v1_leg = malloc(size);
    CHECK(v1_leg != NULL);
    memcpy(v1_leg, v1, size);
    put32(v1_leg + 240, UINT32_C(0x01000000));
    put32(v1_leg + 244, UINT32_C(0x01000000));
    put32(v1_leg + 248, UINT32_C(0xF000FFFF));
    put32(v1_leg + 252, UINT32_C(0xF000FFFF));
    CHECK(tilefile_verify_buf(v1_leg, size, &r) == VERIFY_OK);
    CHECK(r.format == 1 && r.legacy_1pct == 1);

    /* Wrong view_box matching neither 5% nor 1% is rejected. */
    put32(v1_leg + 240, UINT32_C(0x20000000));
    CHECK(tilefile_verify_buf(v1_leg, size, &r) == VERIFY_CORRUPT);
    CHECK(strcmp(r.section, "stats") == 0);
    free(v1_leg);

    /* Unsorted point swap in v1 is caught under "points". */
    unsigned char *v1_uns = malloc(size);
    CHECK(v1_uns != NULL);
    memcpy(v1_uns, v1, size);
    unsigned char tmp8[8];
    memcpy(tmp8, v1_uns + BUILD_HEADER_SIZE + 8u * 5u, 8u);
    memcpy(v1_uns + BUILD_HEADER_SIZE + 8u * 5u, v1_uns + BUILD_HEADER_SIZE + 8u * 6u, 8u);
    memcpy(v1_uns + BUILD_HEADER_SIZE + 8u * 6u, tmp8, 8u);
    CHECK(tilefile_verify_buf(v1_uns, size, &r) == VERIFY_CORRUPT);
    CHECK(strcmp(r.section, "points") == 0);
    free(v1_uns);
    free(v1);

    /* Explicit v1 honesty boundary: v1 has no checksums, so a mid-range 1-bit flip that preserves
     * sort order, bounds, view_box, and max_pixel_count ([0, 2, 15] -> [0, 3, 15]) cannot be
     * detected by format-1 verification (reported honestly as checksums=none; 100% single-bit
     * detection applies strictly to v2 .gpt2). */
    uint64_t trio[3] = {UINT64_C(0), UINT64_C(2), UINT64_C(15)};
    size_t tsz = 0u;
    unsigned char *v1_trio = build_mem_file(trio, NULL, 3u, BUILD_FORMAT_V1, 0u, 0u, &tsz);
    CHECK(v1_trio != NULL);
    CHECK(tilefile_verify_buf(v1_trio, tsz, &r) == VERIFY_OK && r.format == 1);
    v1_trio[BUILD_HEADER_SIZE + 8u] ^= 0x01u; /* 2 -> 3: still sorted, same bounds/stats */
    CHECK(tilefile_verify_buf(v1_trio, tsz, &r) == VERIFY_OK && r.format == 1);
    free(v1_trio);
}

const struct check_case verify_cases[] = {
    {"verify_empty_v1_v2_and_fingerprint_parity",
     "tilefile_verify_buf rejecting valid empty v1/v2, missing empty-file bit flips, drifting from gpt2_header_fingerprint, or misclassifying unfinished placeholders (step 29)",
     verify_empty_v1_v2_and_fingerprint_parity},
    {"verify_single_bit_flips_across_every_v2_section",
     "tilefile_verify_buf missing single-bit flips in any .gpt2 section (header, dir, pidx, pad, superblock, blob, wm_header, wm_table, wm_chunk, sentinel line) or misreporting section name (step 29)",
     verify_single_bit_flips_across_every_v2_section},
    {"verify_catches_crc_repaired_semantic_forgeries",
     "tilefile_verify_buf accepting CRC-repaired +1/-1 pyramid pixel swaps, bogus WM max_bucket extrema, buckets > max_bucket, or forged header max_pixel_count (step 29)",
     verify_catches_crc_repaired_semantic_forgeries},
    {"verify_finds_equal_codes_out_of_time_order",
     "verify missing points of one place that aren't in time order (at a block's edge above all), or looking up each such point on its own, which takes minutes for a file of parked cars (step 41)",
     verify_finds_equal_codes_out_of_time_order},
    {"verify_notices_every_flipped_bit_of_the_seconds",
     "tilefile_verify_buf accepting damaged seconds, or bits behind the last point's second (step 49)",
     verify_notices_every_flipped_bit_of_the_seconds},
    {"verify_finds_equal_codes_out_of_the_order_of_their_seconds",
     "tilefile_verify_buf accepting points at one place in the wrong order within a time step, at the edge of a block, of a batch or of a chunk of seconds (step 49)",
     verify_finds_equal_codes_out_of_the_order_of_their_seconds},
    {"verify_v1_order_stats_and_legacy_1pct_view_box",
     "v1 verify missing unsorted points, forged stats, or breaking Step 11 legacy 1% view_box compatibility (step 29)",
     verify_v1_order_stats_and_legacy_1pct_view_box},
};
const size_t verify_cases_count = sizeof verify_cases / sizeof verify_cases[0];
