/* fuzz_import.c: libFuzzer target 5 — exercises CSV/TSV/quoted/polyline/GPX row parsers,
 * timestamp parser, timed .pts header codec (with CRC-repairing mutator), and import_stream()
 * via fmemopen with count-conservation and exact written-byte checks (DESIGN §12.9, TESTING §9).
 * catches: row/timestamp/polyline/GPX buffer over-reads, signed overflow, count-conservation drift,
 * or written-byte mismatches against imported record counts. */
#define _POSIX_C_SOURCE 200809L /* fmemopen with -std=c11 */

#include "fuzz_targets.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "columns.h"
#include "import.h"
#include "names.h"
#include "pts.h"

static void fuzz_abort(void)
{
    abort();
}

static uint64_t whole(const uint8_t *p)
{
    uint64_t v = 0u;
    for (unsigned k = 8u; k-- > 0u;)
        v = v << 8 | p[k];
    return v;
}

/* 6. Rows of text or raw records with a column of numbers and one of names, and for raw records the list of names behind them. What lies in the points' numbers must be
 * the columns' own, and the two ways must agree about each: a value is there or counted as missing, unreadable or outside. */
static void fuzz_values(const uint8_t *data, size_t size)
{
    static const struct import_options rows = {.lon_col = 1u, .lat_col = 2u, .delim = ',', .time_col = 3u}, records = {.raw_bytes = 40u};
    const uint8_t how = data[0];
    const int raw = (how & 1u) != 0u;
    const size_t list = raw && size > 2u ? 2u + data[1] % (size - 1u) : 1u, slen = size - list; /* the names, then the records */
    unsigned char out_buf[3u * 4096u + 1u]; /* a row of 8 bytes gives 24 */
    struct import_values v = {.columns = {.n = 2u,
                                          .c = {{.name = "speed", .decimals = how >> 1 & 7u, .lowest = how & 16u ? -1000 : 0, .most = how & 32u ? 1u << 20 : 1023u},
                                                {.name = "type", .category = 1, .lowest = 1, .most = 1u + (how >> 6)}}},
                              .col = {4u, 5u}};
    struct import_counts c = {0};
    struct import_diag diag = {0};
    char why[200] = "";
    const uint32_t bits = columns_lay_out(&v.columns);
    if (slen == 0u || slen > 4096u)
        return;
    unsigned char *const sb = malloc(slen);
    if (sb == NULL)
        return;
    memcpy(sb, data + list, slen);
    FILE *const in = fmemopen(sb, slen, "rb"), *const out = fmemopen(out_buf, sizeof out_buf, "wb");
    if (in != NULL && out != NULL && import_stream_values(in, out, raw ? &records : &rows, &v, &c, &diag) == 0) {
        if (c.rows != c.imported + c.skipped_zero + c.skipped_out_of_range + c.skipped_malformed || fflush(out) != 0 || (uint64_t)ftello(out) != c.imported * PTS_RECORD)
            fuzz_abort();
        int names = 1;
        if (raw && list > 2u) {
            FILE *const f = fmemopen((void *)(uintptr_t)(data + 2u), list - 2u, "rb");
            names = f != NULL && import_read_names(f, &v, why, sizeof why) == 0;
            if (f != NULL && !names && why[0] == '\0')
                fuzz_abort();
            if (f != NULL)
                fclose(f);
        }
        uint64_t none[2] = {0u, 0u}, highest = 0u;
        for (uint64_t i = 0u; i < c.imported; i++) {
            const uint64_t values = whole(out_buf + i * PTS_RECORD + 16u);
            for (unsigned k = 0u; k < 2u; k++) {
                const uint32_t n = column_number(&v.columns.c[k], values);
                if (n > v.columns.c[k].most)
                    fuzz_abort();
                none[k] += n == 0u;
                highest = k == 1u && n > highest ? n : highest;
            }
            if (values >> bits != 0u)
                fuzz_abort();
        }
        for (unsigned k = 0u; k < 2u; k++) {
            if (none[k] != v.counts[k].none + v.counts[k].unreadable + v.counts[k].outside)
                fuzz_abort();
        }
        if ((!raw || (list > 2u && names)) && highest > v.names[1].count)
            fuzz_abort();
    }
    import_values_free(&v);
    if (out != NULL)
        fclose(out);
    if (in != NULL)
        fclose(in);
    free(sb);
}

