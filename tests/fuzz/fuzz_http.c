/* fuzz_http.c: libFuzzer target 4 — exercises production server_head_decide(), server_route(),
 * server_headers_match_etag(), and server_etag_matches() on exact-sized non-NUL heap buffers,
 * checking pipelined-suffix byte preservation and chunk-split vs one-shot equivalence (step 29).
 * catches: HTTP request smuggling, NUL-byte over-reads, pipelined-suffix corruption, ETag parser
 * OOB/UB, or chunk-split vs one-shot routing divergence. */
#define _POSIX_C_SOURCE 200809L

#include "fuzz_targets.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "geo.h"
#include "import.h"
#include "server.h"
#include "tilefile.h"

static struct dataset g_fuzz_ds[2];
static unsigned char *g_fuzz_v1_buf;
static unsigned char *g_fuzz_v2_buf;
static int g_fuzz_http_ready;

static uint64_t g_http_ok_hits;

uint64_t fuzz_http_ok_hits(void)
{
    return g_http_ok_hits;
}

static void fuzz_abort(void)
{
    abort();
}

static void put64(unsigned char *p, uint64_t v)
{
    for (unsigned k = 0u; k < 8u; k++)
        p[k] = (unsigned char)(v >> (8u * k));
}

static FILE *fuzz_open_tmp(void *ctx)
{
    (void)ctx;
    return tmpfile();
}

static unsigned char *build_tiny_dataset(enum build_format fmt, int timed, size_t *len_out)
{
    FILE *in = tmpfile();
    FILE *runs = tmpfile();
    FILE *out = tmpfile();
    if (in == NULL || runs == NULL || out == NULL)
        fuzz_abort();
    const size_t n = 16u;
    if (timed) {
        unsigned char thdr[IMPORT_TIMED_HEADER_SIZE];
        import_encode_timed_header(thdr, (uint64_t)n);
        if (fwrite(thdr, 1, sizeof thdr, in) != sizeof thdr)
            fuzz_abort();
    }
    for (size_t i = 0u; i < n; i++) {
        uint64_t code = geo_code(geo_world_x(116.3 + 0.01 * (double)i), geo_world_y(39.9 + 0.01 * (double)i));
        unsigned char rec[16];
        put64(rec, code);
        put64(rec + 8, (uint64_t)(INT64_C(1700000000) + (int64_t)i * 60));
        if (fwrite(rec, 1, timed ? 16u : 8u, in) != (timed ? 16u : 8u))
            fuzz_abort();
    }
    if (fflush(in) != 0 || fseeko(in, 0, SEEK_SET) != 0)
        fuzz_abort();
    struct build *b = build_start(1024u, runs);
    if (b == NULL || build_add_mode(b, in, timed ? 2 : 1) != BUILD_OK)
        fuzz_abort();
    struct build_finish_opts opts = {
        .format = fmt, .pyr_thresh = 0u, .time_step = 60u, .min_time_step_out = NULL, .open_tmp = fuzz_open_tmp};
    struct build_header hdr;
    size_t runs_used = 0u;
    if (build_finish_opts(b, out, &opts, &hdr, &runs_used) != BUILD_OK)
        fuzz_abort();
    build_free(b);
    if (fseeko(out, 0, SEEK_END) != 0)
        fuzz_abort();
    off_t sz = ftello(out);
    if (sz <= 0 || fseeko(out, 0, SEEK_SET) != 0)
        fuzz_abort();
    unsigned char *buf = malloc((size_t)sz);
    if (buf == NULL || fread(buf, 1, (size_t)sz, out) != (size_t)sz)
        fuzz_abort();
    *len_out = (size_t)sz;
    fclose(in);
    fclose(runs);
    fclose(out);
    return buf;
}

static void fuzz_http_cleanup(void)
{
    if (!g_fuzz_http_ready)
        return;
    tilefile_close(&g_fuzz_ds[0].file);
    tilefile_close(&g_fuzz_ds[1].file);
    free(g_fuzz_v1_buf);
    free(g_fuzz_v2_buf);
    g_fuzz_v1_buf = NULL;
    g_fuzz_v2_buf = NULL;
    g_fuzz_http_ready = 0;
}

static void fuzz_http_init(void)
{
    if (g_fuzz_http_ready)
        return;
    size_t l1 = 0u, l2 = 0u;
    g_fuzz_v1_buf = build_tiny_dataset(BUILD_FORMAT_V1, 0, &l1);
    g_fuzz_v2_buf = build_tiny_dataset(BUILD_FORMAT_V2, 1, &l2);
    memset(g_fuzz_ds, 0, sizeof g_fuzz_ds);
    snprintf(g_fuzz_ds[0].id, sizeof g_fuzz_ds[0].id, "v1");
    snprintf(g_fuzz_ds[1].id, sizeof g_fuzz_ds[1].id, "tdrive");
    if (tilefile_check(g_fuzz_v1_buf, l1, &g_fuzz_ds[0].file) != TILEFILE_OK ||
        tilefile_check(g_fuzz_v2_buf, l2, &g_fuzz_ds[1].file) != TILEFILE_OK)
        fuzz_abort();
    atexit(fuzz_http_cleanup);
    g_fuzz_http_ready = 1;
}

static int decisions_match(const struct server_head_decision *a, const char *poly_a,
                           const struct server_head_decision *b, const char *poly_b)
{
    if (a->status != b->status)
        return 0;
    if (a->status == SERVER_HEAD_ERROR)
        return a->error_code == b->error_code && a->is_head == b->is_head;
    if (a->status == SERVER_HEAD_OK) {
        return a->method_kind == b->method_kind && a->is_head == b->is_head && a->is_options == b->is_options &&
               a->http11 == b->http11 && a->keep_alive == b->keep_alive && a->head_len == b->head_len &&
               a->headers_off == b->headers_off && a->headers_len == b->headers_len && a->host_off == b->host_off &&
               a->host_len == b->host_len && a->route.kind == b->route.kind &&
               a->route.dataset == b->route.dataset && a->route.tile_fmt == b->route.tile_fmt &&
               a->route.zoom == b->route.zoom && a->route.x == b->route.x &&
               a->route.y == b->route.y && a->route.has_time == b->route.has_time && a->route.t0 == b->route.t0 &&
               a->route.t1 == b->route.t1 && a->route.has_max == b->route.has_max &&
               a->route.max_scale == b->route.max_scale && a->route.has_v == b->route.has_v &&
               a->route.include_time == b->route.include_time && a->route.has_poly == b->route.has_poly &&
               (!a->route.has_poly || strcmp(poly_a, poly_b) == 0) &&
               strcmp(a->route.v_tag, b->route.v_tag) == 0 && a->route.box.x0 == b->route.box.x0 &&
               a->route.box.y0 == b->route.box.y0 && a->route.box.x1 == b->route.box.x1 &&
               a->route.box.y1 == b->route.box.y1 && a->route.file == b->route.file &&
               a->route.hist_bins == b->route.hist_bins && a->route.limit == b->route.limit;
    }
    return 1;
}

static void fuzz_copy_poly(const struct server_head_decision *d, char out[SERVER_MAX_POLY_TEXT + 1])
{
    out[0] = '\0';
    if (d->status == SERVER_HEAD_OK && d->route.has_poly && d->route.poly_text != NULL) {
        size_t len = strlen(d->route.poly_text);
        if (len > SERVER_MAX_POLY_TEXT)
            fuzz_abort();
        memcpy(out, d->route.poly_text, len + 1u);
    }
}