/* 7. The options that describe a column, and conditions on three of them: whatever is accepted makes sense. */
static void fuzz_words(const uint8_t *data, size_t size)
{
    static const unsigned char *const names[] = {(const unsigned char *)"\6Tanker", (const unsigned char *)"\4a, b", (const unsigned char *)"\3any"};
    struct columns cs = {.n = 3u,
                         .c = {{.name = "speed", .decimals = 1u, .lowest = -5, .most = 1023u},
                               {.name = "type", .category = 1, .lowest = 1, .most = 9u, .names = 3u, .name_at = (const unsigned char **)(uintptr_t)names},
                               {.name = "far", .lowest = -INT64_C(2147483647), .most = UINT32_MAX}}};
    struct columns more = {0};
    struct conditions where = {0};
    char why[256] = "";
    const char *unknown = NULL, *source = NULL;
    size_t n = size < 600u ? size : 600u, source_size = 0u;
    char *const text = malloc(n + 1u);
    if (text == NULL)
        return;
    memcpy(text, data, n);
    text[n] = '\0';
    (void)columns_lay_out(&cs);
    if (conditions_read(&cs, text, &where, &unknown, why, sizeof why) == 0) {
        for (uint32_t i = 0u; i < where.n; i++) { /* one column after the other, each once; its ranges in order, with a gap between two of them, and none above its last number */
            const struct column *const c = where.at[i].column;
            for (uint32_t k = 0u; k < i; k++) {
                if (where.at[k].column == c)
                    fuzz_abort();
            }
            for (uint32_t k = 0u; k < where.at[i].ranges; k++) {
                const struct number_range *const r = &where.range[where.at[i].first + k];
                if (r->lo > r->hi || r->hi > c->most || (k > 0u && r->lo <= (uint64_t)r[-1].hi + 1u))
                    fuzz_abort();
            }
        }
        conditions_free(&where);
    } else if (why[0] == '\0') {
        fuzz_abort();
    }
    for (int category = 0; category < 2; category++) {
        const uint32_t before = more.n;
        if (column_read_option(&more, category, text, &source, &source_size, why, sizeof why) != 0) {
            if (more.n != before)
                fuzz_abort();
            continue;
        }
        const struct column *const c = &more.c[before];
        if (more.n != before + 1u || source < text || source + source_size > text + n || source_size == 0u || c->most == 0u || c->decimals > COLUMN_DECIMALS ||
            c->category != category || strlen(c->name) > COLUMN_NAME || columns_named(&more, c->name, strlen(c->name)) != c || (category && c->most > COLUMN_NAMES))
            fuzz_abort();
    }
    free(text);
}

int fuzz_import_one(const uint8_t *data, size_t size)
{
    if (size < 2u)
        return 0;

    uint8_t sel = data[0];
    const uint8_t *pay = data + 1u;
    size_t pay_len = size - 1u;

    /* 1. Exact-size non-NUL timestamp & GPX tag parsers (catches 1-byte over-reads). */
    {
        size_t tlen = pay_len < 128u ? pay_len : 128u;
        char *tb = malloc(tlen > 0u ? tlen : 1u);
        if (tb != NULL) {
            if (tlen > 0u)
                memcpy(tb, pay, tlen);
            int64_t ts = 0;
            if (import_parse_timestamp(tb, tlen, &ts) == 0) {
                if (ts < IMPORT_TIME_MIN || ts > IMPORT_TIME_MAX)
                    fuzz_abort();
            }
            uint64_t gcode = 0u;
            (void)import_gpx_point(tb, tlen, &gcode);
            free(tb);
        }
    }

    /* 2. Exact 36-byte timed .pts header decoder + round-trip check on valid headers. */
    if (pay_len >= IMPORT_TIMED_HEADER_SIZE) {
        unsigned char *th = malloc(IMPORT_TIMED_HEADER_SIZE);
        if (th != NULL) {
            memcpy(th, pay, IMPORT_TIMED_HEADER_SIZE);
            uint64_t cnt = 0u;
            if (import_decode_timed_header(th, &cnt) == 0) {
                unsigned char re[IMPORT_TIMED_HEADER_SIZE];
                import_encode_timed_header(re, cnt);
                if (memcmp(re, th, IMPORT_TIMED_HEADER_SIZE) != 0)
                    fuzz_abort();
            }
            free(th);
        }
    }

    /* 3. Exact-size NUL-terminated number & single-row CSV/TSV/timed parsers. */
    {
        size_t rlen = pay_len < 4096u ? pay_len : 4096u;
        char *rb = malloc(rlen + 1u);
        if (rb != NULL) {
            memcpy(rb, pay, rlen);
            rb[rlen] = '\0';
            double num = 0.0;
            (void)import_parse_number(rb, rlen, &num);

            const char *field = NULL;
            size_t flen = 0u;
            char delim = (sel & 1u) ? '\t' : ',';
            unsigned col = (unsigned)((sel >> 1) & 7u) + 1u;
            (void)import_csv_column(rb, rlen, delim, col, &field, &flen);
            (void)import_find_header_col(rb, rlen, delim, "lon");
            (void)import_find_header_col(rb, rlen, delim, "latitude");

            struct import_options opt = {
                .lon_col = (unsigned)((sel >> 1) & 3u) + 1u,
                .lat_col = (unsigned)((sel >> 3) & 3u) + 1u,
                .delim = delim,
                .skip = 0u,
                .polyline_col = 0u,
                .gpx = 0,
                .time_col = (sel & 0x80u) ? ((unsigned)((sel >> 5) & 3u) + 1u) : 0u,
                .raw_bytes = 0u,
            };
            uint64_t code = 0u;
            int64_t ts = 0;
            enum import_result res = import_row_timed(rb, rlen, &opt, &code, &ts);
            if (res == IMPORT_POINT && opt.time_col != 0u && (ts < IMPORT_TIME_MIN || ts > IMPORT_TIME_MAX))
                fuzz_abort();
            free(rb);
        }
    }

    /* 4. Direct polyline parser on exact-sized buffer. */
    {
        size_t plen = pay_len < 4096u ? pay_len : 4096u;
        char *pb = malloc(plen > 0u ? plen : 1u);
        double pairs[2u * 256u];
        if (pb != NULL) {
            if (plen > 0u)
                memcpy(pb, pay, plen);
            long np = import_parse_polyline(pb, plen, pairs, 256u);
            if (np > 256)
                fuzz_abort();
            free(pb);
        }
    }

    /* 4b. Direct import_raw_record() on exact-sized heap buffer (ASan catches any 1-byte over-read). */
    for (unsigned rw = 16u; rw <= 24u; rw += 8u) {
        if (pay_len >= rw) {
            unsigned char *rb = malloc(rw);
            if (rb != NULL) {
                memcpy(rb, pay, rw);
                uint64_t rcode = 0u;
                int64_t rts = 0;
                enum import_result rres = import_raw_record(rb, rw, &rcode, rw == 24u ? &rts : NULL);
                if (rres == IMPORT_POINT && rw == 24u && (rts < IMPORT_TIME_MIN || rts > IMPORT_TIME_MAX))
                    fuzz_abort();
                free(rb);
            }
        }
    }

    /* 5. Full import_stream() via fmemopen (in-memory output buffer verifies exact bytes written!). */
    if (pay_len > 0u) {
        size_t slen = pay_len < 16384u ? pay_len : 16384u;
        const size_t out_cap = 131072u;
        unsigned char *out_buf = malloc(out_cap);
        unsigned char *sb = malloc(slen);
        if (sb != NULL && out_buf != NULL) {
            memcpy(sb, pay, slen);
            FILE *in = fmemopen(sb, slen, "rb");
            FILE *out = fmemopen(out_buf, out_cap, "wb");
            if (in != NULL && out != NULL) {
                struct import_options opt;
                memset(&opt, 0, sizeof opt);
                unsigned mode = (sel >> 4) & 3u;
                if (mode == 0u) {
                    opt.lon_col = 1u;
                    opt.lat_col = 2u;
                    opt.delim = ',';
                    opt.time_col = (sel & 1u) ? 3u : 0u;
                    opt.skip = (sel >> 1) & 1u;
                } else if (mode == 1u) {
                    opt.lon_col = 2u;
                    opt.lat_col = 1u;
                    opt.delim = '\t';
                    opt.time_col = (sel & 1u) ? 3u : 0u;
                } else if (mode == 2u) {
                    opt.gpx = 1;
                } else if ((sel & 0x0Fu) == 0u) {
                    /* Gate polyline stream (4.2 MiB scratch) to 1/16 inputs to keep exec/s fast. */
                    opt.polyline_col = 1u;
                    opt.delim = ',';
                } else {
                    opt.raw_bytes = (sel & 1u) ? 24u : 16u;
                }
                struct import_counts c;
                memset(&c, 0, sizeof c);
                if (import_stream(in, out, &opt, &c) == 0) {
                    if (opt.polyline_col != 0u) {
                        if (c.points != c.imported + c.skipped_zero + c.skipped_out_of_range)
                            fuzz_abort();
                    } else {
                        if (c.rows != c.imported + c.skipped_zero + c.skipped_out_of_range + c.skipped_malformed)
                            fuzz_abort();
                    }
                    if (fflush(out) != 0)
                        fuzz_abort();
                    off_t pos = ftello(out);
                    uint64_t rec_sz = (opt.time_col != 0u || opt.raw_bytes == 24u) ? IMPORT_TIMED_RECORD_SIZE : 8u;
                    if (pos < 0 || (uint64_t)pos != c.imported * rec_sz)
                        fuzz_abort();
                    if (opt.raw_bytes != 0u) {
                        size_t nrec = slen / opt.raw_bytes;
                        size_t off = 0u;
                        for (size_t ri = 0u; ri < nrec; ri++) {
                            uint64_t oc = 0u;
                            int64_t ots = 0;
                            if (import_raw_record(sb + ri * opt.raw_bytes, opt.raw_bytes, &oc, &ots) == IMPORT_POINT) {
                                uint64_t got_c = 0u;
                                for (unsigned k = 0u; k < 8u; k++)
                                    got_c |= (uint64_t)out_buf[off + k] << (8u * k);
                                if (got_c != oc)
                                    fuzz_abort();
                                off += 8u;
                                if (opt.raw_bytes == 24u) {
                                    uint64_t got_tu = 0u;
                                    for (unsigned k = 0u; k < 8u; k++)
                                        got_tu |= (uint64_t)out_buf[off + k] << (8u * k);
                                    if ((int64_t)got_tu != ots)
                                        fuzz_abort();
                                    off += 8u;
                                }
                            }
                        }
                        if (off != (size_t)pos)
                            fuzz_abort();
                    }
                }
            }
            if (out != NULL)
                fclose(out);
            if (in != NULL)
                fclose(in);
        }
        free(sb);
        free(out_buf);
    }

    fuzz_values(data, size);
    fuzz_words(pay, pay_len);
    return 0;
}

#ifdef GPSTILES_LIBFUZZER
extern size_t LLVMFuzzerMutate(uint8_t *Data, size_t Size, size_t MaxSize);

size_t LLVMFuzzerCustomMutator(uint8_t *Data, size_t Size, size_t MaxSize, unsigned int Seed)
{
    size_t nsz = LLVMFuzzerMutate(Data, Size, MaxSize);
    /* 50% of mutations on timed-header seeds vary the 64-bit count and repair the header CRC
     * so import_decode_timed_header() gets deep valid-CRC coverage alongside malformed headers! */
    if ((Seed & 1u) != 0u && nsz >= 1u + IMPORT_TIMED_HEADER_SIZE &&
        memcmp(Data + 1u, IMPORT_TIMED_MAGIC, 8) == 0) {
        uint64_t cnt = 0u;
        for (unsigned k = 0u; k < 8u; k++)
            cnt |= (uint64_t)Data[1u + 16u + k] << (8u * k);
        cnt ^= ((uint64_t)Seed * UINT64_C(0x9E3779B97F4A7C15));
        import_encode_timed_header(Data + 1u, cnt);
    }
    return nsz;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    return fuzz_import_one(data, size);
}
#endif