int fuzz_http_one(const uint8_t *data, size_t size)
{
    fuzz_http_init();
    if (size == 0u)
        return 0;

    /* Direct fuzzing of server_etag_matches on an exact-sized non-NUL heap buffer. */
    size_t et_len = size < 512u ? size : 512u;
    char *et_buf = malloc(et_len);
    if (et_buf == NULL)
        return 0;
    memcpy(et_buf, data, et_len);
    (void)server_etag_matches(et_buf, et_len, "\"0123456789abcdef-fedcba9876543210\"");
    (void)server_etag_matches(et_buf, et_len, "\"\"");
    free(et_buf);

    /* Cap raw wire input to reactor's exact SERVER_MAX_REQUEST (8 KiB) buffer limit. */
    size_t wire_len = size > SERVER_MAX_REQUEST ? SERVER_MAX_REQUEST : size;

    /* 1. One-shot parse in an exact-sized non-NUL heap buffer. */
    char *one = malloc(wire_len);
    if (one == NULL)
        return 0;
    memcpy(one, data, wire_len);
    struct server_head_state st1 = {.used = wire_len, .scan_pos = 0u, .skipped_leading_crlf = 0};
    struct server_head_decision dec1;
    char poly1[SERVER_MAX_POLY_TEXT + 1];
    server_head_decide(one, &st1, g_fuzz_ds, 2u, &dec1);
    fuzz_copy_poly(&dec1, poly1);

    /* Verify pipelined suffix bytes after head_len are strictly preserved untouched! */
    if (dec1.status == SERVER_HEAD_OK) {
        g_http_ok_hits++;
        if (dec1.head_len > st1.used || dec1.headers_off + dec1.headers_len > dec1.head_len)
            fuzz_abort();
        size_t lead = wire_len - st1.used; /* 0 or 2 if leading CRLF was stripped */
        size_t suf_len = st1.used - dec1.head_len;
        if (suf_len > 0u && memcmp(one + dec1.head_len, data + lead + dec1.head_len, suf_len) != 0)
            fuzz_abort();
        /* Fuzz worker-side polygon grammar & topology validation on accepted ?poly= routes (Step 37). */
        if (dec1.route.has_poly) {
            struct area_polygon fpoly;
            const char *fwhy = NULL;
            (void)area_parse_poly_msg(poly1, &fpoly, &fwhy);
        }
        /* Fuzz exact-sized non-NUL headers slice through server_headers_match_etag(). */
        char *hcopy = malloc(dec1.headers_len > 0u ? dec1.headers_len : 1u);
        if (hcopy != NULL) {
            if (dec1.headers_len > 0u)
                memcpy(hcopy, one + dec1.headers_off, dec1.headers_len);
            (void)server_headers_match_etag(hcopy, dec1.headers_len, NULL);
            (void)server_headers_match_etag(hcopy, dec1.headers_len, "\"0123456789abcdef-fedcba9876543210\"");
            free(hcopy);
        }
    }

    /* 2. Incremental chunk-split feed (1 B + 1 B + split + rest) must match one-shot decision identically! */
    char *inc = malloc(wire_len);
    if (inc != NULL) {
        struct server_head_state st2 = {.used = 0u, .scan_pos = 0u, .skipped_leading_crlf = 0};
        struct server_head_decision dec2;
        memset(&dec2, 0, sizeof dec2);
        size_t split = wire_len > 3u ? (size_t)(data[0] % (wire_len - 2u)) + 2u : wire_len;
        size_t cuts[4] = {1u, 2u, split, wire_len};
        size_t fed = 0u;
        for (size_t ci = 0u; ci < 4u && fed < wire_len; ci++) {
            size_t target = cuts[ci] > wire_len ? wire_len : cuts[ci];
            if (target <= fed)
                continue;
            size_t add = target - fed;
            memcpy(inc + st2.used, data + fed, add);
            st2.used += add;
            fed = target;
            server_head_decide(inc, &st2, g_fuzz_ds, 2u, &dec2);
            if (dec2.status != SERVER_HEAD_INCOMPLETE)
                break;
        }
        /* Note: if an early chunk ended at NUL BEFORE a later \r\n\r\n, both one-shot and incremental
         * return 400 (with is_head matching prefix at error time). Compare status/code when complete. */
        if (dec1.status == SERVER_HEAD_OK || dec2.status == SERVER_HEAD_OK) {
            char poly2[SERVER_MAX_POLY_TEXT + 1];
            fuzz_copy_poly(&dec2, poly2);
            if (!decisions_match(&dec1, poly1, &dec2, poly2))
                fuzz_abort();
            /* Mirror reactor pipelined keep-alive compaction (src/server.c:3103): feed suffix into 2nd decide! */
            if (dec1.status == SERVER_HEAD_OK && dec1.head_len < st1.used) {
                size_t rem1 = st1.used - dec1.head_len;
                memmove(one, one + dec1.head_len, rem1);
                struct server_head_state p1 = {.used = rem1, .scan_pos = 0u, .skipped_leading_crlf = 0};
                struct server_head_decision d1b;
                char p1b[SERVER_MAX_POLY_TEXT + 1];
                server_head_decide(one, &p1, g_fuzz_ds, 2u, &d1b);
                fuzz_copy_poly(&d1b, p1b);

                /* Ensure inc also holds the full pipelined tail after its first request head. */
                if (fed < wire_len) {
                    memcpy(inc + st2.used, data + fed, wire_len - fed);
                    st2.used += wire_len - fed;
                }
                size_t rem2 = st2.used - dec2.head_len;
                if (rem2 != rem1)
                    fuzz_abort();
                memmove(inc, inc + dec2.head_len, rem2);
                struct server_head_state p2 = {.used = rem2, .scan_pos = 0u, .skipped_leading_crlf = 0};
                struct server_head_decision d2b;
                char p2b[SERVER_MAX_POLY_TEXT + 1];
                server_head_decide(inc, &p2, g_fuzz_ds, 2u, &d2b);
                fuzz_copy_poly(&d2b, p2b);
                if (!decisions_match(&d1b, p1b, &d2b, p2b))
                    fuzz_abort();
            }
        } else if (dec1.status != dec2.status) {
            fuzz_abort();
        } else if (dec1.status == SERVER_HEAD_ERROR &&
                   (dec1.error_code != dec2.error_code || dec1.is_head != dec2.is_head)) {
            fuzz_abort();
        }
        free(inc);
    }

    /* 3. Also fuzz --allow-host + --cors OPTIONS preflight via server_head_decide_opts() (one-shot vs split). */
    {
        static const char *const fuzz_hosts[2] = {"maps.example.com", "tiles.internal"};
        char *opt1 = malloc(wire_len);
        char *opt2 = malloc(wire_len);
        if (opt1 != NULL && opt2 != NULL) {
            memcpy(opt1, data, wire_len);
            struct server_head_state ost1 = {.used = wire_len, .scan_pos = 0u, .skipped_leading_crlf = 0};
            struct server_head_decision odec1;
            char op1[SERVER_MAX_POLY_TEXT + 1];
            server_head_decide_opts(opt1, &ost1, g_fuzz_ds, 2u, fuzz_hosts, 2u, 1, &odec1);
            fuzz_copy_poly(&odec1, op1);

            struct server_head_state ost2 = {.used = 0u, .scan_pos = 0u, .skipped_leading_crlf = 0};
            struct server_head_decision odec2;
            memset(&odec2, 0, sizeof odec2);
            size_t osplit = wire_len > 3u ? (size_t)(data[0] % (wire_len - 2u)) + 2u : wire_len;
            size_t ocuts[4] = {1u, 2u, osplit, wire_len};
            size_t ofed = 0u;
            for (size_t ci = 0u; ci < 4u && ofed < wire_len; ci++) {
                size_t target = ocuts[ci] > wire_len ? wire_len : ocuts[ci];
                if (target <= ofed)
                    continue;
                size_t add = target - ofed;
                memcpy(opt2 + ost2.used, data + ofed, add);
                ost2.used += add;
                ofed = target;
                server_head_decide_opts(opt2, &ost2, g_fuzz_ds, 2u, fuzz_hosts, 2u, 1, &odec2);
                if (odec2.status != SERVER_HEAD_INCOMPLETE)
                    break;
            }
            if (odec1.status == SERVER_HEAD_OK || odec2.status == SERVER_HEAD_OK) {
                char op2[SERVER_MAX_POLY_TEXT + 1];
                fuzz_copy_poly(&odec2, op2);
                if (!decisions_match(&odec1, op1, &odec2, op2))
                    fuzz_abort();
            } else if (odec1.status != odec2.status) {
                fuzz_abort();
            } else if (odec1.status == SERVER_HEAD_ERROR &&
                       (odec1.error_code != odec2.error_code || odec1.is_head != odec2.is_head)) {
                fuzz_abort();
            }
        }
        free(opt1);
        free(opt2);
    }

    free(one);
    return 0;
}

#ifdef GPSTILES_LIBFUZZER
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    return fuzz_http_one(data, size);
}
#endif
