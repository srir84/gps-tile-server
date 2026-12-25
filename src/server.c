/* server.c: the web server declared in server.h (DESIGN §7, §9.2). */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE /* sockets, pthreads, strncasecmp, gmtime_r, fstatat, O_DIRECTORY, AT_SYMLINK_NOFOLLOW */
#else
#define _POSIX_C_SOURCE 200809L /* sockets, pthreads, strncasecmp, gmtime_r, fstatat, O_DIRECTORY with -std=c11 */
#endif

#include "server.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif

#include "cache.h"
#include "countswire.h"
#include "geo.h"
#include "manifest.h"
#include "render.h"
#include "sys.h"
#include "threadctx.h"
#include "unpack.h"
#include "version.h"
#include "zones.h"

#ifndef GPSTILES_VERSION
#define GPSTILES_VERSION "2.3.1-dev"
#endif
#ifndef GPSTILES_RENDER_SRC_HASH
#define GPSTILES_RENDER_SRC_HASH "unknown"
#endif

/* ---- ETag computation and RFC 9110 conditional matching ---- */

static uint64_t mix64(uint64_t x)
{
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

static void hash_bytes(uint64_t *h1, uint64_t *h2, const unsigned char *p, size_t len)
{
    uint64_t a = *h1, b = *h2;
    for (size_t i = 0; i < len; i++) {
        uint64_t byte = p[i];
        a ^= byte;
        a *= UINT64_C(1099511628211);
        b ^= byte + UINT64_C(0x9e3779b97f4a7c15) + (b << 6) + (b >> 2);
        b *= UINT64_C(0x9e3779b97f4a7c15);
    }
    *h1 = a;
    *h2 = b;
}

void server_etag_compute(const void *data, size_t size, int has_points, uint64_t points, char out[SERVER_ETAG_SIZE])
{
    uint64_t h1 = UINT64_C(14695981039346656037);
    uint64_t h2 = UINT64_C(0x243f6a8885a308d3);
    if (size > 0 && data != NULL)
        hash_bytes(&h1, &h2, (const unsigned char *)data, size);
    unsigned char meta[17];
    uint64_t sz64 = (uint64_t)size;
    for (int i = 0; i < 8; i++)
        meta[i] = (unsigned char)(sz64 >> (8 * i));
    meta[8] = has_points ? 1u : 0u;
    for (int i = 0; i < 8; i++)
        meta[9 + i] = (unsigned char)(points >> (8 * i));
    hash_bytes(&h1, &h2, meta, sizeof meta);
    h1 = mix64(h1 ^ (h2 >> 13));
    h2 = mix64(h2 ^ (h1 << 7));
    snprintf(out, SERVER_ETAG_SIZE, "\"%016" PRIx64 "-%016" PRIx64 "\"", h1, h2);
}

static void server_etag_compute_tile(const void *data, size_t size, uint64_t points, int has_max, uint64_t max_scale,
                                     char out[SERVER_ETAG_SIZE])
{
    if (!has_max) {
        server_etag_compute(data, size, 1, points, out);
        return;
    }
    uint64_t h1 = UINT64_C(14695981039346656037);
    uint64_t h2 = UINT64_C(0x243f6a8885a308d3);
    if (size > 0 && data != NULL)
        hash_bytes(&h1, &h2, (const unsigned char *)data, size);
    unsigned char meta[26];
    uint64_t sz64 = (uint64_t)size;
    for (int i = 0; i < 8; i++)
        meta[i] = (unsigned char)(sz64 >> (8 * i));
    meta[8] = 1u;
    for (int i = 0; i < 8; i++)
        meta[9 + i] = (unsigned char)(points >> (8 * i));
    meta[17] = 'M';
    for (int i = 0; i < 8; i++)
        meta[18 + i] = (unsigned char)(max_scale >> (8 * i));
    hash_bytes(&h1, &h2, meta, sizeof meta);
    h1 = mix64(h1 ^ (h2 >> 13));
    h2 = mix64(h2 ^ (h1 << 7));
    snprintf(out, SERVER_ETAG_SIZE, "\"%016" PRIx64 "-%016" PRIx64 "\"", h1, h2);
}

static void hash_u32_le(uint64_t *h1, uint64_t *h2, uint32_t v)
{
    unsigned char b[4];
    for (int i = 0; i < 4; i++)
        b[i] = (unsigned char)(v >> (8 * i));
    hash_bytes(h1, h2, b, 4u);
}

static void hash_u64_le(uint64_t *h1, uint64_t *h2, uint64_t v)
{
    unsigned char b[8];
    for (int i = 0; i < 8; i++)
        b[i] = (unsigned char)(v >> (8 * i));
    hash_bytes(h1, h2, b, 8u);
}

static void hash_tlv(uint64_t *h1, uint64_t *h2, unsigned char tag, const void *data, size_t len)
{
    hash_bytes(h1, h2, &tag, 1u);
    hash_u64_le(h1, h2, (uint64_t)len);
    if (len > 0u && data != NULL)
        hash_bytes(h1, h2, (const unsigned char *)data, len);
}

int server_render_fingerprint_with(const char *version, const char *src_hash, uint64_t *fp1_out, uint64_t *fp2_out)
{
    if (fp1_out == NULL || fp2_out == NULL)
        return -1;
    uint64_t *counts = calloc(RENDER_PIXELS, sizeof *counts);
    if (counts == NULL)
        return -1;

    /* Probe 1: 16-color indexed tile (exercises PLTE + tRNS + indexed deflate path). */
    for (size_t i = 0u; i < 16u; i++)
        counts[i * 257u] = (uint64_t)(i * 60u + 1u);
    unsigned char *png1 = NULL;
    size_t sz1 = 0u;
    if (render_png(counts, 1000u, &png1, &sz1) != 0) {
        free(counts);
        return -1;
    }

    /* Probe 2: >255-color tile (exercises automatic 32-bit RGBA fallback + RGBA deflate path). */
    memset(counts, 0, RENDER_PIXELS * sizeof *counts);
    for (size_t i = 0u; i < 1000u; i++)
        counts[i] = (uint64_t)(i + 1u);
    unsigned char *png2 = NULL;
    size_t sz2 = 0u;
    if (render_png(counts, 1000u, &png2, &sz2) != 0) {
        free(png1);
        free(counts);
        return -1;
    }

    uint64_t h1 = UINT64_C(14695981039346656037);
    uint64_t h2 = UINT64_C(0x243f6a8885a308d3);
    const char *ver = version != NULL ? version : "";
    const char *sh = src_hash != NULL ? src_hash : "";
    const char *abi = render_abi();
    const char *zver = zlibVersion();
    hash_tlv(&h1, &h2, 'V', ver, strlen(ver));
    hash_tlv(&h1, &h2, 'S', sh, strlen(sh));
    hash_tlv(&h1, &h2, 'A', abi, strlen(abi));
    hash_tlv(&h1, &h2, 'Z', zver, strlen(zver));
    hash_tlv(&h1, &h2, '1', png1, sz1);
    hash_tlv(&h1, &h2, '2', png2, sz2);
    *fp1_out = mix64(h1 ^ (h2 >> 13));
    *fp2_out = mix64(h2 ^ (h1 << 7));
    free(png2);
    free(png1);
    free(counts);
    return 0;
}

int server_render_fingerprint(uint64_t *fp1_out, uint64_t *fp2_out)
{
    return server_render_fingerprint_with(GPSTILES_VERSION, GPSTILES_RENDER_SRC_HASH, fp1_out, fp2_out);
}

void server_tile_etag_fmt(const char *dataset_id, uint64_t fp1, uint64_t fp2, uint64_t render_fp1, uint64_t render_fp2,
                          unsigned tile_fmt, unsigned zoom, uint32_t x, uint32_t y, int has_time, int64_t t0,
                          int64_t t1, int has_max, uint64_t max_scale, char out[SERVER_ETAG_SIZE], uint64_t *h1_out,
                          uint64_t *h2_out)
{
    uint64_t h1 = UINT64_C(14695981039346656037);
    uint64_t h2 = UINT64_C(0x243f6a8885a308d3);
    unsigned char rtag = tile_fmt != 0u ? 'C' : 'T';
    hash_bytes(&h1, &h2, &rtag, 1u);
    const char *id = dataset_id != NULL ? dataset_id : "";
    hash_tlv(&h1, &h2, 'D', id, strlen(id));
    hash_u64_le(&h1, &h2, fp1);
    hash_u64_le(&h1, &h2, fp2);
    hash_u64_le(&h1, &h2, render_fp1);
    hash_u64_le(&h1, &h2, render_fp2);
    hash_u32_le(&h1, &h2, (uint32_t)zoom);
    hash_u32_le(&h1, &h2, x);
    hash_u32_le(&h1, &h2, y);
    unsigned char tf = has_time ? 1u : 0u;
    hash_bytes(&h1, &h2, &tf, 1u);
    hash_u64_le(&h1, &h2, has_time ? (uint64_t)t0 : 0u);
    hash_u64_le(&h1, &h2, has_time ? (uint64_t)t1 : 0u);
    if (has_max && tile_fmt == 0u) {
        unsigned char mtag = 'M';
        hash_bytes(&h1, &h2, &mtag, 1u);
        hash_u64_le(&h1, &h2, max_scale);
    }
    h1 = mix64(h1 ^ (h2 >> 13));
    h2 = mix64(h2 ^ (h1 << 7));
    if (h1_out != NULL)
        *h1_out = h1;
    if (h2_out != NULL)
        *h2_out = h2;
    if (out != NULL)
        snprintf(out, SERVER_ETAG_SIZE, "\"%016" PRIx64 "-%016" PRIx64 "\"", h1, h2);
}

void server_tile_etag_ex(const char *dataset_id, uint64_t fp1, uint64_t fp2, uint64_t render_fp1, uint64_t render_fp2,
                         unsigned zoom, uint32_t x, uint32_t y, int has_time, int64_t t0, int64_t t1, int has_max,
                         uint64_t max_scale, char out[SERVER_ETAG_SIZE], uint64_t *h1_out, uint64_t *h2_out)
{
    server_tile_etag_fmt(dataset_id, fp1, fp2, render_fp1, render_fp2, 0u, zoom, x, y, has_time, t0, t1, has_max,
                         max_scale, out, h1_out, h2_out);
}

static int valid_port_str(const char *p, size_t len)
{
    if (len == 0u || len > 5u || p[0] == '0')
        return 0;
    unsigned long pv = 0u;
    for (size_t i = 0u; i < len; i++) {
        if (p[i] < '0' || p[i] > '9')
            return 0;
        pv = pv * 10u + (unsigned long)(p[i] - '0');
    }
    return pv >= 1u && pv <= 65535u;
}

int server_valid_frame_origin(const char *s)
{
    if (s == NULL)
        return 0;
    size_t len = strlen(s);
    if (len == 0u || len > SERVER_MAX_CORS_ORIGIN)
        return 0;
    const char *p = NULL;
    if (len > 7u && memcmp(s, "http://", 7u) == 0)
        p = s + 7u;
    else if (len > 8u && memcmp(s, "https://", 8u) == 0)
        p = s + 8u;
    else
        return 0;
    const char *end = s + len;
    const char *port = memchr(p, ':', (size_t)(end - p));
    const char *hend = port != NULL ? port : end;
    if (hend == p || *p == '.' || *p == '-' || hend[-1] == '.' || hend[-1] == '-')
        return 0;
    for (const char *q = p; q < hend; q++) {
        char c = *q;
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
        if (!ok || (c == '.' && q > p && q[-1] == '.'))
            return 0;
    }
    if (port == NULL)
        return 1;
    return valid_port_str(port + 1, (size_t)(end - (port + 1)));
}

void server_tile_etag(const char *dataset_id, uint64_t fp1, uint64_t fp2, uint64_t render_fp1, uint64_t render_fp2,
                      unsigned zoom, uint32_t x, uint32_t y, int has_time, int64_t t0, int64_t t1,
                      char out[SERVER_ETAG_SIZE], uint64_t *h1_out, uint64_t *h2_out)
{
    server_tile_etag_ex(dataset_id, fp1, fp2, render_fp1, render_fp2, zoom, x, y, has_time, t0, t1, 0, 0u, out, h1_out,
                        h2_out);
}

void server_dataset_vtag(uint64_t fp1, uint64_t fp2, uint64_t render_fp1, uint64_t render_fp2,
                         char out[SERVER_VTAG_LEN + 1])
{
    uint64_t h1 = UINT64_C(14695981039346656037);
    uint64_t h2 = UINT64_C(0x243f6a8885a308d3);
    unsigned char tag = 'v';
    hash_bytes(&h1, &h2, &tag, 1u);
    hash_u64_le(&h1, &h2, fp1);
    hash_u64_le(&h1, &h2, fp2);
    hash_u64_le(&h1, &h2, render_fp1);
    hash_u64_le(&h1, &h2, render_fp2);
    h1 = mix64(h1 ^ (h2 >> 13));
    h2 = mix64(h2 ^ (h1 << 7));
    snprintf(out, SERVER_VTAG_LEN + 1, "%016" PRIx64 "%016" PRIx64, h1, h2);
}

int server_export_rate_step(int64_t *credit_ms, uint64_t *rem_bms, int64_t max_credit_ms, int64_t elapsed_ms,
                            size_t bytes_sent, uint64_t min_bps)
{
    if (credit_ms == NULL || max_credit_ms <= 0 || min_bps == 0u)
        return -1;
    if (elapsed_ms > 0) {
        if (*credit_ms < INT64_MIN + elapsed_ms)
            *credit_ms = INT64_MIN;
        else
            *credit_ms -= elapsed_ms;
    }
    if (bytes_sent > 0u) {
        uint64_t b = (uint64_t)bytes_sent;
        uint64_t rem = rem_bms != NULL ? (*rem_bms % min_bps) : 0u;
        uint64_t refill = 0u;
        if (b > (UINT64_MAX - rem) / 1000u) {
            refill = (uint64_t)max_credit_ms;
            rem = 0u;
        } else {
            uint64_t num = rem + b * 1000u;
            refill = num / min_bps;
            rem = num % min_bps;
        }
        if (refill >= (uint64_t)max_credit_ms || *credit_ms > max_credit_ms - (int64_t)refill) {
            *credit_ms = max_credit_ms;
            rem = 0u;
        } else {
            *credit_ms += (int64_t)refill;
        }
        if (rem_bms != NULL)
            *rem_bms = rem;
    }
    return *credit_ms > 0 ? 0 : -1;
}

int server_apiq_push(struct server_api_queue *q, void *item, int is_count)
{
    if (q == NULL || item == NULL || q->count >= SERVER_MAX_CONNECTIONS)
        return -1;
    if (is_count && q->waiting_counts >= SERVER_COUNT_WAIT_CAP)
        return -1;
    q->items[q->count] = item;
    q->is_count[q->count] = is_count ? 1u : 0u;
    q->count++;
    if (is_count)
        q->waiting_counts++;
    return 0;
}

void *server_apiq_pop(struct server_api_queue *q, int allow_count)
{
    if (q == NULL)
        return NULL;
    for (size_t i = 0u; i < q->count; i++) {
        int is_cnt = q->is_count[i] != 0u;
        if (!allow_count && is_cnt)
            continue;
        void *item = q->items[i];
        for (size_t j = i + 1u; j < q->count; j++) {
            q->items[j - 1u] = q->items[j];
            q->is_count[j - 1u] = q->is_count[j];
        }
        q->count--;
        if (is_cnt && q->waiting_counts > 0u)
            q->waiting_counts--;
        return item;
    }
    return NULL;
}

void server_apiq_remove(struct server_api_queue *q, const void *item)
{
    if (q == NULL || item == NULL)
        return;
    for (size_t i = 0u; i < q->count; i++) {
        if (q->items[i] == item) {
            int is_cnt = q->is_count[i] != 0u;
            for (size_t j = i + 1u; j < q->count; j++) {
                q->items[j - 1u] = q->items[j];
                q->is_count[j - 1u] = q->is_count[j];
            }
            q->count--;
            if (is_cnt && q->waiting_counts > 0u)
                q->waiting_counts--;
            return;
        }
    }
}

/* 1 if trimmed inm_value[0..inm_len) is exactly "*". */
static int is_wildcard_etag(const char *inm_value, size_t inm_len)
{
    size_t a = 0, b = inm_len;
    while (a < b && (inm_value[a] == ' ' || inm_value[a] == '\t'))
        a++;
    while (b > a && (inm_value[b - 1] == ' ' || inm_value[b - 1] == '\t'))
        b--;
    return b - a == 1 && inm_value[a] == '*';
}

/* RFC 9110 §13.1.2 & §8.8.3: validates one If-None-Match field value as a comma-separated #entity-tag list
 * (without standalone `*`, handled by caller). Rejects spaces (0x20) and CTLs inside opaque-tags (`etagc`).
 * Sets *saw_tag = 1 if at least one entity-tag appeared, and *matched = 1 if any tag weak-matched `strong_etag`.
 * Returns 1 if syntactically valid, 0 if malformed. */
static int parse_inm_list(const char *inm_value, size_t inm_len, const char *strong_etag, size_t etag_len,
                          int *saw_tag, int *matched)
{
    size_t i = 0;
    while (i < inm_len) {
        while (i < inm_len && (inm_value[i] == ' ' || inm_value[i] == '\t' || inm_value[i] == ','))
            i++;
        if (i >= inm_len)
            break;
        /* Weak prefix W/ is case-sensitive per RFC 9110 §8.8.3. */
        if (i + 2 <= inm_len && inm_value[i] == 'W' && inm_value[i + 1] == '/')
            i += 2;
        if (i >= inm_len || inm_value[i] != '"')
            return 0;
        size_t start = i++;
        while (i < inm_len && inm_value[i] != '"') {
            unsigned char c = (unsigned char)inm_value[i];
            if (c <= 0x20 || c == 0x7f) /* RFC 9110 §8.8.3 etagc excludes SP (0x20) and CTLs */
                return 0;
            i++;
        }
        if (i >= inm_len)
            return 0; /* unclosed quote */
        size_t end = ++i;
        while (i < inm_len && (inm_value[i] == ' ' || inm_value[i] == '\t'))
            i++;
        if (i < inm_len && inm_value[i] != ',')
            return 0; /* unexpected trailing bytes after closing quote */
        *saw_tag = 1;
        if (strong_etag != NULL && end - start == etag_len && memcmp(inm_value + start, strong_etag, etag_len) == 0)
            *matched = 1;
        if (i < inm_len && inm_value[i] == ',')
            i++;
    }
    return 1;
}

/* RFC 9110 §13.1.2: If-None-Match = "*" / #entity-tag.
 * Validates the ENTIRE field value before accepting a match so malformed lists like `"old", *`,
 * `"a b"`, or `"tag", garbage` never produce a false 304. */
int server_etag_matches(const char *inm_value, size_t inm_len, const char *strong_etag)
{
    if (inm_value == NULL || strong_etag == NULL)
        return 0;
    size_t etag_len = strlen(strong_etag);
    if (etag_len < 2 || strong_etag[0] != '"' || strong_etag[etag_len - 1] != '"')
        return 0;

    if (is_wildcard_etag(inm_value, inm_len))
        return 1;

    int saw_tag = 0, matched = 0;
    if (!parse_inm_list(inm_value, inm_len, strong_etag, etag_len, &saw_tag, &matched))
        return 0;
    return matched;
}

/* ---- Routing ---- */

int server_valid_id(const char *id)
{
    size_t length = strlen(id);
    return length >= 1 && length <= SERVER_MAX_ID &&
           strspn(id, "abcdefghijklmnopqrstuvwxyz0123456789-_") == length;
}

/* Parses 1 to 9 digits from text up to `end`. Returns 0 if ok. */
static int parse_number(const char *text, const char *end, uint32_t *out)
{
    size_t length = (size_t)(end - text);
    if (length == 0 || length > 9)
        return -1;
    uint32_t value = 0;
    for (const char *p = text; p < end; p++) {
        if (*p < '0' || *p > '9')
            return -1;
        value = value * 10 + (uint32_t)(*p - '0');
    }
    *out = value;
    return 0;
}

static const struct dataset *find_dataset(const char *id, size_t length, const struct dataset *datasets, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        if (strlen(datasets[i].id) == length && memcmp(datasets[i].id, id, length) == 0)
            return &datasets[i];
    }
    return NULL;
}

static struct route error_route(enum route_kind kind, const char *message)
{
    return (struct route){.kind = kind, .message = message};
}

static int hex_digit(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* Copies a parameter's value: 1 if it is there, 0 if not, or what is wrong with it. `plus` is what a + stands for: in a text a space, for so programs write
 * one (URLSearchParams, urllib), and else itself. */
enum { QUERY_TWICE = -1, QUERY_TOO_LONG = -2, QUERY_BAD_ESCAPE = -3 };
static int query_text(const char *query, const char *name, char plus, char *out, size_t size)
{
    int found = 0;
    size_t name_length = strlen(name);
    for (const char *p = query; p != NULL && *p != '\0'; p = strchr(p, '&'), p = p != NULL ? p + 1 : NULL) {
        size_t length = strcspn(p, "&");
        if (length <= name_length || p[name_length] != '=' || memcmp(p, name, name_length) != 0)
            continue;
        if (found++)
            return QUERY_TWICE;
        size_t n = 0;
        int too_long = 0;
        for (const char *v = p + name_length + 1; v < p + length; v++) {
            int c = *v == '+' ? plus : (unsigned char)*v;
            if (c == '%') {
                int high = v + 2 < p + length ? hex_digit(v[1]) : -1, low = high >= 0 ? hex_digit(v[2]) : -1;
                if (low < 0)
                    return QUERY_BAD_ESCAPE;
                c = high * 16 + low;
                v += 2;
            }
            if (c == '\0')
                return QUERY_BAD_ESCAPE;
            if (n + 1 >= size)
                too_long = 1;
            else
                out[n++] = (char)c;
        }
        if (too_long)
            return QUERY_TOO_LONG;
        out[n] = '\0';
    }
    return found;
}

static int query_value(const char *query, const char *name, char *out, size_t size)
{
    return query_text(query, name, '+', out, size);
}

static int known_parameters(const char *query, const char *const *allowed)
{
    if (query == NULL || *query == '\0')
        return 1;
    const char *p = query;
    for (;;) {
        size_t seg_len = strcspn(p, "&");
        size_t length = strcspn(p, "=&");
        if (seg_len == 0 || length == 0 || length >= seg_len || p[length] != '=')
            return 0;
        int known = 0;
        for (const char *const *a = allowed; *a != NULL; a++)
            known |= strlen(*a) == length && memcmp(*a, p, length) == 0;
        if (!known)
            return 0;
        if (p[seg_len] == '\0')
            return 1;
        p += seg_len + 1;
    }
}

static int parse_i64(const char *s, int64_t *out)
{
    if (s == NULL || *s == '\0')
        return -1;
    int neg = 0;
    size_t i = 0;
    if (s[0] == '-') {
        neg = 1;
        i = 1;
    }
    if (s[i] == '\0')
        return -1;
    uint64_t lim = neg ? ((uint64_t)INT64_MAX + 1u) : (uint64_t)INT64_MAX;
    uint64_t mag = 0;
    for (; s[i] != '\0'; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        unsigned d = (unsigned)(s[i] - '0');
        if (mag > (lim - d) / 10u)
            return -1;
        mag = mag * 10u + d;
    }
    if (neg)
        *out = mag == ((uint64_t)INT64_MAX + 1u) ? INT64_MIN : -(int64_t)mag;
    else
        *out = (int64_t)mag;
    return 0;
}

static int query_mentions_name(const char *query, const char *name, int *bare_out)
{
    size_t nlen = strlen(name);
    int hits = 0;
    *bare_out = 0;
    for (const char *p = query; p != NULL && *p != '\0'; p = strchr(p, '&'), p = p != NULL ? p + 1 : NULL) {
        size_t seg = strcspn(p, "&");
        size_t klen = strcspn(p, "=&");
        if (klen == nlen && memcmp(p, name, nlen) == 0) {
            hits++;
            if (klen >= seg || p[klen] != '=')
                *bare_out = 1;
        }
    }
    return hits;
}

static int dataset_has_time(const struct dataset *d)
{
    if (d == NULL)
        return 0;
    if (d->manifest != NULL || d->manifest_path != NULL)
        return 1;
    return tilefile_has_time(&d->file);
}

static int parse_time_pair(const char *query, const char *k0, const char *k1, const struct dataset *d, int *has_time,
                           int64_t *t0_out, int64_t *t1_out, const char **why)
{
    *has_time = 0;
    int bare0 = 0, bare1 = 0;
    int m0 = query_mentions_name(query, k0, &bare0);
    int m1 = query_mentions_name(query, k1, &bare1);
    if (m0 == 0 && m1 == 0)
        return 0;
    if (m0 > 1 || m1 > 1) {
        *why = k0[2] == 'b' ? "t0b or t1b is given more than once" : "t0 or t1 is given more than once";
        return -1;
    }
    if (m0 == 0 || m1 == 0) {
        *why = k0[2] == 'b' ? "t0b and t1b must both be set" : "t0 and t1 must both be set";
        return -1;
    }
    if (bare0 || bare1) {
        *why = k0[2] == 'b' ? "t0b and t1b must be whole signed integers" : "t0 and t1 must be whole signed integers";
        return -1;
    }
    char s0[32], s1[32];
    int f0 = query_value(query, k0, s0, sizeof s0);
    int f1 = query_value(query, k1, s1, sizeof s1);
    if (f0 <= 0 || f1 <= 0) {
        *why = f0 == QUERY_BAD_ESCAPE || f1 == QUERY_BAD_ESCAPE
                   ? (k0[2] == 'b' ? "t0b or t1b has a bad %-escape" : "t0 or t1 has a bad %-escape")
                   : (k0[2] == 'b' ? "t0b and t1b must be whole signed integers" : "t0 and t1 must be whole signed integers");
        return -1;
    }
    int64_t t0 = 0, t1 = 0;
    if (parse_i64(s0, &t0) != 0 || parse_i64(s1, &t1) != 0) {
        *why = k0[2] == 'b' ? "t0b and t1b must be whole signed integers" : "t0 and t1 must be whole signed integers";
        return -1;
    }
    if (t0 > t1) {
        *why = k0[2] == 'b' ? "t0b must be <= t1b" : "t0 must be <= t1";
        return -1;
    }
    if (!dataset_has_time(d)) {
        *why = "dataset has no time index";
        return -1;
    }
    *has_time = 1;
    *t0_out = t0;
    *t1_out = t1;
    return 0;
}

static int parse_time_query(const char *query, const struct dataset *d, int *has_time, int64_t *t0_out,
                            int64_t *t1_out, const char **why)
{
    return parse_time_pair(query, "t0", "t1", d, has_time, t0_out, t1_out, why);
}

/* Parses canonical positive base-10 uint64_t `[1-9][0-9]{0,19}` (no leading 0, sign, or overflow). */
static int parse_u64_pos(const char *s, uint64_t *out)
{
    if (s == NULL || s[0] < '1' || s[0] > '9')
        return -1;
    uint64_t v = 0u;
    for (const char *p = s; *p != '\0'; p++) {
        if (*p < '0' || *p > '9')
            return -1;
        uint64_t d = (uint64_t)(*p - '0');
        if (v > (UINT64_MAX - d) / 10u)
            return -1;
        v = v * 10u + d;
    }
    *out = v;
    return 0;
}

static int valid_v_token(const char *s)
{
    if (s == NULL)
        return 0;
    size_t len = strlen(s);
    if (len < 1u || len > SERVER_VTAG_LEN)
        return 0;
    for (size_t i = 0u; i < len; i++) {
        unsigned char ch = (unsigned char)s[i];
        int ok = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_' ||
                 ch == '-';
        if (!ok)
            return 0;
    }
    return 1;
}

/* ?snapshot=V of /count, /histogram and /export.csv. Only its form is checked here. The worker compares it
 * with the view that answers: the one that was current when the request came, even if it had to wait. */
static int parse_snapshot(const char *query, struct route *r, const char **why_out)
{
    int f = query_value(query, "snapshot", r->v_tag, sizeof r->v_tag);
    if (f == 0)
        return 0;
    *why_out = f == QUERY_TWICE        ? "snapshot is given more than once"
               : f == QUERY_BAD_ESCAPE ? "snapshot has a bad %-escape"
                                       : "snapshot must be a version (v) from /api/datasets";
    if (f < 0 || !valid_v_token(r->v_tag))
        return -1;
    *why_out = "dataset has no version (v)";
    r->has_snapshot = 1;
    return r->dataset->manifest_path == NULL && r->dataset->manifest == NULL &&
                   r->dataset->file.format != TILEFILE_FORMAT_V2
               ? -1
               : 0;
}

/* Shared shape-parameter selector for /count, /histogram, and /export.csv (step 37):
 * requires exactly one of bbox or poly. Bbox is parsed inline (unchanged); poly is decoded once
 * into the caller's poly_text (SERVER_POLY_BUF bytes) and validated on workers, never on the reactor. */
static int parse_shape_param(const char *query, struct route *r, char *poly_text, const char **why_out)
{
    int bare_b = 0, bare_p = 0;
    int mb = query_mentions_name(query, "bbox", &bare_b);
    int mp = query_mentions_name(query, "poly", &bare_p);
    if (mb > 0 && mp > 0) {
        *why_out = "specify only one of bbox or poly";
        return -1;
    }
    if (mb == 0 && mp == 0) {
        *why_out = "bbox=west,south,east,north is required";
        return -1;
    }
    if (mb > 0) {
        char text[128];
        int found = query_value(query, "bbox", text, sizeof text);
        if (found < 0) {
            *why_out = found == QUERY_TWICE    ? "bbox is given more than once"
                     : found == QUERY_TOO_LONG ? "bbox is too long (127 characters at most)"
                                               : "bbox has a bad %-escape";
            return -1;
        }
        if (found == 0 || area_parse_bbox(text, &r->box, why_out) != 0)
            return -1;
        return parse_snapshot(query, r, why_out);
    }
    if (mp > 1) {
        *why_out = "poly is given more than once";
        return -1;
    }
    if (bare_p) {
        *why_out = "poly must list 3 to 64 lon,lat vertices";
        return -1;
    }
    if (poly_text == NULL) {
        *why_out = "poly isn't accepted here";
        return -1;
    }
    int found = query_value(query, "poly", poly_text, SERVER_POLY_BUF);
    if (found == QUERY_TOO_LONG) { /* the worker refuses it (422), after the checks that come first */
        poly_text[SERVER_POLY_BUF - 1u] = '\0';
    } else if (found < 0) {
        *why_out = found == QUERY_TWICE ? "poly is given more than once" : "poly has a bad %-escape";
        return -1;
    } else if (found == 0 || poly_text[0] == '\0') {
        *why_out = "poly must list 3 to 64 lon,lat vertices";
        return -1;
    }
    r->has_poly = 1;
    r->poly_text = poly_text;
    return parse_snapshot(query, r, why_out);
}

static struct route histogram_route(const struct dataset *d, const char *query, char *poly_text)
{
    static const char *const hist_names[] = {"bbox", "poly", "bins", "snapshot", NULL};
    if (!known_parameters(query, hist_names))
        return error_route(ROUTE_BAD_REQUEST,
                           "unknown parameter: histogram takes bbox or poly, bins and optional snapshot");
    struct route r = {.kind = ROUTE_HISTOGRAM, .dataset = d};

    char btext[32];
    int fb = query_value(query, "bins", btext, sizeof btext);
    if (fb == QUERY_TWICE)
        return error_route(ROUTE_BAD_REQUEST, "bins is given more than once");
    if (fb <= 0)
        return error_route(ROUTE_BAD_REQUEST,
                           fb == QUERY_BAD_ESCAPE ? "bins has a bad %-escape" : "bins is required (64, 128, or 256)");
    if (strcmp(btext, "64") == 0)
        r.hist_bins = 64u;
    else if (strcmp(btext, "128") == 0)
        r.hist_bins = 128u;
    else if (strcmp(btext, "256") == 0)
        r.hist_bins = 256u;
    else
        return error_route(ROUTE_BAD_REQUEST, "bins must be 64, 128, or 256");

    if (!dataset_has_time(d))
        return error_route(ROUTE_BAD_REQUEST, "dataset has no time index");

    const char *why = "bbox=west,south,east,north is required";
    if (parse_shape_param(query, &r, poly_text, &why) != 0)
        return (struct route){.kind = ROUTE_BAD_REQUEST, .dataset = d, .message = why};
    return r;
}

static struct route hotspots_route(const struct dataset *d, const char *query)
{
    static const char *const hs_names[] = {"bbox", "t0", "t1", "t0b", "t1b", "k", "v", NULL};
    if (!known_parameters(query, hs_names))
        return error_route(ROUTE_BAD_REQUEST,
                           "unknown parameter: hotspots takes optional bbox, t0, t1, t0b, t1b, k, v");
    struct route r = {
        .kind = ROUTE_HOTSPOTS,
        .dataset = d,
        .hotspot_k = 5u,
        .box = {.x0 = 0u, .y0 = 0u, .x1 = UINT32_MAX, .y1 = UINT32_MAX,
                .west = -180.0, .south = -GEO_MAX_LAT, .east = 180.0, .north = GEO_MAX_LAT},
    };
    char text[128];
    const char *why = "bad bbox";
    int found = query_value(query, "bbox", text, sizeof text);
    if (found < 0)
        return error_route(ROUTE_BAD_REQUEST, found == QUERY_TWICE      ? "bbox is given more than once"
                                              : found == QUERY_TOO_LONG ? "bbox is too long (127 characters at most)"
                                                                        : "bbox has a bad %-escape");
    if (found > 0 && area_parse_bbox(text, &r.box, &why) != 0)
        return error_route(ROUTE_BAD_REQUEST, why);
    char ktext[16];
    int fk = query_value(query, "k", ktext, sizeof ktext);
    if (fk == QUERY_TWICE)
        return error_route(ROUTE_BAD_REQUEST, "k is given more than once");
    if (fk < 0)
        return error_route(ROUTE_BAD_REQUEST,
                           fk == QUERY_BAD_ESCAPE ? "k has a bad %-escape" : "k must be an integer from 1 to 8");
    if (fk > 0) {
        uint32_t kv = 0u;
        if (parse_number(ktext, ktext + strlen(ktext), &kv) != 0 || kv < 1u || kv > AREA_HOTSPOTS_MAX)
            return error_route(ROUTE_BAD_REQUEST, "k must be an integer from 1 to 8");
        r.hotspot_k = kv;
    }
    if (parse_time_query(query, d, &r.has_time, &r.t0, &r.t1, &why) != 0)
        return error_route(ROUTE_BAD_REQUEST, why);
    if (parse_time_pair(query, "t0b", "t1b", d, &r.has_diff, &r.t0b, &r.t1b, &why) != 0)
        return error_route(ROUTE_BAD_REQUEST, why);
    if (r.has_diff && !r.has_time)
        return error_route(ROUTE_BAD_REQUEST, "t0b and t1b require t0 and t1");
    char vtext[SERVER_VTAG_LEN + 2];
    int fv = query_value(query, "v", vtext, sizeof vtext);
    if (fv == QUERY_TWICE)
        return error_route(ROUTE_BAD_REQUEST, "v is given more than once");
    if (fv < 0)
        return error_route(ROUTE_BAD_REQUEST,
                           fv == QUERY_BAD_ESCAPE ? "v has a bad %-escape" : "v must be 1 to 32 token characters");
    if (fv > 0) {
        if (!valid_v_token(vtext))
            return error_route(ROUTE_BAD_REQUEST, "v must be 1 to 32 [A-Za-z0-9_-] characters");
        r.has_v = 1;
        memcpy(r.v_tag, vtext, strlen(vtext) + 1u);
    }
    return r;
}

static struct route zonal_route(const struct dataset *d, const char *query)
{
    static const char *const names[] = {"zones", "t0", "t1", "every", "zone", "format", "snapshot", "zv", NULL};
    static const char *const formats[] = {[ZONAL_JSON] = "json", [ZONAL_CSV] = "csv", [ZONAL_SHAPES] = "gpzone"};
    struct route r = {.kind = ROUTE_ZONAL, .dataset = d};
    char text[24] = "json";
    const char *why = NULL;
    if (!known_parameters(query, names))
        return error_route(ROUTE_BAD_REQUEST, "unknown parameter: zonal takes zones, t0, t1, every, zone, format, snapshot, zv");
    const int found = query_value(query, "zones", r.zones, sizeof r.zones);
    if (found < 0 || (found == 0 ? *query != '\0' : !server_valid_id(r.zones)))
        return error_route(ROUTE_BAD_REQUEST, "zones must be one set's name, 1 to 32 of a-z 0-9 - _");
    if (query_text(query, "zone", ' ', r.zone, sizeof r.zone) < 0)
        return error_route(ROUTE_BAD_REQUEST, "zone must be one zone's id, at most 64 bytes");
    if (query_value(query, "zv", r.zv, sizeof r.zv) < 0)
        return error_route(ROUTE_BAD_REQUEST, "zv must be the zones' version from zonal");
    if (query_value(query, "format", text, sizeof text) < 0)
        text[0] = '\0';
    while (strcmp(formats[r.format], text) != 0) {
        if (r.format == ZONAL_SHAPES)
            return error_route(ROUTE_BAD_REQUEST, "format must be json, csv or gpzone");
        r.format++;
    }
    const int every = query_value(query, "every", text, sizeof text);
    if (every < 0 || (every > 0 && parse_u64_pos(text, &r.every) != 0))
        return error_route(ROUTE_BAD_REQUEST, "every must be a whole number of seconds");
    if (parse_time_query(query, d, &r.has_time, &r.t0, &r.t1, &why) != 0 || parse_snapshot(query, &r, &why) != 0)
        return error_route(ROUTE_BAD_REQUEST, why);
    return r;
}

static struct route box_route(enum route_kind kind, const struct dataset *d, const char *query, char *poly_text)
{
    static const char *const count_names[] = {"bbox", "poly", "t0", "t1", "snapshot", NULL};
    static const char *const export_names[] = {"bbox", "poly", "limit", "t0", "t1", "include_time", "snapshot", NULL};
    if (!known_parameters(query, kind == ROUTE_COUNT ? count_names : export_names))
        return error_route(ROUTE_BAD_REQUEST,
                           kind == ROUTE_COUNT
                               ? "unknown parameter: count takes bbox or poly and optional t0, t1, snapshot"
                               : "unknown parameter: export takes bbox or poly, optional limit, t0, t1, include_time, "
                                 "snapshot");
    char text[128];
    const char *why = "bbox=west,south,east,north is required";
    struct route r = {.kind = kind, .dataset = d, .limit = SERVER_MAX_EXPORT};
    int has_limit = query_value(query, "limit", text, sizeof text);
    uint32_t limit;
    if (has_limit == QUERY_TWICE)
        return error_route(ROUTE_BAD_REQUEST, "limit is given more than once");
    if (has_limit != 0 && (has_limit < 0 || parse_number(text, text + strlen(text), &limit) != 0 || limit == 0 ||
                           limit > SERVER_MAX_EXPORT))
        return error_route(ROUTE_BAD_REQUEST, "limit must be a whole number from 1 to 1000000");
    if (has_limit > 0)
        r.limit = limit;
    if (parse_time_query(query, d, &r.has_time, &r.t0, &r.t1, &why) != 0)
        return error_route(ROUTE_BAD_REQUEST, why);
    if (kind == ROUTE_EXPORT) {
        int has_it = query_value(query, "include_time", text, sizeof text);
        if (has_it == QUERY_TWICE)
            return error_route(ROUTE_BAD_REQUEST, "include_time is given more than once");
        if (has_it < 0)
            return error_route(ROUTE_BAD_REQUEST,
                               has_it == QUERY_BAD_ESCAPE ? "include_time has a bad %-escape"
                                                          : "include_time must be 0 or 1");
        if (has_it > 0) {
            if (strcmp(text, "1") == 0) {
                if (!dataset_has_time(d))
                    return error_route(ROUTE_BAD_REQUEST, "dataset has no time index");
                r.include_time = 1;
            } else if (strcmp(text, "0") != 0) {
                return error_route(ROUTE_BAD_REQUEST, "include_time must be 0 or 1");
            }
        }
    }
    if (parse_shape_param(query, &r, poly_text, &why) != 0)
        return (struct route){.kind = ROUTE_BAD_REQUEST, .dataset = d, .message = why};
    return r;
}

NOINLINE struct route server_route(const char *method, const char *target, const struct dataset *datasets,
                                          size_t count, char *poly_text)
{
    if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0)
        return error_route(ROUTE_BAD_METHOD, "only GET and HEAD are supported");
    size_t length = strcspn(target, "?");
    const char *end = target + length, *query = target[length] == '?' ? target + length + 1 : "";
    static const char api[] = "/api/datasets", tiles[] = "/tiles/", metrics[] = "/metrics", healthz[] = "/healthz";
    if (length == sizeof metrics - 1 && memcmp(target, metrics, length) == 0)
        return (struct route){.kind = ROUTE_METRICS};
    if (length == sizeof healthz - 1 && memcmp(target, healthz, length) == 0)
        return (struct route){.kind = ROUTE_HEALTHZ};
    for (size_t i = 0; i < www_file_count; i++) {
        if (strlen(www_files[i].path) == length && memcmp(www_files[i].path, target, length) == 0)
            return (struct route){.kind = ROUTE_FILE, .file = &www_files[i]};
    }
    if (length == sizeof api - 1 && memcmp(target, api, length) == 0)
        return (struct route){.kind = ROUTE_DATASETS};
    if (length > sizeof api && memcmp(target, api, sizeof api - 1) == 0 && target[sizeof api - 1] == '/') {
        const char *id = target + sizeof api, *slash = memchr(id, '/', (size_t)(end - id));
        const char *id_end = slash != NULL ? slash : end;
        size_t rest = (size_t)(end - id_end);
        enum route_kind kind = rest == 0                                                 ? ROUTE_DATASET
                               : rest == 6 && memcmp(id_end, "/count", 6) == 0           ? ROUTE_COUNT
                               : rest == 6 && memcmp(id_end, "/zonal", 6) == 0           ? ROUTE_ZONAL
                               : rest == 9 && memcmp(id_end, "/hotspots", 9) == 0        ? ROUTE_HOTSPOTS
                               : rest == 10 && memcmp(id_end, "/histogram", 10) == 0     ? ROUTE_HISTOGRAM
                               : rest == 11 && memcmp(id_end, "/export.csv", 11) == 0    ? ROUTE_EXPORT
                               : rest == 14 && memcmp(id_end, "/tilejson.json", 14) == 0 ? ROUTE_TILEJSON
                                                                                         : ROUTE_NOT_FOUND;
        if (kind == ROUTE_NOT_FOUND)
            return error_route(ROUTE_NOT_FOUND, "not found");
        const struct dataset *d = find_dataset(id, (size_t)(id_end - id), datasets, count);
        if (d == NULL)
            return error_route(ROUTE_NOT_FOUND, "unknown dataset");
        if (kind == ROUTE_DATASET)
            return (struct route){.kind = ROUTE_DATASET, .dataset = d};
        if (kind == ROUTE_TILEJSON) {
            if (target[length] == '?')
                return error_route(ROUTE_BAD_REQUEST, "tilejson does not take query parameters");
            return (struct route){.kind = ROUTE_TILEJSON, .dataset = d};
        }
        if (kind == ROUTE_HISTOGRAM)
            return histogram_route(d, query, poly_text);
        if (kind == ROUTE_HOTSPOTS)
            return hotspots_route(d, query);
        if (kind == ROUTE_ZONAL)
            return zonal_route(d, query);
        return box_route(kind, d, query, poly_text);
    }
    if (length > sizeof tiles - 1 && memcmp(target, tiles, sizeof tiles - 1) == 0) {
        const char *part[4], *p = target + sizeof tiles - 1;
        for (int k = 0; k < 4; k++) {
            part[k] = p;
            p = memchr(p, '/', (size_t)(end - p));
            if (k < 3 && p == NULL)
                return error_route(ROUTE_NOT_FOUND, "not found");
            if (k < 3)
                p++;
            else if (p != NULL)
                return error_route(ROUTE_NOT_FOUND, "not found");
        }
        uint8_t tile_fmt = 0u;
        const char *y_end = NULL;
        if (end - part[3] >= 4 && memcmp(end - 4, ".png", 4) == 0) {
            tile_fmt = 0u;
            y_end = end - 4;
        } else if (end - part[3] >= 7 && memcmp(end - 7, ".counts", 7) == 0) {
            tile_fmt = 1u;
            y_end = end - 7;
        } else {
            return error_route(ROUTE_NOT_FOUND, "not found");
        }
        const struct dataset *d = find_dataset(part[0], (size_t)(part[1] - 1 - part[0]), datasets, count);
        if (d == NULL)
            return error_route(ROUTE_NOT_FOUND, "unknown dataset");
        uint32_t zoom, x, y;
        if (parse_number(part[1], part[2] - 1, &zoom) != 0 || parse_number(part[2], part[3] - 1, &x) != 0 ||
            parse_number(part[3], y_end, &y) != 0)
            return error_route(ROUTE_BAD_REQUEST, "bad tile address: zoom, x and y must be whole numbers");
        if (zoom > GEO_MAX_ZOOM || x >> zoom != 0 || y >> zoom != 0)
            return error_route(ROUTE_NOT_FOUND, "no such tile");
        if (tile_fmt == 1u) {
            static const char *const counts_names[] = {"t0", "t1", "v", NULL};
            if (!known_parameters(query, counts_names))
                return error_route(ROUTE_BAD_REQUEST, "counts tiles take optional t0, t1, v");
        } else {
            static const char *const tile_names[] = {"t0", "t1", "t0b", "t1b", "max", "v", NULL};
            if (!known_parameters(query, tile_names))
                return error_route(ROUTE_BAD_REQUEST, "unknown parameter: tile takes optional t0, t1, t0b, t1b, max, v");
        }
        struct route r = {.kind = ROUTE_TILE, .dataset = d, .zoom = zoom, .tile_fmt = tile_fmt, .x = x, .y = y};
        const char *why = NULL;
        if (parse_time_query(query, d, &r.has_time, &r.t0, &r.t1, &why) != 0)
            return error_route(ROUTE_BAD_REQUEST, why);
        if (tile_fmt == 0u) {
            if (parse_time_pair(query, "t0b", "t1b", d, &r.has_diff, &r.t0b, &r.t1b, &why) != 0)
                return error_route(ROUTE_BAD_REQUEST, why);
            if (r.has_diff && !r.has_time)
                return error_route(ROUTE_BAD_REQUEST, "t0b and t1b require t0 and t1");
            char mtext[32];
            int fm = query_value(query, "max", mtext, sizeof mtext);
            if (fm == QUERY_TWICE)
                return error_route(ROUTE_BAD_REQUEST, "max is given more than once");
            if (fm < 0)
                return error_route(ROUTE_BAD_REQUEST,
                                   fm == QUERY_BAD_ESCAPE ? "max has a bad %-escape" : "max must be a positive integer");
            if (fm > 0) {
                uint64_t mv = 0u;
                if (parse_u64_pos(mtext, &mv) != 0)
                    return error_route(ROUTE_BAD_REQUEST, "max must be a positive integer (1..18446744073709551615)");
                r.has_max = 1;
                r.max_scale = mv;
            }
        }
        char vtext[SERVER_VTAG_LEN + 2];
        int fv = query_value(query, "v", vtext, sizeof vtext);
        if (fv == QUERY_TWICE)
            return error_route(ROUTE_BAD_REQUEST, "v is given more than once");
        if (fv < 0)
            return error_route(ROUTE_BAD_REQUEST,
                               fv == QUERY_BAD_ESCAPE ? "v has a bad %-escape" : "v must be 1 to 32 token characters");
        if (fv > 0) {
            if (!valid_v_token(vtext))
                return error_route(ROUTE_BAD_REQUEST, "v must be 1 to 32 [A-Za-z0-9_-] characters");
            r.has_v = 1;
            memcpy(r.v_tag, vtext, strlen(vtext) + 1u);
        }
        return r;
    }
    return error_route(ROUTE_NOT_FOUND, "not found");
}

/* ---- Timing, HTTP Date, and Export-Writer Helpers ---- */

struct client {
    int fd;
    int body;
    int http11;
    int idle; /* > 0 during CSV export: each write pushes write_deadline forward by `idle` s */
    struct timespec write_deadline;
    int rate_enforce;       /* 1 once CSV export headers are sent: enforce SERVER_EXPORT_MIN_BPS */
    int64_t credit_ms;      /* token-bucket grace credit remaining (ms) */
    int64_t max_credit_ms;  /* cap on banked credit (ms) so kernel buffer burst can't buy minutes */
    int64_t rate_rem_ns;    /* sub-millisecond remainder accumulator for monotonic timing */
    uint64_t rate_rem_bms;  /* sub-ms byte-millisecond refill remainder (< SERVER_EXPORT_MIN_BPS) */
    uint64_t bytes_written; /* total bytes written to socket for access-log/metrics */
    int slow_abort;         /* 1 when aborted specifically by the slow-export rate floor */
};

static int64_t timespec_diff_ns(const struct timespec *a, const struct timespec *b)
{
    int64_t ds = (int64_t)(b->tv_sec - a->tv_sec);
    int64_t dn = (int64_t)(b->tv_nsec - a->tv_nsec);
    if (ds < 0 || (ds == 0 && dn <= 0))
        return 0;
    if (ds > INT64_MAX / 1000000000LL - 1)
        return INT64_MAX;
    return ds * 1000000000LL + dn;
}

static int ms_left(const struct timespec *deadline)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long long ms = (long long)(deadline->tv_sec - now.tv_sec) * 1000 + (deadline->tv_nsec - now.tv_nsec) / 1000000;
    return ms < 0 ? 0 : ms > 3600000 ? 3600000 : (int)ms;
}

static struct timespec seconds_from_now(int seconds)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += seconds;
    return t;
}

static struct timespec ms_from_now(int ms)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += ms / 1000;
    t.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (t.tv_nsec >= 1000000000L) {
        t.tv_sec++;
        t.tv_nsec -= 1000000000L;
    }
    return t;
}

static int wait_for_ms(int fd, short events, int timeout_ms)
{
    if (timeout_ms < 0)
        timeout_ms = 0;
    struct timespec end;
    clock_gettime(CLOCK_MONOTONIC, &end);
    end.tv_sec += timeout_ms / 1000;
    end.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (end.tv_nsec >= 1000000000L) {
        end.tv_sec++;
        end.tv_nsec -= 1000000000L;
    }
    for (;;) {
        struct pollfd p = {fd, events, 0};
        int ready = poll(&p, 1, ms_left(&end));
        if (ready < 0 && errno == EINTR)
            continue;
        return ready < 0 ? -1 : ready > 0;
    }
}

static int send_all_ex(struct client *c, const void *data, size_t size, int count_rate)
{
    const char *p = data;
    while (size > 0) {
        int wait_ms = ms_left(&c->write_deadline);
        if (c->rate_enforce) {
            if (c->credit_ms <= 0) {
                c->slow_abort = 1;
                return -1;
            }
            if (c->credit_ms < (int64_t)wait_ms)
                wait_ms = (int)c->credit_ms;
        }
        struct timespec t0, t1;
        if (c->rate_enforce)
            clock_gettime(CLOCK_MONOTONIC, &t0);
        int ready = wait_for_ms(c->fd, POLLOUT, wait_ms);
        ssize_t sent = 0;
        int wr_err = 0;
        if (ready == 1) {
            sent = write(c->fd, p, size);
            if (sent < 0)
                wr_err = errno;
            else if (sent > 0)
                c->bytes_written += (uint64_t)sent;
        }
        if (c->rate_enforce) {
            clock_gettime(CLOCK_MONOTONIC, &t1);
            int64_t dt_ns = timespec_diff_ns(&t0, &t1) + c->rate_rem_ns;
            int64_t dt_ms = dt_ns / 1000000LL;
            c->rate_rem_ns = dt_ns % 1000000LL;
            size_t credited = (ready == 1 && sent > 0 && count_rate) ? (size_t)sent : 0u;
            if (server_export_rate_step(&c->credit_ms, &c->rate_rem_bms, c->max_credit_ms, dt_ms, credited,
                                        SERVER_EXPORT_MIN_BPS) != 0) {
                c->slow_abort = 1;
                return -1;
            }
        }
        if (ready != 1) {
            if (c->rate_enforce && ready == 0)
                c->slow_abort = 1;
            return -1;
        }
        if (sent < 0 && (wr_err == EINTR || wr_err == EAGAIN || wr_err == EWOULDBLOCK))
            continue;
        if (sent <= 0)
            return -1;
        p += sent;
        size -= (size_t)sent;
        if (c->idle > 0)
            c->write_deadline = seconds_from_now(c->idle);
    }
    return 0;
}

static int send_all(struct client *c, const void *data, size_t size)
{
    return send_all_ex(c, data, size, 0);
}

/* Locale-independent RFC 9110 §5.6.7 IMF-fixdate (UTC). */
static void format_http_date(char out[32])
{
    static const char *const days[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *const months[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                           "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    time_t now = time(NULL);
    struct tm t;
    if (gmtime_r(&now, &t) == NULL || t.tm_wday < 0 || t.tm_wday > 6 || t.tm_mon < 0 || t.tm_mon > 11) {
        snprintf(out, 32, "Thu, 01 Jan 1970 00:00:00 GMT");
        return;
    }
    snprintf(out, 32, "%s, %02d %s %04d %02d:%02d:%02d GMT", days[t.tm_wday], t.tm_mday, months[t.tm_mon],
             t.tm_year + 1900, t.tm_hour, t.tm_min, t.tm_sec);
}

static void format_conn_header(int keep_alive, int idle_timeout, unsigned max_left, char out[96])
{
    if (keep_alive)
        snprintf(out, 96, "Connection: keep-alive\r\nKeep-Alive: timeout=%d, max=%u\r\n", idle_timeout, max_left);
    else
        snprintf(out, 96, "Connection: close\r\n");
}

static const char *status_reason(int status)
{
    static const struct {
        int status;
        const char *reason;
    } reasons[] = {{200, "OK"},
                   {204, "No Content"},
                   {400, "Bad Request"},
                   {403, "Forbidden"},
                   {404, "Not Found"},
                   {405, "Method Not Allowed"},
                   {408, "Request Timeout"},
                   {409, "Conflict"},
                   {414, "URI Too Long"},
                   {422, "Unprocessable Content"},
                   {431, "Request Header Fields Too Large"},
                   {500, "Internal Server Error"},
                   {503, "Service Unavailable"}};
    for (size_t i = 0; i < sizeof reasons / sizeof reasons[0]; i++) {
        if (reasons[i].status == status)
            return reasons[i].reason;
    }
    return "Error";
}

/* Formats a complete plain-text error response (with Date & Cache-Control: no-store) into `out[cap]`. */
static size_t format_error_response(char *out, size_t cap, int status, const char *message, int send_body,
                                    int keep_alive, int idle_timeout, unsigned max_left, const char *cors_hdr,
                                    int allow_options)
{
    if (status != 404)
        keep_alive = 0;
    if (cors_hdr == NULL)
        cors_hdr = "";
    char date[32], conn_hdr[96], body[160];
    format_http_date(date);
    format_conn_header(keep_alive, idle_timeout, max_left, conn_hdr);
    int bn = snprintf(body, sizeof body, "%d %s\n", status, message);
    size_t blen = bn < 0 ? 0 : (size_t)bn < sizeof body ? (size_t)bn : sizeof body - 1;
    const char *extra = status == 405
                            ? (allow_options ? "Allow: GET, HEAD, OPTIONS\r\nCache-Control: no-store\r\n"
                                             : "Allow: GET, HEAD\r\nCache-Control: no-store\r\n")
                        : status == 503 ? "Retry-After: 1\r\nCache-Control: no-store\r\n"
                                        : "Cache-Control: no-store\r\n";
    int hn = snprintf(out, cap,
                      "HTTP/1.1 %d %s\r\nDate: %s\r\nContent-Type: text/plain; charset=utf-8\r\n"
                      "Content-Length: %zu\r\nX-Content-Type-Options: nosniff\r\n%s%s%s\r\n",
                      status, status_reason(status), date, blen, conn_hdr, extra, cors_hdr);
    if (hn <= 0 || (size_t)hn >= cap)
        return 0;
    size_t total = (size_t)hn;
    if (send_body && blen > 0 && total + blen <= cap) {
        memcpy(out + total, body, blen);
        total += blen;
    }
    return total;
}

/* ---- JSON builder ---- */

static void add(struct text *t, const char *format, ...)
{
    for (int attempt = 0; attempt < 2 && !t->failed; attempt++) {
        va_list args;
        va_start(args, format);
        int n = vsnprintf(t->data == NULL ? NULL : t->data + t->length, t->capacity - t->length, format, args);
        va_end(args);
        if (n < 0) {
            t->failed = 1;
        } else if ((size_t)n < t->capacity - t->length) {
            t->length += (size_t)n;
            return;
        } else {
            size_t capacity = (t->capacity + (size_t)n + 1) * 2;
            char *data = realloc(t->data, capacity);
            if (data == NULL)
                t->failed = 1;
            else {
                t->data = data;
                t->capacity = capacity;
            }
        }
    }
}

static void add_box(struct text *t, const char *name, uint64_t count, uint32_t min_x, uint32_t min_y, uint32_t max_x,
                    uint32_t max_y)
{
    if (count == 0)
        add(t, "\"%s\":null", name);
    else
        add(t, "\"%s\":[%.6f,%.6f,%.6f,%.6f]", name, geo_lon(min_x), geo_lat(max_y), geo_lon(max_x), geo_lat(min_y));
}

static void add_dataset_view(struct text *t, const char *id, const struct tilefile *tf, const struct manifest *man,
                             const char *v_tag)
{
    const struct build_header *h = man != NULL ? &man->header : &tf->header;
    int is_v2 = (man != NULL || tf->format == TILEFILE_FORMAT_V2);
    add(t, "{\"id\":\"%s\",\"points\":%" PRIu64 ",", id, h->count);
    add_box(t, "bounds", h->count, h->min_x, h->min_y, h->max_x, h->max_y);
    add(t, ",");
    add_box(t, "view", h->count, h->view_min_x, h->view_min_y, h->view_max_x, h->view_max_y);
    add(t, ",\"max_zoom\":%d,\"max_pixel\":[", GEO_MAX_ZOOM);
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++)
        add(t, "%" PRIu64 "%s", h->max_pixel_count[z], z < GEO_MAX_ZOOM ? "," : "]");
    add(t, ",\"format\":%d", is_v2 ? 2 : 1);
    if (v_tag != NULL && v_tag[0] != '\0')
        add(t, ",\"v\":\"%s\"", v_tag);
    int64_t tmin = 0, tmax = 0;
    uint32_t tstep = 0, tbits = 0;
    int has_t = man != NULL ? (manifest_time_info(man, &tmin, &tmax, &tstep, &tbits) == 0)
                            : (tilefile_time_info(tf, &tmin, &tmax, &tstep, &tbits) == 0);
    if (has_t && man == NULL) {
        struct gpt2_epoch_slot es;
        if (tilefile_epoch_slot_info(tf, &es))
            tmin = es.t_data_min_q;
    }
    if (has_t) {
        add(t, ",\"time\":{\"min\":%" PRId64 ",\"max\":%" PRId64 ",\"step\":%" PRIu32 ",\"bits\":%" PRIu32 "}",
            tmin, tmax, tstep, tbits);
    }
    uint64_t by_time = 0u;
    if (man != NULL) {
        uint64_t sbs = 0u, pyrs = 0u;
        for (uint32_t i = 0u; i < man->seg_count; i++) {
            sbs += tilefile_superblocks(&man->segs[i].tf);
            pyrs += tilefile_pyramid_tiles(&man->segs[i].tf);
            by_time += gpt2_time_order_bytes(man->segs[i].tf.v2);
        }
        add(t,
            ",\"storage\":{\"bytes\":%" PRIu64 ",\"superblocks\":%" PRIu64 ",\"pyramid_tiles\":%" PRIu64
            ",\"segments\":%" PRIu32 ",\"generation\":%" PRIu64,
            man->total_bytes, sbs, pyrs, man->seg_count, man->generation);
        uint32_t covered = 0u;
        const struct manifest_seg *rollup = manifest_rollup(man, &covered);
        if (rollup != NULL)
            add(t, ",\"rollup_segments\":%" PRIu32 ",\"rollup_bytes\":%" PRIu64, covered, rollup->file_size);
    } else if (tf->format == TILEFILE_FORMAT_V2) {
        add(t, ",\"storage\":{\"bytes\":%" PRIu64 ",\"superblocks\":%" PRIu64 ",\"pyramid_tiles\":%" PRIu64,
            tf->size, tilefile_superblocks(tf), tilefile_pyramid_tiles(tf));
        by_time = gpt2_time_order_bytes(tf->v2);
    }
    if (by_time != 0u)
        add(t, ",\"by_time_bytes\":%" PRIu64, by_time);
    add(t, is_v2 ? "}}" : "}");
}

static void add_tilejson_view(struct text *t, const char *id, const struct tilefile *tf, const struct manifest *man,
                              const char *v_tag, const char *scheme, const char *host, size_t host_len)
{
    const struct build_header *h = man != NULL ? &man->header : &tf->header;
    int is_v2 = (man != NULL || tf->format == TILEFILE_FORMAT_V2);
    int has_v = (v_tag != NULL && v_tag[0] != '\0');
    add(t, "{\"tilejson\":\"3.0.0\",\"name\":\"%s\",\"scheme\":\"xyz\",\"tiles\":[\"%s://%.*s/tiles/%s/{z}/{x}/{y}.png",
        id, scheme, (int)host_len, host, id);
    if (has_v)
        add(t, "?v=%s", v_tag);
    add(t, "\"],\"minzoom\":0,\"maxzoom\":%d", GEO_MAX_ZOOM);
    if (h->count == 0u) {
        add(t, ",\"bounds\":[-180,-85.05112877980659,180,85.05112877980659],\"center\":[0,0,0]");
    } else {
        add(t, ",\"bounds\":[%.6f,%.6f,%.6f,%.6f]", geo_lon(h->min_x), geo_lat(h->max_y), geo_lon(h->max_x),
            geo_lat(h->min_y));
        double cx = (double)h->view_min_x + ((double)h->view_max_x - (double)h->view_min_x) * 0.5;
        double cy = (double)h->view_min_y + ((double)h->view_max_y - (double)h->view_min_y) * 0.5;
        if (cx < (double)h->min_x)
            cx = (double)h->min_x;
        else if (cx > (double)h->max_x)
            cx = (double)h->max_x;
        if (cy < (double)h->min_y)
            cy = (double)h->min_y;
        else if (cy > (double)h->max_y)
            cy = (double)h->max_y;
        uint64_t dx = (uint64_t)h->view_max_x - (uint64_t)h->view_min_x;
        uint64_t dy = (uint64_t)h->view_max_y - (uint64_t)h->view_min_y;
        uint64_t span = dx > dy ? dx : dy;
        unsigned cz = 0u;
        if (span == 0u) {
            cz = 14u;
        } else {
            while (cz < GEO_MAX_ZOOM && (span << (cz + 1u)) <= (UINT64_C(1) << 32))
                cz++;
        }
        add(t, ",\"center\":[%.6f,%.6f,%u]", geo_lon(cx), geo_lat(cy), cz);
    }
    add(t, ",\"gpstiles\":{\"format\":%d", is_v2 ? 2 : 1);
    if (has_v)
        add(t, ",\"v\":\"%s\"", v_tag);
    add(t, ",\"counts\":\"%s://%.*s/tiles/%s/{z}/{x}/{y}.counts", scheme, (int)host_len, host, id);
    if (has_v)
        add(t, "?v=%s", v_tag);
    add(t, "\",\"max_pixel_count\":[");
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++)
        add(t, "%" PRIu64 "%s", h->max_pixel_count[z], z < GEO_MAX_ZOOM ? "," : "]");
    int64_t tmin = 0, tmax = 0;
    uint32_t tstep = 0u, tbits = 0u;
    int has_t = man != NULL ? (manifest_time_info(man, &tmin, &tmax, &tstep, &tbits) == 0)
                            : (tilefile_time_info(tf, &tmin, &tmax, &tstep, &tbits) == 0);
    if (has_t && man == NULL) {
        struct gpt2_epoch_slot es;
        if (tilefile_epoch_slot_info(tf, &es))
            tmin = es.t_data_min_q;
    }
    if (has_t) {
        add(t, ",\"time\":{\"min\":%" PRId64 ",\"max\":%" PRId64 ",\"step\":%" PRIu32 ",\"bits\":%" PRIu32 "}", tmin,
            tmax, tstep, tbits);
    }
    add(t, "}}\n");
}

/* Scans ALL If-None-Match header lines as one combined RFC 9110 §5.2 field value before matching.
 * Rejects malformed lines, mixed wildcard+tag across lines (`"x"\r\nIf-None-Match: *`), empty+wildcard,
 * and duplicate `*`. When `strong_etag != NULL`, matches via weak comparison; when NULL, matches only `*`. */
static int headers_match_etag(const char *headers, size_t headers_len, const char *strong_etag)
{
    size_t etag_len = strong_etag != NULL ? strlen(strong_etag) : 0;
    if (strong_etag != NULL && (etag_len < 2 || strong_etag[0] != '"' || strong_etag[etag_len - 1] != '"'))
        return 0;
    int inm_lines = 0, wildcards = 0, saw_tags = 0, matched = 0;
    const char *p = headers, *end = headers + headers_len;
    while (p < end) {
        const char *cr = memchr(p, '\r', (size_t)(end - p));
        if (cr == NULL || cr + 1 >= end || cr[1] != '\n')
            break;
        size_t len = (size_t)(cr - p);
        const char *colon = memchr(p, ':', len);
        if (colon != NULL && (size_t)(colon - p) == 13 && strncasecmp(p, "If-None-Match", 13) == 0) {
            inm_lines++;
            const char *val = colon + 1;
            size_t vlen = (size_t)(cr - val);
            if (is_wildcard_etag(val, vlen)) {
                wildcards++;
            } else if (!parse_inm_list(val, vlen, strong_etag, etag_len, &saw_tags, &matched)) {
                return 0; /* any malformed If-None-Match line invalidates the combined field */
            }
        }
        p = cr + 2;
    }
    if (wildcards > 0)
        return inm_lines == 1 && wildcards == 1 && !saw_tags;
    return strong_etag != NULL ? matched : 0;
}

int server_headers_match_etag(const char *headers, size_t headers_len, const char *strong_etag)
{
    if (headers == NULL || headers_len == 0u)
        return 0;
    return headers_match_etag(headers, headers_len, strong_etag);
}

static int host_is_allowed_name(const char *host, size_t host_len, const char *const *allow_hosts, size_t allow_count)
{
    if (host == NULL || host_len == 0u || allow_hosts == NULL || allow_count == 0u)
        return 0;
    const char *colon = host[0] == '[' ? NULL : memchr(host, ':', host_len);
    size_t nlen = colon != NULL ? (size_t)(colon - host) : host_len;
    for (size_t i = 0u; i < allow_count; i++) {
        if (allow_hosts[i] != NULL && strlen(allow_hosts[i]) == nlen && strncasecmp(host, allow_hosts[i], nlen) == 0)
            return 1;
    }
    return 0;
}

static int headers_is_https_proto(const char *headers, size_t headers_len)
{
    const char *p = headers, *end = headers + headers_len;
    int seen = 0, is_https = 0;
    while (p < end) {
        const char *cr = memchr(p, '\r', (size_t)(end - p));
        if (cr == NULL || cr + 1 >= end || cr[1] != '\n')
            break;
        size_t len = (size_t)(cr - p);
        const char *colon = memchr(p, ':', len);
        if (colon != NULL && (size_t)(colon - p) == 17u && strncasecmp(p, "X-Forwarded-Proto", 17u) == 0) {
            seen++;
            const char *v = colon + 1;
            size_t vlen = (size_t)(cr - v);
            while (vlen > 0u && (*v == ' ' || *v == '\t')) {
                v++;
                vlen--;
            }
            while (vlen > 0u && (v[vlen - 1u] == ' ' || v[vlen - 1u] == '\t'))
                vlen--;
            if (vlen == 5u && strncasecmp(v, "https", 5u) == 0)
                is_https = 1;
        }
        p = cr + 2;
    }
    return seen == 1 && is_https;
}

/* ---- Streaming CSV export (runs exclusively on the isolated export worker pool) ---- */

struct csv {
    struct client *client;
    const struct area_box *box;
    int64_t t_epoch;
    uint32_t t_step;
    int chunked;
    int failed;
    size_t used;
    char data[65536];
};

static int flush_csv(struct csv *c)
{
    char size[24];
    int n = snprintf(size, sizeof size, "%zx\r\n", c->used);
    if (c->used > 0 && ((c->chunked && send_all_ex(c->client, size, (size_t)n, 0) != 0) ||
                        send_all_ex(c->client, c->data, c->used, 1) != 0 ||
                        (c->chunked && send_all_ex(c->client, "\r\n", 2, 0) != 0)))
        c->failed = 1;
    c->used = 0;
    return c->failed;
}

static int put_degrees(char *out, size_t size, double v, double low, double high, uint32_t unit,
                       uint32_t (*to_unit)(double))
{
    v = v < low ? low : v > high ? high : v;
    int n = 0;
    for (int decimals = 9; decimals <= 30; decimals++) {
        n = snprintf(out, size, "%.*f", decimals, v);
        double back = strtod(out, NULL);
        if (back >= low && back <= high && to_unit(back) == unit)
            break;
    }
    return n;
}

static int add_row(uint32_t x, uint32_t y, void *context)
{
    struct csv *c = context;
    const struct area_box *b = c->box;
    if (sizeof c->data - c->used < 96 && flush_csv(c) != 0)
        return 1;
    char *row = c->data + c->used;
    size_t room = sizeof c->data - c->used;
    double west = b->west == 180.0 ? -180.0 : b->west;
    int n = put_degrees(row, room, geo_lon(x + 0.5), west, b->east, x, geo_world_x);
    row[n] = ',';
    n += 1 + put_degrees(row + n + 1, room - (size_t)n - 1, geo_lat(y + 0.5), b->south, b->north, y, geo_world_y);
    row[n] = '\n';
    c->used += (size_t)n + 1;
    return 0;
}

static int add_row_ts(uint32_t x, uint32_t y, int64_t ts, void *context)
{
    struct csv *c = context;
    const struct area_box *b = c->box;
    if (sizeof c->data - c->used < 144 && flush_csv(c) != 0)
        return 1;
    char *row = c->data + c->used;
    size_t room = sizeof c->data - c->used;
    double west = b->west == 180.0 ? -180.0 : b->west;
    int n = put_degrees(row, room, geo_lon(x + 0.5), west, b->east, x, geo_world_x);
    row[n] = ',';
    n += 1 + put_degrees(row + n + 1, room - (size_t)n - 1, geo_lat(y + 0.5), b->south, b->north, y, geo_world_y);
    row[n] = ',';
    size_t tcap = room - (size_t)n - 2u;
    int tn = text_utc(ts, row + n + 1, tcap);
    if (tn <= 0 || (size_t)tn >= tcap)
        return 1;
    n += 1 + tn;
    row[n] = '\n';
    c->used += (size_t)n + 1;
    return 0;
}

static int add_row_timed(uint32_t x, uint32_t y, uint16_t bkt, void *context)
{
    struct csv *c = context;
    int64_t ts = c->t_epoch + (int64_t)bkt * (int64_t)c->t_step;
    return add_row_ts(x, y, ts, context);
}

static int add_row_man_notime(uint32_t x, uint32_t y, int64_t ts, void *context)
{
    (void)ts;
    return add_row(x, y, context);
}

static int export_send_error(struct client *client, int status, const char *message, const char *cors_hdr,
                             int allow_options)
{
    char buf[1024];
    size_t n = format_error_response(buf, sizeof buf, status, message, client->body, 0, 0, 0, cors_hdr, allow_options);
    if (n == 0)
        return -1;
    return send_all(client, buf, n);
}

static const char *route_kind_name(enum route_kind k)
{
    switch (k) {
    case ROUTE_FILE:
        return "file";
    case ROUTE_DATASETS:
        return "datasets";
    case ROUTE_DATASET:
        return "dataset";
    case ROUTE_TILEJSON:
        return "tilejson";
    case ROUTE_TILE:
        return "tile";
    case ROUTE_COUNT:
        return "count";
    case ROUTE_HISTOGRAM:
        return "histogram";
    case ROUTE_HOTSPOTS:
        return "hotspots";
    case ROUTE_ZONAL:
        return "zonal";
    case ROUTE_EXPORT:
        return "export";
    case ROUTE_METRICS:
        return "metrics";
    case ROUTE_HEALTHZ:
        return "healthz";
    case ROUTE_NOT_FOUND:
        return "not_found";
    case ROUTE_BAD_REQUEST:
        return "bad_request";
    case ROUTE_BAD_METHOD:
        return "bad_method";
    }
    return "other";
}

/* Copies sanitized single-line printable ASCII (0x20..0x7E, excluding '"') into dst[cap]. */
static void log_sanitize(char *dst, size_t cap, const char *src)
{
    if (cap == 0)
        return;
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    for (; i + 1 < cap && src[i] != '\0'; i++) {
        unsigned char ch = (unsigned char)src[i];
        dst[i] = (ch < 0x20u || ch >= 0x7fu || ch == '"') ? ' ' : (char)ch;
    }
    dst[i] = '\0';
}

/* Bounded non-blocking stderr log queues drained by a dedicated logger thread so neither the reactor
 * nor API/export workers can ever block on a stalled stderr pipe. Error diagnostics (64 * 640 B, mutex)
 * always drain ahead of optional --access-log lines (1024 * 256 B lock-free SPSC ring: zero reactor
 * mutex waits!) so high QPS never stalls sockets or drops 5xx diagnostic logs. */
#define LOG_QUEUE_CAP 64u
#define LOG_LINE_MAX 640u
#define ACCESS_LOG_CAP 1024u /* power of 2 for lock-free SPSC masking */
#define ACCESS_LINE_MAX 256u
#define ACCESS_BATCH_MAX 64u

struct log_queue {
    pthread_mutex_t lock;
    pthread_cond_t not_empty;
    char lines[LOG_QUEUE_CAP][LOG_LINE_MAX];
    size_t lens[LOG_QUEUE_CAP];
    size_t head, tail, count;
    uint64_t dropped;
    _Atomic uint64_t err_dropped_total;
    int access_enabled;
    char (*access_lines)[ACCESS_LINE_MAX];
    size_t *access_lens;
    _Atomic size_t access_head; /* consumer-owned (logger thread) */
    _Atomic size_t access_tail; /* producer-owned (reactor thread) */
    _Atomic int log_sleeping;   /* 1 when logger is blocked in cond_timedwait */
    _Atomic uint64_t access_dropped_total;
    int stop;
    int mutex_ready;
    int cond_ready;
};

static int log_queue_init(struct log_queue *q, int access_log)
{
    memset(q, 0, sizeof *q);
    if (pthread_mutex_init(&q->lock, NULL) != 0)
        return -1;
    q->mutex_ready = 1;
    if (pthread_cond_init(&q->not_empty, NULL) != 0) {
        pthread_mutex_destroy(&q->lock);
        q->mutex_ready = 0;
        return -1;
    }
    q->cond_ready = 1;
    if (access_log) {
        q->access_lines = calloc(ACCESS_LOG_CAP, sizeof *q->access_lines);
        q->access_lens = calloc(ACCESS_LOG_CAP, sizeof *q->access_lens);
        if (q->access_lines == NULL || q->access_lens == NULL) {
            free(q->access_lines);
            free(q->access_lens);
            q->access_lines = NULL;
            q->access_lens = NULL;
            pthread_cond_destroy(&q->not_empty);
            pthread_mutex_destroy(&q->lock);
            q->cond_ready = 0;
            q->mutex_ready = 0;
            return -1;
        }
        q->access_enabled = 1;
    }
    return 0;
}

static void log_queue_stop(struct log_queue *q)
{
    if (!q->mutex_ready)
        return;
    pthread_mutex_lock(&q->lock);
    q->stop = 1;
    pthread_cond_broadcast(&q->not_empty);
    pthread_mutex_unlock(&q->lock);
}

static void log_queue_destroy(struct log_queue *q)
{
    free(q->access_lines);
    free(q->access_lens);
    q->access_lines = NULL;
    q->access_lens = NULL;
    q->access_enabled = 0;
    if (q->cond_ready) {
        pthread_cond_destroy(&q->not_empty);
        q->cond_ready = 0;
    }
    if (q->mutex_ready) {
        pthread_mutex_destroy(&q->lock);
        q->mutex_ready = 0;
    }
}

static void write_stderr_all(struct log_queue *q, const char *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(STDERR_FILENO, buf + off, len - off);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                pthread_mutex_lock(&q->lock);
                int stopping = q->stop;
                pthread_mutex_unlock(&q->lock);
                if (stopping)
                    return;
                struct pollfd pfd = {.fd = STDERR_FILENO, .events = POLLOUT, .revents = 0};
                int pr = poll(&pfd, 1, 100);
                if (pr < 0 && errno != EINTR)
                    return;
                if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
                    return;
                continue;
            }
            return;
        }
        if (w == 0)
            return;
        off += (size_t)w;
    }
}

static void *log_worker_main(void *arg)
{
    struct log_queue *q = arg;
    char line[LOG_LINE_MAX];
    char batch[ACCESS_BATCH_MAX * ACCESS_LINE_MAX];
    for (;;) {
        /* 1. Always drain diagnostic error lines ahead of access logs. */
        pthread_mutex_lock(&q->lock);
        if (q->count > 0u) {
            size_t len = q->lens[q->head];
            memcpy(line, q->lines[q->head], len);
            q->head = (q->head + 1u) % LOG_QUEUE_CAP;
            q->count--;
            pthread_mutex_unlock(&q->lock);
            write_stderr_all(q, line, len);
            continue;
        }
        int stopping = q->stop;
        pthread_mutex_unlock(&q->lock);

        /* 2. Drain lock-free SPSC access-log ring in batches without holding q->lock. */
        if (q->access_enabled) {
            size_t head = atomic_load_explicit(&q->access_head, memory_order_relaxed);
            size_t tail = atomic_load_explicit(&q->access_tail, memory_order_acquire);
            if (head != tail) {
                size_t used = 0u;
                size_t taken = 0u;
                while (head != tail && taken < ACCESS_BATCH_MAX) {
                    size_t alen = q->access_lens[head];
                    if (used + alen > sizeof batch)
                        break;
                    memcpy(batch + used, q->access_lines[head], alen);
                    used += alen;
                    head = (head + 1u) & (ACCESS_LOG_CAP - 1u);
                    taken++;
                }
                atomic_store_explicit(&q->access_head, head, memory_order_release);
                if (used > 0u)
                    write_stderr_all(q, batch, used);
                continue;
            }
        }
        if (stopping)
            break;

        /* 3. Sleep until signaled (with 20 ms backstop if reactor's non-blocking trylock skipped signal). */
        pthread_mutex_lock(&q->lock);
        if (q->count == 0u && !q->stop) {
            atomic_store_explicit(&q->log_sleeping, 1, memory_order_release);
            size_t head = atomic_load_explicit(&q->access_head, memory_order_relaxed);
            size_t tail = atomic_load_explicit(&q->access_tail, memory_order_acquire);
            if (!q->access_enabled || head == tail) {
                if (q->access_enabled) {
                    struct timespec ts;
                    clock_gettime(CLOCK_REALTIME, &ts);
                    ts.tv_nsec += 20000000L;
                    if (ts.tv_nsec >= 1000000000L) {
                        ts.tv_sec++;
                        ts.tv_nsec -= 1000000000L;
                    }
                    (void)pthread_cond_timedwait(&q->not_empty, &q->lock, &ts);
                } else {
                    pthread_cond_wait(&q->not_empty, &q->lock);
                }
            }
            atomic_store_explicit(&q->log_sleeping, 0, memory_order_relaxed);
        }
        pthread_mutex_unlock(&q->lock);
    }
    return NULL;
}

static void format_iso_utc(char out[24])
{
    time_t now = time(NULL);
    struct tm tm;
    if (gmtime_r(&now, &tm) == NULL || strftime(out, 24, "%Y-%m-%dT%H:%M:%SZ", &tm) == 0)
        memcpy(out, "1970-01-01T00:00:00Z", 21);
}

/* Enqueues one sanitized structured diagnostic line without blocking the caller.
 * Formats outside the mutex; when full, counts drops and reports them on the next accepted line. */
static void log_http_event(struct log_queue *q, int status, const struct route *r, const char *reason,
                           const char *detail)
{
    if (q == NULL || !q->mutex_ready)
        return;

    const char *rk = r != NULL ? route_kind_name(r->kind) : "other";
    const char *ds = (r != NULL && r->dataset != NULL) ? r->dataset->id : "-";
    char ts[24], clean_reason[96], clean_detail[192], base[LOG_LINE_MAX];
    format_iso_utc(ts);
    log_sanitize(clean_reason, sizeof clean_reason, reason != NULL ? reason : "error");
    log_sanitize(clean_detail, sizeof clean_detail, detail);

    int bn = 0;
    if (r != NULL && r->kind == ROUTE_TILE && clean_detail[0] != '\0') {
        bn = snprintf(base, sizeof base,
                      "gpstiles serve: ts=%s status=%d route=%s dataset=%s z=%u x=%" PRIu32 " y=%" PRIu32
                      " reason=\"%s\" detail=\"%s\"",
                      ts, status, rk, ds, r->zoom, r->x, r->y, clean_reason, clean_detail);
    } else if (r != NULL && r->kind == ROUTE_TILE) {
        bn = snprintf(base, sizeof base,
                      "gpstiles serve: ts=%s status=%d route=%s dataset=%s z=%u x=%" PRIu32 " y=%" PRIu32
                      " reason=\"%s\"",
                      ts, status, rk, ds, r->zoom, r->x, r->y, clean_reason);
    } else if (clean_detail[0] != '\0') {
        bn = snprintf(base, sizeof base,
                      "gpstiles serve: ts=%s status=%d route=%s dataset=%s reason=\"%s\" detail=\"%s\"",
                      ts, status, rk, ds, clean_reason, clean_detail);
    } else {
        bn = snprintf(base, sizeof base, "gpstiles serve: ts=%s status=%d route=%s dataset=%s reason=\"%s\"",
                      ts, status, rk, ds, clean_reason);
    }
    if (bn <= 0)
        return;

    pthread_mutex_lock(&q->lock);
    if (q->count >= LOG_QUEUE_CAP) {
        q->dropped++;
        atomic_fetch_add_explicit(&q->err_dropped_total, 1u, memory_order_relaxed);
        pthread_mutex_unlock(&q->lock);
        return;
    }
    uint64_t dropped = q->dropped;
    q->dropped = 0u;

    char *dst = q->lines[q->tail];
    int n = dropped > 0u ? snprintf(dst, LOG_LINE_MAX, "%s dropped=%" PRIu64 "\n", base, dropped)
                         : snprintf(dst, LOG_LINE_MAX, "%s\n", base);
    if (n > 0) {
        size_t len = (size_t)n < LOG_LINE_MAX ? (size_t)n : LOG_LINE_MAX - 1u;
        if (dst[len - 1u] != '\n')
            dst[len - 1u] = '\n';
        q->lens[q->tail] = len;
        q->tail = (q->tail + 1u) % LOG_QUEUE_CAP;
        q->count++;
        pthread_cond_signal(&q->not_empty);
    }
    pthread_mutex_unlock(&q->lock);
}

/* Lock-free SPSC enqueue called exclusively from the reactor thread: never blocks on any mutex. */
static void log_access_event(struct log_queue *q, enum server_http_method m, const char *route_name,
                             const char *dataset_id, int status, uint64_t bytes, uint64_t dur_us, int is_inline)
{
    if (q == NULL || !q->access_enabled)
        return;
    char ts[24], line[ACCESS_LINE_MAX];
    format_iso_utc(ts);
    const char *method = m == SERVER_METHOD_HEAD ? "HEAD" : m == SERVER_METHOD_GET ? "GET" : "OTHER";
    const char *rk = route_name != NULL ? route_name : "other";
    const char *ds = (dataset_id != NULL && dataset_id[0] != '\0') ? dataset_id : "-";
    int n = snprintf(line, sizeof line,
                     "gpstiles access: ts=%s method=%s route=%s dataset=%s status=%d bytes=%" PRIu64 " dur_us=%" PRIu64
                     " inline=%d\n",
                     ts, method, rk, ds, status, bytes, dur_us, is_inline ? 1 : 0);
    if (n <= 0)
        return;
    size_t len = (size_t)n < sizeof line ? (size_t)n : sizeof line - 1u;
    if (line[len - 1u] != '\n')
        line[len - 1u] = '\n';

    size_t tail = atomic_load_explicit(&q->access_tail, memory_order_relaxed);
    size_t next = (tail + 1u) & (ACCESS_LOG_CAP - 1u);
    size_t head = atomic_load_explicit(&q->access_head, memory_order_acquire);
    if (next == head) {
        atomic_fetch_add_explicit(&q->access_dropped_total, 1u, memory_order_relaxed);
        return;
    }
    memcpy(q->access_lines[tail], line, len);
    q->access_lens[tail] = len;
    atomic_store_explicit(&q->access_tail, next, memory_order_release);

    if (atomic_load_explicit(&q->log_sleeping, memory_order_acquire) != 0) {
        if (pthread_mutex_trylock(&q->lock) == 0) {
            pthread_cond_signal(&q->not_empty);
            pthread_mutex_unlock(&q->lock);
        }
    }
}

enum export_abort_kind {
    EXPORT_ABORT_NONE = 0,
    EXPORT_ABORT_SLOW = 1,
    EXPORT_ABORT_ERR = 2
};

/* Refcounted immutable snapshot of an active .gpsm manifest (Step 38).
 * Created by startup or reload_worker_main; retained/released strictly on the reactor thread.
 * When refcount hits 0 during serving, teardown is queued off-reactor onto reload_worker_main. */
#define DSVIEW_PURGE_RING 256u

struct dsview {
    _Atomic uint32_t refs;
    struct manifest *man;
    struct blkcache *cache;
    int owns_man;
    uint32_t fd_count;
    uint64_t fp1;
    uint64_t fp2;
    char v_tag[SERVER_VTAG_LEN + 1];
    char *json;
    size_t json_len;
    char json_etag[SERVER_ETAG_SIZE];
    _Atomic int corrupt_latch;
    _Atomic int mutated_latch;
    _Atomic uint64_t hdr_need_gen;
    _Atomic uint64_t hdr_ok_gen;
    _Atomic int has_purge;
    pthread_mutex_t purge_mu;
    uint64_t purge_ring[DSVIEW_PURGE_RING];
    uint32_t purge_count;
    int purge_overflow;
    struct tilefile_stat_snap man_last_stat;
    struct tilefile_stat_snap seg_last_stats[MANIFEST_MAX_FILES];
    struct dsview *retire_next;
};

static void dsview_drain_purge(struct dsview *v);

static struct dsview *dsview_retain(struct dsview *v)
{
    if (v != NULL)
        atomic_fetch_add_explicit(&v->refs, 1u, memory_order_relaxed);
    return v;
}

static void dsview_destroy_now(struct dsview *v, _Atomic uint64_t *live_fds)
{
    if (v == NULL)
        return;
    uint32_t fds = v->fd_count;
    if (v->man != NULL)
        dsview_drain_purge(v);
    if (v->owns_man && v->man != NULL)
        manifest_close(v->man);
    pthread_mutex_destroy(&v->purge_mu);
    free(v->json);
    free(v);
    if (live_fds != NULL && fds > 0u)
        atomic_fetch_sub_explicit(live_fds, (uint64_t)fds, memory_order_acq_rel);
}

static void dsview_release(struct dsview *v)
{
    if (v == NULL)
        return;
    if (atomic_fetch_sub_explicit(&v->refs, 1u, memory_order_acq_rel) == 1u)
        dsview_destroy_now(v, NULL);
}

static struct dsview *dsview_create(const char *ds_id, struct manifest *man, struct blkcache *cache, int owns_man,
                                    uint64_t render_fp1, uint64_t render_fp2)
{
    struct dsview *v = calloc(1u, sizeof *v);
    if (v == NULL)
        return NULL;
    if (pthread_mutex_init(&v->purge_mu, NULL) != 0) {
        free(v);
        return NULL;
    }
    atomic_init(&v->refs, 1u);
    v->man = man;
    v->cache = cache;
    v->owns_man = owns_man;
    v->fd_count = owns_man ? (1u + man->file_count) : 0u;
    v->fp1 = man->fp1;
    v->fp2 = man->fp2;
    v->man_last_stat = man->manifest_stat;
    for (uint32_t i = 0u; i < man->file_count; i++)
        v->seg_last_stats[i] = man->segs[i].tf.open_stat;
    server_dataset_vtag(v->fp1, v->fp2, render_fp1, render_fp2, v->v_tag);
    struct text t = {NULL, 0, 0, 0};
    add_dataset_view(&t, ds_id, NULL, man, v->v_tag);
    add(&t, "\n");
    if (t.failed || t.data == NULL) {
        free(t.data);
        pthread_mutex_destroy(&v->purge_mu);
        free(v);
        return NULL;
    }
    v->json = t.data;
    v->json_len = t.length;
    server_etag_compute(v->json, v->json_len, 0, 0, v->json_etag);
    return v;
}

static void dsview_drain_purge(struct dsview *v)
{
    if (v == NULL || v->man == NULL)
        return;
    if (atomic_load_explicit(&v->has_purge, memory_order_acquire) == 0)
        return;
    uint64_t ids[DSVIEW_PURGE_RING];
    uint32_t n = 0u;
    int ovf = 0;
    pthread_mutex_lock(&v->purge_mu);
    n = v->purge_count;
    if (n > DSVIEW_PURGE_RING)
        n = DSVIEW_PURGE_RING;
    if (n > 0u)
        memcpy(ids, v->purge_ring, (size_t)n * sizeof ids[0]);
    ovf = v->purge_overflow;
    v->purge_count = 0u;
    v->purge_overflow = 0;
    atomic_store_explicit(&v->has_purge, 0, memory_order_release);
    pthread_mutex_unlock(&v->purge_mu);
    if (ovf && v->cache != NULL) {
        blkcache_clear(v->cache);
    } else if (n > 0u) {
        manifest_purge_cache_ids(v->man, ids, n);
    }
}

static const char *ds_latch_reason(const _Atomic int *ds_corrupt, const _Atomic int *ds_mutated)
{
    if (ds_corrupt != NULL && atomic_load_explicit(ds_corrupt, memory_order_acquire) != 0)
        return "corrupt dataset";
    if (ds_mutated != NULL && atomic_load_explicit(ds_mutated, memory_order_acquire) != 0)
        return "mutated dataset";
    return NULL;
}

/* Generation-stamped ctime header verification: advances hdr_ok_gen monotonically via CAS up to the
 * specific generation verified so an older check can never clear a newer concurrent ctime event. */
static int verify_pending_hdr(const struct tilefile *tf, const struct manifest *man, _Atomic uint64_t *need_gen,
                              _Atomic uint64_t *ok_gen)
{
    if (need_gen == NULL || ok_gen == NULL)
        return 0;
    uint64_t need = atomic_load_explicit(need_gen, memory_order_acquire);
    if (need <= atomic_load_explicit(ok_gen, memory_order_acquire))
        return 0;
    int vrc = man != NULL ? manifest_verify_open_headers(man) : tilefile_verify_open_header(tf);
    if (vrc != 0)
        return -1;
    uint64_t cur = atomic_load_explicit(ok_gen, memory_order_relaxed);
    while (cur < need &&
           !atomic_compare_exchange_weak_explicit(ok_gen, &cur, need, memory_order_release, memory_order_relaxed)) {
    }
    return 0;
}

/* Direct open-fd health recheck used by export workers before committing polygon statuses or the
 * final chunked terminator (detects in-flight mutations & ctime header tampers without /healthz). */
static const char *export_recheck_file(const struct route *r, const struct manifest *man, const _Atomic int *ds_corrupt,
                                       const _Atomic int *ds_mutated, _Atomic uint64_t *ds_hdr_need,
                                       _Atomic uint64_t *ds_hdr_ok, int *corrupt_out)
{
    const char *bad = ds_latch_reason(ds_corrupt, ds_mutated);
    if (bad != NULL)
        return bad;
    if (verify_pending_hdr(&r->dataset->file, man, ds_hdr_need, ds_hdr_ok) != 0) {
        *corrupt_out = 1;
        return "corrupt dataset";
    }
    if (man != NULL) {
        struct tilefile_stat_snap man_snap = man->manifest_stat;
        struct tilefile_stat_snap seg_snaps[MANIFEST_MAX_FILES];
        for (uint32_t i = 0u; i < man->file_count; i++)
            seg_snaps[i] = man->segs[i].tf.open_stat;
        enum tilefile_stat_cmp sc = manifest_check_stat_all(man, &man_snap, seg_snaps);
        if (sc == TILEFILE_STAT_MUTATED)
            return "mutated dataset";
        if (sc == TILEFILE_STAT_CTIME_ONLY && manifest_verify_open_headers(man) != 0) {
            *corrupt_out = 1;
            return "corrupt dataset";
        }
        return NULL;
    }
    enum tilefile_stat_cmp sc = tilefile_check_stat(&r->dataset->file);
    if (sc == TILEFILE_STAT_MUTATED)
        return "mutated dataset";
    if (sc == TILEFILE_STAT_CTIME_ONLY && r->dataset->file.format == TILEFILE_FORMAT_V2 &&
        tilefile_verify_open_header(&r->dataset->file) != 0) {
        *corrupt_out = 1;
        return "corrupt dataset";
    }
    return NULL;
}

static int export_csv(struct log_queue *log_q, struct client *client, const struct route *r, struct dsview *view,
                      const char *headers, size_t headers_len, int timeout, const char *cors_hdr, int allow_options,
                      const _Atomic int *ds_corrupt, const _Atomic int *ds_mutated, _Atomic uint64_t *ds_purge_id,
                      _Atomic uint64_t *ds_hdr_need, _Atomic uint64_t *ds_hdr_ok, int *status_out, int *corrupt_out,
                      enum export_abort_kind *abort_out, const char *moved)
{
    const struct manifest *man = view != NULL ? view->man : NULL;
    *status_out = 500;
    *corrupt_out = 0;
    *abort_out = EXPORT_ABORT_NONE;
    if (cors_hdr == NULL)
        cors_hdr = "";
    tilefile_clear_error();
    if (view != NULL) {
        dsview_drain_purge(view);
    } else if (ds_purge_id != NULL) {
        uint64_t pid = atomic_exchange_explicit(ds_purge_id, 0u, memory_order_acq_rel);
        if (pid != 0u)
            tilefile_purge_cache_id(&r->dataset->file, pid);
    }
    if (verify_pending_hdr(&r->dataset->file, man, ds_hdr_need, ds_hdr_ok) != 0) {
        *corrupt_out = 1;
        log_http_event(log_q, 500, r, "corrupt dataset", tilefile_last_error());
        (void)export_send_error(client, 500, "corrupt dataset", cors_hdr, allow_options);
        return -1;
    }
    if (moved != NULL) { /* 409, but a damaged file is 500 first, as for a count */
        const char *bad = ds_latch_reason(ds_corrupt, ds_mutated);
        if (bad != NULL)
            log_http_event(log_q, 500, r, bad, NULL);
        else
            *status_out = 409;
        (void)export_send_error(client, *status_out, bad != NULL ? bad : moved, cors_hdr, allow_options);
        return -1;
    }
    struct csv *c = malloc(sizeof *c);
    if (c == NULL) {
        log_http_event(log_q, 500, r, "out of memory", "export buffer allocation failed");
        (void)export_send_error(client, 500, "out of memory", cors_hdr, allow_options);
        return -1;
    }
    int64_t t_epoch = 0;
    uint32_t t_step = 0;
    if (r->include_time && man == NULL && tilefile_time_info(&r->dataset->file, &t_epoch, NULL, &t_step, NULL) != 0) {
        log_http_event(log_q, 500, r, "corrupt dataset", "missing time metadata");
        free(c);
        (void)export_send_error(client, 500, "corrupt dataset", cors_hdr, allow_options);
        return -1;
    }

    int is_wildcard = headers_match_etag(headers, headers_len, NULL);
    struct area_poly_result pres;
    struct manifest_poly_result mpres;
    memset(&pres, 0, sizeof pres);
    memset(&mpres, 0, sizeof mpres);
    uint64_t total = 0u, rows = 0u;
    const char *bad_reason = ds_latch_reason(ds_corrupt, ds_mutated);

    if (r->has_poly) {
        if (bad_reason != NULL) {
            log_http_event(log_q, 500, r, bad_reason, NULL);
            free(c);
            (void)export_send_error(client, 500, bad_reason, cors_hdr, allow_options);
            return -1;
        }
        struct area_polygon poly;
        const char *why = NULL;
        enum area_status pst = area_parse_poly_msg(r->poly_text, &poly, &why);
        if (pst == AREA_OK) {
            struct area_poly_request preq = {
                .has_time = r->has_time,
                .export_rows = 1,
                .include_time = r->include_time,
                .t0 = r->t0,
                .t1 = r->t1,
                .bins = 0u,
                .limit = r->limit > UINT32_MAX ? UINT32_MAX : (uint32_t)r->limit,
            };
            pst = man != NULL ? manifest_poly_query_limits(man, &poly, &preq, NULL, &mpres, &why)
                              : area_poly_query_limits(&r->dataset->file, &poly, &preq, NULL, &pres, &why);
        }
        /* Direct open-fd + latch recheck BEFORE emitting 400/422/304/200 (keeps forensic 500 on AREA_DATA_ERROR). */
        bad_reason = export_recheck_file(r, man, ds_corrupt, ds_mutated, ds_hdr_need, ds_hdr_ok, corrupt_out);
        if (pst != AREA_DATA_ERROR && bad_reason != NULL) {
            log_http_event(log_q, 500, r, bad_reason, NULL);
            free(pres.rows);
            free(mpres.rows);
            free(c);
            (void)export_send_error(client, 500, bad_reason, cors_hdr, allow_options);
            return -1;
        }
        if (pst != AREA_OK) {
            free(pres.rows);
            free(mpres.rows);
            free(c);
            if (pst == AREA_LIMIT || pst == AREA_BAD_POLY) {
                int scode = pst == AREA_LIMIT ? 422 : 400;
                *status_out = scode;
                (void)export_send_error(client, scode, why != NULL ? why : "invalid polygon", cors_hdr, allow_options);
                return -1;
            }
            const char *reason = pst == AREA_NO_MEMORY ? "out of memory"
                               : pst == AREA_IO_ERROR  ? "read error"
                                                       : "corrupt dataset";
            if (pst == AREA_DATA_ERROR)
                *corrupt_out = 1;
            log_http_event(log_q, 500, r, reason, tilefile_last_error());
            (void)export_send_error(client, 500, reason, cors_hdr, allow_options);
            return -1;
        }
        total = man != NULL ? mpres.total : pres.total;
        rows = man != NULL ? mpres.nrows : pres.nrows;
    } else {
        /* Guard v1 mmap against SIGBUS if the backing file was truncated/mutated before export starts. */
        if (man == NULL && r->dataset->file.format != TILEFILE_FORMAT_V2 && bad_reason != NULL) {
            log_http_event(log_q, 500, r, bad_reason, NULL);
            free(c);
            (void)export_send_error(client, 500, bad_reason, cors_hdr, allow_options);
            return -1;
        }
        int area_rc = man != NULL ? manifest_area_count(man, &r->box, r->has_time, r->t0, r->t1, &total)
                      : r->has_time ? area_count_checked_time(&r->dataset->file, &r->box, r->t0, r->t1, &total, NULL)
                                    : area_count_checked(&r->dataset->file, &r->box, &total, NULL);
        if (area_rc != AREA_OK) {
            const char *reason = area_rc == AREA_NO_MEMORY  ? "out of memory"
                               : area_rc == AREA_IO_ERROR ? "read error"
                                                          : "corrupt dataset";
            if (area_rc == AREA_DATA_ERROR)
                *corrupt_out = 1;
            log_http_event(log_q, 500, r, reason, tilefile_last_error());
            free(c);
            (void)export_send_error(client, 500, reason, cors_hdr, allow_options);
            return -1;
        }
        bad_reason = export_recheck_file(r, man, ds_corrupt, ds_mutated, ds_hdr_need, ds_hdr_ok, corrupt_out);
        /* Fail closed before committing headers on any manifest dataset, or on single-file HEAD / wildcard / empty exports
         * (preserving single-file v2 mid-stream abort telemetry expected by Step 20/24 tests). */
        if (bad_reason != NULL && (man != NULL || is_wildcard || !client->body || total == 0u)) {
            log_http_event(log_q, 500, r, bad_reason, NULL);
            free(c);
            (void)export_send_error(client, 500, bad_reason, cors_hdr, allow_options);
            return -1;
        }
        rows = total < r->limit ? total : r->limit;
    }

    char date[32];
    format_http_date(date);
    /* RFC 9110 §13.1.2: If-None-Match: * matches any existing representation even without an ETag. */
    if (is_wildcard) {
        free(pres.rows);
        free(mpres.rows);
        free(c);
        *status_out = 304;
        char head304[1024];
        int m = snprintf(head304, sizeof head304,
                         "HTTP/1.1 304 Not Modified\r\nDate: %s\r\nCache-Control: no-store\r\n"
                         "X-Content-Type-Options: nosniff\r\n%sConnection: close\r\n\r\n",
                         date, cors_hdr);
        return m > 0 && (size_t)m < sizeof head304 && send_all(client, head304, (size_t)m) == 0 ? 0 : -1;
    }

    client->idle = 3 * timeout;
    client->write_deadline = seconds_from_now(client->idle);
    int64_t grace_ms = (int64_t)client->idle * 1000LL;
    if (grace_ms < 3000LL)
        grace_ms = 3000LL;
    if (grace_ms > 30000LL)
        grace_ms = 30000LL;
    char head[1024];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 200 OK\r\nDate: %s\r\nContent-Type: text/csv; charset=utf-8\r\n"
                     "Content-Disposition: attachment; filename=\"%s-export.csv\"\r\n"
                     "Cache-Control: no-store\r\n"
                     "X-Total-Points: %" PRIu64 "\r\nX-Rows: %" PRIu64 "\r\n%s%s"
                     "X-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n",
                     date, r->dataset->id, total, rows, client->http11 ? "Transfer-Encoding: chunked\r\n" : "",
                     cors_hdr);
    static const struct area_box POLY_CSV_BOUNDS = {
        .x0 = 0u, .y0 = 0u, .x1 = UINT32_MAX, .y1 = UINT32_MAX,
        .west = -180.0, .south = -GEO_MAX_LAT, .east = 180.0, .north = GEO_MAX_LAT,
    };
    *c = (struct csv){
        .client = client,
        .box = r->has_poly ? &POLY_CSV_BOUNDS : &r->box,
        .t_epoch = t_epoch,
        .t_step = t_step,
        .chunked = client->http11,
    };
    int ok = 0;
    *status_out = 200;
    if (n > 0 && (size_t)n < sizeof head && send_all(client, head, (size_t)n) == 0) {
        ok = 1;
        if (client->body) {
            /* Enable token-bucket slow-export byte-rate floor after headers are accepted. */
            client->rate_enforce = 1;
            client->max_credit_ms = grace_ms;
            client->credit_ms = grace_ms;
            client->rate_rem_ns = 0;
            client->rate_rem_bms = 0u;
            client->slow_abort = 0;
            if (r->include_time) {
                memcpy(c->data, "lon,lat,time_utc\n", 17);
                c->used = 17;
            } else {
                memcpy(c->data, "lon,lat\n", 8);
                c->used = 8;
            }
            enum area_points_status st = AREA_POINTS_OK;
            int ds_bad = 0;
            if (r->has_poly && man != NULL) {
                for (uint32_t i = 0u; i < mpres.nrows; i++) {
                    if ((i & 1023u) == 0u && ds_latch_reason(ds_corrupt, ds_mutated) != NULL) {
                        ds_bad = 1;
                        break;
                    }
                    int rc_row = r->include_time
                                     ? add_row_ts(mpres.rows[i].x, mpres.rows[i].y, mpres.rows[i].ts_sec, c)
                                     : add_row(mpres.rows[i].x, mpres.rows[i].y, c);
                    if (rc_row != 0)
                        break;
                }
            } else if (r->has_poly) {
                for (uint32_t i = 0u; i < pres.nrows; i++) {
                    if ((i & 1023u) == 0u && ds_latch_reason(ds_corrupt, ds_mutated) != NULL) {
                        ds_bad = 1;
                        break;
                    }
                    int rc_row = r->include_time
                                     ? add_row_timed(pres.rows[i].x, pres.rows[i].y, pres.rows[i].bucket, c)
                                     : add_row(pres.rows[i].x, pres.rows[i].y, c);
                    if (rc_row != 0)
                        break;
                }
            } else if (man != NULL) {
                st = manifest_area_points_export(man, &r->box, r->has_time, r->t0, r->t1, r->include_time, rows,
                                                 r->include_time ? add_row_ts : add_row_man_notime, c, NULL);
            } else if (r->include_time) {
                st = area_points_checked_time_bkt(&r->dataset->file, &r->box, r->has_time, r->t0, r->t1, rows,
                                                  add_row_timed, c, NULL);
            } else {
                st = r->has_time ? area_points_checked_time(&r->dataset->file, &r->box, r->t0, r->t1, rows, add_row, c,
                                                            NULL)
                                 : area_points_checked(&r->dataset->file, &r->box, rows, add_row, c, NULL);
            }
            if (!ds_bad && ds_latch_reason(ds_corrupt, ds_mutated) != NULL)
                ds_bad = 1;
            if (st < 0) {
                if (st == AREA_POINTS_DATA_ERROR)
                    *corrupt_out = 1;
                *abort_out = EXPORT_ABORT_ERR;
                log_http_event(log_q, 200, r, "stream_aborted", tilefile_last_error());
                ok = 0;
            } else if (ds_bad) {
                *abort_out = EXPORT_ABORT_ERR;
                log_http_event(log_q, 200, r, "stream_aborted", "dataset marked corrupt or mutated");
                ok = 0;
            } else if (c->failed || flush_csv(c) != 0) {
                if (client->slow_abort) {
                    char msg[64];
                    snprintf(msg, sizeof msg, "export rate below %u B/s floor", (unsigned)SERVER_EXPORT_MIN_BPS);
                    *abort_out = EXPORT_ABORT_SLOW;
                    log_http_event(log_q, 200, r, "slow_client", msg);
                } else {
                    *abort_out = EXPORT_ABORT_ERR;
                }
                ok = 0;
            } else if (export_recheck_file(r, man, ds_corrupt, ds_mutated, ds_hdr_need, ds_hdr_ok, corrupt_out) !=
                       NULL) {
                /* Direct open-fd + latch recheck after final blocking flush so mid-flush mutations never get 0\r\n\r\n. */
                *abort_out = EXPORT_ABORT_ERR;
                log_http_event(log_q, 200, r, "stream_aborted", "dataset marked corrupt or mutated");
                ok = 0;
            } else if (c->chunked && send_all_ex(client, "0\r\n\r\n", 5, 0) != 0) {
                *abort_out = client->slow_abort ? EXPORT_ABORT_SLOW : EXPORT_ABORT_ERR;
                ok = 0;
            }
        }
    } else {
        *abort_out = EXPORT_ABORT_ERR;
    }
    free(pres.rows);
    free(mpres.rows);
    free(c);
    return ok ? 0 : -1;
}

/* ---- Request head parsing (RFC 9112, smuggling-safe, pipelining-safe) ---- */

static int safe_host_ex(const char *value, size_t length, const char *const *allow_hosts, size_t allow_host_count)
{
    char name[140];
    if (length == 0 || length >= sizeof name)
        return 0;
    memcpy(name, value, length);
    name[length] = '\0';
    char *port = name[0] == '[' ? strchr(name, ']') : strchr(name, ':');
    if (port != NULL && name[0] == '[')
        port++;
    if (port != NULL && *port != '\0') {
        if (*port != ':' || !valid_port_str(port + 1, strlen(port + 1)))
            return 0;
        *port = '\0';
    }
    struct in_addr address;
    if (strcasecmp(name, "localhost") == 0 || strcmp(name, "[::1]") == 0 || inet_pton(AF_INET, name, &address) == 1)
        return 1;
    for (size_t i = 0u; i < allow_host_count; i++) {
        if (allow_hosts[i] != NULL && strcasecmp(name, allow_hosts[i]) == 0)
            return 1;
    }
    return 0;
}

struct request {
    char *method, *target;
    const char *headers;
    size_t headers_len;
    int http11;
    const char *host;
    size_t host_length;
    int saw_close;
    int saw_keep_alive;
    int has_body; /* 1 if Transfer-Encoding or non-zero Content-Length was present */
};

static int is_token(const char *text, size_t length)
{
    for (size_t i = 0; i < length; i++) {
        char c = text[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              (c != '\0' && strchr("!#$%&'*+-.^_`|~", c) != NULL)))
            return 0;
    }
    return length > 0;
}

static int no_controls(const char *text, size_t length)
{
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)text[i];
        if ((c < 0x20 && c != '\t') || c == 0x7f)
            return 0;
    }
    return 1;
}

static int valid_target(const char *text, size_t length)
{
    if (length == 0 || text[0] != '/')
        return 0;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)text[i];
        if (c <= 0x20 || c == 0x7f)
            return 0; /* rejects SP, HTAB, and all control bytes */
    }
    return 1;
}

/* Validates one Transfer-Encoding header line as a comma-separated list of transfer-coding tokens and
 * tracks whether the last non-empty coding is "chunked" and how many times "chunked" appeared (RFC 9112 §6.3).
 * Returns 1 if valid (at least one valid token), 0 if malformed. */
static int parse_te_tokens(const char *val, size_t len, int *last_is_chunked, int *chunked_count)
{
    size_t i = 0;
    int tokens = 0;
    while (i < len) {
        while (i < len && (val[i] == ' ' || val[i] == '\t' || val[i] == ','))
            i++;
        if (i >= len)
            break;
        size_t start = i;
        while (i < len && val[i] != ',')
            i++;
        size_t end = i;
        while (end > start && (val[end - 1] == ' ' || val[end - 1] == '\t'))
            end--;
        size_t tlen = end - start;
        if (!is_token(val + start, tlen))
            return 0;
        tokens++;
        if (tlen == 7 && strncasecmp(val + start, "chunked", 7) == 0) {
            *last_is_chunked = 1;
            (*chunked_count)++;
        } else {
            *last_is_chunked = 0;
        }
    }
    return tokens > 0;
}

static void parse_connection_tokens(const char *val, size_t len, int *saw_close, int *saw_keep_alive)
{
    size_t i = 0;
    while (i < len) {
        while (i < len && (val[i] == ' ' || val[i] == '\t' || val[i] == ','))
            i++;
        size_t start = i;
        while (i < len && val[i] != ',')
            i++;
        size_t end = i;
        while (end > start && (val[end - 1] == ' ' || val[end - 1] == '\t'))
            end--;
        size_t tlen = end - start;
        if (tlen == 5 && strncasecmp(val + start, "close", 5) == 0)
            *saw_close = 1;
        else if (tlen == 10 && strncasecmp(val + start, "keep-alive", 10) == 0)
            *saw_keep_alive = 1;
    }
}

/* Parses head[0..head_len) in place without touching bytes at or past head_len (preserves pipelined suffix).
 * Precondition: head_len >= 4, head ends with "\r\n\r\n", and head[0..head_len) contains no NUL byte. */
static const char *parse_head(char *head, size_t head_len, struct request *r)
{
    memset(r, 0, sizeof *r);
    char *headers_end = head + head_len - 2; /* points at the final "\r\n" */
    char *line_end = NULL;
    for (char *p = head; p < headers_end; p++) {
        if (*p == '\r') {
            if (p + 1 < headers_end && p[1] == '\n') {
                line_end = p;
                break;
            }
            return "bad request line";
        }
        if (*p == '\n')
            return "bad request line";
    }
    if (line_end == NULL)
        return "bad request line";
    char *space = memchr(head, ' ', (size_t)(line_end - head));
    char *space2 = space != NULL ? memchr(space + 1, ' ', (size_t)(line_end - (space + 1))) : NULL;
    if (space == NULL || space2 == NULL || !is_token(head, (size_t)(space - head)) ||
        !valid_target(space + 1, (size_t)(space2 - space - 1)) || line_end - (space2 + 1) != 8 ||
        (memcmp(space2 + 1, "HTTP/1.0", 8) != 0 && memcmp(space2 + 1, "HTTP/1.1", 8) != 0))
        return "bad request line";
    r->http11 = space2[8] == '1';
    *space = '\0';
    *space2 = '\0';
    r->method = head;
    r->target = space + 1;
    r->headers = line_end + 2;
    r->headers_len = (size_t)(headers_end - r->headers);

    int hosts = 0, cl_count = 0, saw_te = 0, te_last_chunked = 0, te_chunked_count = 0, cl_nonzero = 0;
    const char *line = r->headers;
    while (line < headers_end) {
        const char *cr = NULL;
        for (const char *p = line; p < headers_end; p++) {
            if (*p == '\r') {
                if (p + 1 < headers_end && p[1] == '\n') {
                    cr = p;
                    break;
                }
                return "bad header line";
            }
            if (*p == '\n')
                return "bad header line";
        }
        if (cr == NULL)
            return "bad header line";
        size_t length = (size_t)(cr - line);
        const char *colon = memchr(line, ':', length);
        if (colon == NULL)
            return "bad header line";
        size_t name = (size_t)(colon - line);
        if (!is_token(line, name) || !no_controls(colon + 1, length - name - 1))
            return "bad header line";
        const char *value = colon + 1;
        size_t value_len = (size_t)(cr - value);
        while (value_len > 0 && (*value == ' ' || *value == '\t')) {
            value++;
            value_len--;
        }
        while (value_len > 0 && (value[value_len - 1] == ' ' || value[value_len - 1] == '\t'))
            value_len--;

        if (name == 4 && strncasecmp(line, "Host", 4) == 0) {
            r->host = value;
            r->host_length = value_len;
            hosts++;
        } else if (name == 10 && strncasecmp(line, "Connection", 10) == 0) {
            parse_connection_tokens(value, value_len, &r->saw_close, &r->saw_keep_alive);
        } else if (name == 17 && strncasecmp(line, "Transfer-Encoding", 17) == 0) {
            if (!parse_te_tokens(value, value_len, &te_last_chunked, &te_chunked_count))
                return "bad Transfer-Encoding";
            saw_te = 1;
        } else if (name == 14 && strncasecmp(line, "Content-Length", 14) == 0) {
            if (++cl_count > 1 || value_len == 0)
                return "bad Content-Length";
            for (size_t k = 0; k < value_len; k++) {
                if (value[k] < '0' || value[k] > '9')
                    return "bad Content-Length";
                if (value[k] != '0')
                    cl_nonzero = 1;
            }
        }
        line = cr + 2;
    }
    if (saw_te && (cl_count > 0 || !te_last_chunked || te_chunked_count != 1))
        return "bad Transfer-Encoding";
    if (hosts > 1 || (r->http11 && hosts == 0))
        return "HTTP/1.1 needs exactly one Host header";
    r->has_body = saw_te || cl_nonzero;
    return NULL;
}

/* ---- Reactor + Fixed API Worker Pool + Isolated Export Worker Pool ---- */

enum conn_state {
    CONN_FREE = 0,
    CONN_READING,     /* reactor POLLIN: reading request head (deadline = req start + timeout) */
    CONN_IDLE,        /* reactor POLLIN: keep-alive idle wait (deadline = now + idle_timeout) */
    CONN_RELOAD_WAIT, /* reactor POLLIN: waiting for dedicated reload worker to finish .gpsm hot-reload */
    CONN_API_WAIT,    /* reactor POLLIN: queued API request waiting for free worker; confirmed RST dropped pre-render */
    CONN_IN_API,      /* owned exclusively by API worker pool (pure CPU/disk, never touches fd) */
    CONN_WRITING_RESP,/* reactor POLLOUT: non-blocking writev(resp_head + resp_body) */
    CONN_EXPORT_WAIT, /* reactor POLLIN: queued export waiting for free export worker (deadline = timeout) */
    CONN_IN_EXPORT,   /* owned exclusively by Export worker pool */
    CONN_WRITING_ERR, /* reactor POLLOUT: non-blocking short reactor-generated error response */
    CONN_LINGER       /* reactor POLLIN: non-blocking post-SHUT_WR drain (<= 1s, <= 64 KiB) */
};

enum worker_outcome {
    OUTCOME_CLOSE_NOW = 0,
    OUTCOME_LINGER,
    OUTCOME_WRITE_RESP
};

/* Reactor-owned Prometheus metric indices (mutated exclusively on the reactor thread: zero locks/races). */
enum metric_route {
    MROUTE_FILE = 0,
    MROUTE_DATASETS,
    MROUTE_DATASET,
    MROUTE_TILEJSON,
    MROUTE_TILE,
    MROUTE_COUNTS_TILE,
    MROUTE_COUNT,
    MROUTE_HISTOGRAM,
    MROUTE_HOTSPOTS,
    MROUTE_ZONAL,
    MROUTE_EXPORT,
    MROUTE_METRICS,
    MROUTE_HEALTHZ,
    MROUTE_OPTIONS,
    MROUTE_ERROR,
    MROUTE_N
};

enum metric_code {
    MCODE_200 = 0,
    MCODE_204,
    MCODE_304,
    MCODE_400,
    MCODE_403,
    MCODE_404,
    MCODE_405,
    MCODE_408,
    MCODE_409,
    MCODE_414,
    MCODE_422,
    MCODE_431,
    MCODE_500,
    MCODE_503,
    MCODE_N
};

enum metric_bypass {
    BYPASS_WILDCARD = 0,
    BYPASS_UNVERIFIED,
    BYPASS_CORRUPT,
    BYPASS_MUTATED,
    BYPASS_CTIME,
    BYPASS_N
};

#define MBUCKET_N 10u

static const char *const MROUTE_NAMES[MROUTE_N] = {
    "file",     "datasets", "dataset", "tilejson", "tile",    "counts_tile", "count",
    "histogram", "hotspots", "zonal", "export",  "metrics",  "healthz", "options",     "error"
};

static const char *const MCODE_NAMES[MCODE_N] = {
    "200", "204", "304", "400", "403", "404", "405", "408", "409", "414", "422", "431", "500", "503"
};

static const char *const MBYPASS_NAMES[BYPASS_N] = {
    "wildcard", "unverified", "corrupt", "mutated", "ctime_changed"
};

static const uint64_t MBUCKET_NS[MBUCKET_N] = {
    100000u, 250000u, 500000u, 1000000u, 2000000u, 5000000u, 10000000u, 50000000u, 250000000u, 1000000000u
};

static const char *const MBUCKET_LE[MBUCKET_N] = {
    "0.0001", "0.00025", "0.0005", "0.001", "0.002", "0.005", "0.01", "0.05", "0.25", "1"
};

static const char WWW_CSP_A[] =
    "Content-Security-Policy: default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self' data: blob:";
static const char WWW_CSP_B[] = "; connect-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors ";

struct server_metrics {
    uint64_t requests_total[MROUTE_N][MCODE_N];
    uint64_t dur_buckets[MROUTE_N][MBUCKET_N]; /* non-cumulative counts per bucket; emitted cumulative */
    uint64_t dur_sum_ns[MROUTE_N];
    uint64_t dur_count[MROUTE_N];
    uint64_t tile_304_inline_total;
    uint64_t tile_304_bypass_total[BYPASS_N];
    uint64_t png_encodes_total;
    uint64_t chunk_reads_total;
    uint64_t export_aborts_slow;
    uint64_t export_aborts_err;
};

/* Per-dataset reactor-local health, fingerprint, and precomputed JSON metadata (keeps struct dataset const). */
struct ds_state {
    int is_v2;
    int is_manifest;
    int dir_fd; /* of the folder that the .gpsm or .gpt2 was opened in (-1: it wasn't opened by its name) */
    const char *manifest_base; /* its name there */
    struct dsview *view; /* reactor-owned active manifest view (NULL for single-file datasets) */
    int reload_inflight;
    int reload_again;
    struct timespec reload_retry_at;
    struct tilefile_stat_snap failed_reload_stat;
    uint64_t fp1;
    uint64_t fp2;
    char v_tag[SERVER_VTAG_LEN + 1]; /* 32-char lowercase hex immutable version token for .gpt2/.gpsm */
    uint64_t gen;        /* monotonic generation (>= 1); incremented on mutation/corruption/ctime/reload for O(1) invalidation */
    uint64_t ctime_gen;  /* generation set on most recent ctime-only event (for bypass_reason telemetry) */
    struct tilefile_stat_snap last_stat; /* re-baselined on ctime-only events so healthy chmod recovers inline 304 */
    int mutated;         /* 1 once fstat() detects dev/ino/size/mtime change or error (permanent fail-closed) */
    int corrupt;         /* fail-closed latch: 1 once any worker confirms CRC/structural corruption */
    _Atomic int corrupt_latch; /* cross-thread mirror read by export workers before sending headers/0-chunk */
    _Atomic int mutated_latch; /* cross-thread mirror read by export workers before sending headers/0-chunk */
    _Atomic uint64_t purge_ds_id; /* previous dataset_id queued for worker blkcache_purge_id */
    _Atomic uint64_t hdr_need_gen; /* generation of latest ctime-only event requiring 512B header re-verification */
    _Atomic uint64_t hdr_ok_gen;   /* highest generation whose 512B open header has been re-verified by a worker */
    char *json;          /* startup-precomputed /api/datasets/{id} JSON (single-file datasets) */
    size_t json_len;
    char json_etag[SERVER_ETAG_SIZE];
};

/* 2-way set-associative reactor-local table of worker-verified .gpt2 tile ETags (16,384 slots, zero locks). */
#define ETAG_CACHE_SETS 8192u

struct etag_slot {
    uint64_t gen; /* matches ds->gen when valid; 0 = empty */
    uint64_t h1;
    uint64_t h2;
    uint32_t ds_idx;
    uint32_t zoom_flags; /* (zoom << 2) | (has_time << 1) | has_max */
    uint32_t x;
    uint32_t y;
    int64_t t0;
    int64_t t1;
    uint64_t max_scale;
};

struct conn {
    int fd;
    enum conn_state state;
    struct timespec deadline;
    struct timespec req_start;

    char buf[SERVER_MAX_REQUEST + 1];
    size_t used;
    size_t scan_pos; /* incremental NUL / CRLFCRLF scan cursor (linear-time O(N)) */
    size_t head_len;
    int skipped_leading_crlf;

    /* Request context captured by reactor before dispatch to worker. */
    struct route route;
    char poly_buf[SERVER_POLY_BUF]; /* per-conn decoded ?poly= storage (untouched on non-poly requests) */
    struct dsview *view; /* reactor-retained manifest view for this request (NULL for single-file datasets) */
    size_t headers_off;
    size_t headers_len;
    size_t host_off;
    size_t host_len;
    int reload_all;      /* 1 when CONN_RELOAD_WAIT is waiting on ROUTE_DATASETS across all manifests */
    int http11;
    int is_head;
    enum server_http_method req_meth;
    int keep_alive;
    unsigned req_count;
    int was_export;
    int was_count;
    enum worker_outcome outcome;
    int pipelined_pending;

    /* Completion tracking: emitted once when wire write completes (or aborts) with exact wire bytes. */
    int completion_pending;
    enum metric_route comp_mroute;
    int comp_status;
    int comp_inline;

    /* Pre-render ETag & generation snapshot carried across worker dispatch (for .gpt2 tiles). */
    int has_pre_etag;
    int v_match; /* 1 when healthy .gpt2 tile request carried matching ?v=<ds->v_tag> */
    size_t ds_idx;
    uint64_t dispatch_gen;
    uint64_t etag_h1;
    uint64_t etag_h2;
    char req_etag[SERVER_ETAG_SIZE];
    uint64_t resp_tile_points;   /* X-Points preserved in case reactor downgrades Cache-Control on ctime race */
    int resp_is_diff;            /* 1 for diff tiles so downgrade preserves X-Points-A and X-Points-B */
    uint64_t resp_tile_points_a; /* X-Points-A preserved for diff tile ctime downgrade */
    uint64_t resp_tile_points_b; /* X-Points-B preserved for diff tile ctime downgrade */
    size_t resp_tile_size;       /* original PNG or JSON byte length (preserved for HEAD/ctime downgrade) */

    /* Per-request telemetry populated by worker and aggregated by reactor on ret_q drain. */
    int resp_status;
    uint64_t resp_bytes;
    int etag_verified;
    int worker_corrupt;
    int worker_png_encoded;
    enum export_abort_kind export_abort;
    struct tilefile_explain worker_ex;
    double worker_dur_ms;

    /* API worker / reactor-inline response payload written non-blockingly in CONN_WRITING_RESP. */
    char resp_head[1536];
    size_t resp_head_len;
    size_t resp_head_sent;
    const unsigned char *resp_body;
    unsigned char *resp_owned_body; /* heap buffer owned by conn; freed by reactor on finish/close */
    size_t resp_body_len;
    size_t resp_body_sent;
    int resp_keep_alive;

    /* Reactor-only non-blocking error / linger / wait state. */
    char err_buf[1024];
    size_t err_len;
    size_t err_sent;
    int linger_after_err;
    size_t linger_dropped;
    int read_closed; /* peer cleanly sent FIN (SHUT_WR) while queued; omit from POLLIN without closing */
};

struct conn_queue {
    pthread_mutex_t lock;
    pthread_cond_t not_empty;
    struct conn **items;
    size_t cap, head, tail, count;
    int stop;
    int mutex_ready;
    int cond_ready;
};

struct reload_req {
    size_t ds_idx;
    int dir_fd;
    const char *base;
    char ds_id[SERVER_MAX_ID + 1];
};

struct reload_done {
    size_t ds_idx;
    int ok;
    int err_errno;
    struct dsview *new_view;
    struct tilefile_stat_snap seen_stat;
    char err[192];
};

struct reload_queue {
    pthread_mutex_t lock;
    pthread_cond_t not_empty;
    struct reload_req reqs[SERVER_MAX_DATASETS];
    size_t req_head, req_tail, req_count;
    struct reload_done dones[SERVER_MAX_DATASETS];
    size_t done_head, done_tail, done_count;
    struct dsview *retire_head;
    struct dsview *retire_tail;
    int stop;
    int ready;
};

struct server_ctx {
    const struct dataset *datasets;
    size_t count;
    int has_manifests;
    struct blkcache *cache;
    _Atomic uint64_t live_view_fds;
    uint64_t reload_reserved_fds;
    uint64_t fd_manifest_budget;
    int timeout;
    int idle_timeout;
    int cors_enabled;
    char cors_hdr[384];
    char www_csp[640];
    char basemap_json[1024]; /* "" or the "basemap" member of /api/datasets (URL <= 512 bytes, credit <= 200) */
    char default_host[64];
    int public_cache;
    const char *const *allow_hosts;
    size_t allow_host_count;
    uint64_t render_fp1;
    uint64_t render_fp2;
    char *www[2]; /* the page alone, and all of its files, unpacked once somebody has asked for them; under www_lock */
    pthread_mutex_t www_lock;
    char *datasets_json;
    size_t datasets_json_len;
    char datasets_etag[SERVER_ETAG_SIZE];
    struct ds_state ds[SERVER_MAX_DATASETS];
    struct etag_slot (*etag_table)[2];
    uint32_t etag_rr;
    struct server_metrics metrics;
    uint64_t base_png_encodes;
    uint64_t base_chunk_reads;
    struct conn_queue api_q;
    struct conn_queue export_q;
    struct conn_queue ret_q;
    struct reload_queue reload_q;
    struct log_queue log_q;
    int wake_pipe[2];
};

static int queue_init(struct conn_queue *q, size_t cap)
{
    memset(q, 0, sizeof *q);
    q->items = calloc(cap, sizeof *q->items);
    if (q->items == NULL)
        return -1;
    if (pthread_mutex_init(&q->lock, NULL) != 0) {
        free(q->items);
        q->items = NULL;
        return -1;
    }
    q->mutex_ready = 1;
    if (pthread_cond_init(&q->not_empty, NULL) != 0) {
        pthread_mutex_destroy(&q->lock);
        q->mutex_ready = 0;
        free(q->items);
        q->items = NULL;
        return -1;
    }
    q->cond_ready = 1;
    q->cap = cap;
    return 0;
}

static void queue_destroy(struct conn_queue *q)
{
    if (q->cond_ready)
        pthread_cond_destroy(&q->not_empty);
    if (q->mutex_ready)
        pthread_mutex_destroy(&q->lock);
    free(q->items);
    memset(q, 0, sizeof *q);
}

static void queue_stop(struct conn_queue *q)
{
    pthread_mutex_lock(&q->lock);
    q->stop = 1;
    pthread_cond_broadcast(&q->not_empty);
    pthread_mutex_unlock(&q->lock);
}

static int queue_push(struct conn_queue *q, struct conn *c, int signal_waiter)
{
    pthread_mutex_lock(&q->lock);
    if (q->count == q->cap) {
        pthread_mutex_unlock(&q->lock);
        return -1;
    }
    q->items[q->tail] = c;
    q->tail = (q->tail + 1u) % q->cap;
    q->count++;
    if (signal_waiter)
        pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->lock);
    return 0;
}

static struct conn *queue_pop_wait(struct conn_queue *q)
{
    pthread_mutex_lock(&q->lock);
    while (q->count == 0 && !q->stop)
        pthread_cond_wait(&q->not_empty, &q->lock);
    if (q->count == 0) {
        pthread_mutex_unlock(&q->lock);
        return NULL;
    }
    struct conn *c = q->items[q->head];
    q->head = (q->head + 1u) % q->cap;
    q->count--;
    pthread_mutex_unlock(&q->lock);
    return c;
}

static struct conn *queue_try_pop(struct conn_queue *q)
{
    pthread_mutex_lock(&q->lock);
    if (q->count == 0) {
        pthread_mutex_unlock(&q->lock);
        return NULL;
    }
    struct conn *c = q->items[q->head];
    q->head = (q->head + 1u) % q->cap;
    q->count--;
    pthread_mutex_unlock(&q->lock);
    return c;
}

static void wake_reactor(const struct server_ctx *s)
{
    unsigned char b = 1;
    ssize_t w = write(s->wake_pipe[1], &b, 1);
    (void)w;
}

/* ---- API Worker Response Assembly (zero socket I/O in worker threads) ---- */

static void set_resp_error(struct conn *c, struct server_ctx *s, int status, const char *message)
{
    if (status >= 500)
        log_http_event(&s->log_q, status, &c->route, message, tilefile_last_error());
    int keep = status == 404 ? c->keep_alive : 0;
    unsigned max_left = SERVER_KEEPALIVE_MAX - c->req_count - 1u;
    size_t n = format_error_response(c->resp_head, sizeof c->resp_head, status, message, !c->is_head, keep,
                                     s->idle_timeout, max_left, s->cors_hdr, s->cors_enabled);
    c->resp_head_len = n;
    c->resp_body = NULL;
    c->resp_owned_body = NULL;
    c->resp_body_len = 0;
    c->resp_keep_alive = keep;
    c->resp_status = status;
    c->resp_bytes = n;
    c->outcome = n > 0 ? OUTCOME_WRITE_RESP : OUTCOME_CLOSE_NOW;
}

static void set_resp_304(struct conn *c, const struct server_ctx *s, const char *etag, const char *cache_control,
                         const char *extra)
{
    char date[32], conn_hdr[96];
    format_http_date(date);
    unsigned max_left = SERVER_KEEPALIVE_MAX - c->req_count - 1u;
    format_conn_header(c->keep_alive, s->idle_timeout, max_left, conn_hdr);
    int n = etag != NULL
                ? snprintf(c->resp_head, sizeof c->resp_head,
                           "HTTP/1.1 304 Not Modified\r\nDate: %s\r\nETag: %s\r\nCache-Control: %s\r\n"
                           "X-Content-Type-Options: nosniff\r\n%s%s%s\r\n",
                           date, etag, cache_control, conn_hdr, extra, s->cors_hdr)
                : snprintf(c->resp_head, sizeof c->resp_head,
                           "HTTP/1.1 304 Not Modified\r\nDate: %s\r\nCache-Control: %s\r\n"
                           "X-Content-Type-Options: nosniff\r\n%s%s%s\r\n",
                           date, cache_control, conn_hdr, extra, s->cors_hdr);
    c->resp_head_len = (n > 0 && (size_t)n < sizeof c->resp_head) ? (size_t)n : 0;
    c->resp_body = NULL;
    c->resp_owned_body = NULL;
    c->resp_body_len = 0;
    c->resp_keep_alive = c->keep_alive;
    c->resp_status = 304;
    c->resp_bytes = 0u;
    c->outcome = c->resp_head_len > 0 ? OUTCOME_WRITE_RESP : OUTCOME_CLOSE_NOW;
}

static void set_resp_204_options(struct conn *c, const struct server_ctx *s)
{
    char date[32], conn_hdr[96];
    format_http_date(date);
    unsigned max_left = SERVER_KEEPALIVE_MAX - c->req_count - 1u;
    format_conn_header(c->keep_alive, s->idle_timeout, max_left, conn_hdr);
    int n = snprintf(c->resp_head, sizeof c->resp_head,
                     "HTTP/1.1 204 No Content\r\nDate: %s\r\n%s"
                     "Access-Control-Allow-Methods: GET, HEAD, OPTIONS\r\n"
                     "Access-Control-Allow-Headers: If-None-Match\r\n"
                     "Access-Control-Max-Age: 86400\r\n"
                     "X-Content-Type-Options: nosniff\r\n%s\r\n",
                     date, s->cors_hdr, conn_hdr);
    c->resp_head_len = (n > 0 && (size_t)n < sizeof c->resp_head) ? (size_t)n : 0;
    c->resp_body = NULL;
    c->resp_owned_body = NULL;
    c->resp_body_len = 0;
    c->resp_keep_alive = c->keep_alive;
    c->resp_status = 204;
    c->resp_bytes = 0u;
    c->outcome = c->resp_head_len > 0 ? OUTCOME_WRITE_RESP : OUTCOME_CLOSE_NOW;
}

/* Takes ownership of `owned_body` (if non-NULL) and prepares a `status` response for the reactor to write. */
static void set_resp_status_body(struct conn *c, const struct server_ctx *s, int status, const char *type,
                                 const char *extra, const unsigned char *body, unsigned char *owned_body, size_t size)
{
    char date[32], conn_hdr[96];
    format_http_date(date);
    unsigned max_left = SERVER_KEEPALIVE_MAX - c->req_count - 1u;
    format_conn_header(c->keep_alive, s->idle_timeout, max_left, conn_hdr);
    int n = snprintf(c->resp_head, sizeof c->resp_head,
                     "HTTP/1.1 %d %s\r\nDate: %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "X-Content-Type-Options: nosniff\r\n%s%s%s\r\n",
                     status, status_reason(status), date, type, size, conn_hdr, extra, s->cors_hdr);
    if (n <= 0 || (size_t)n >= sizeof c->resp_head) {
        free(owned_body);
        c->resp_head_len = 0;
        c->resp_body = NULL;
        c->resp_owned_body = NULL;
        c->resp_body_len = 0;
        c->resp_status = 500;
        c->resp_bytes = 0u;
        c->outcome = OUTCOME_CLOSE_NOW;
        return;
    }
    c->resp_head_len = (size_t)n;
    if (c->is_head || size == 0) {
        free(owned_body);
        c->resp_body = NULL;
        c->resp_owned_body = NULL;
        c->resp_body_len = 0;
        c->resp_bytes = 0u;
    } else {
        c->resp_body = body;
        c->resp_owned_body = owned_body;
        c->resp_body_len = size;
        c->resp_bytes = (uint64_t)size;
    }
    c->resp_keep_alive = c->keep_alive;
    c->resp_status = status;
    c->outcome = OUTCOME_WRITE_RESP;
}

static void set_resp_200(struct conn *c, const struct server_ctx *s, const char *type, const char *extra,
                         const unsigned char *body, unsigned char *owned_body, size_t size)
{
    set_resp_status_body(c, s, 200, type, extra, body, owned_body, size);
}

static double elapsed_ms_since(const struct timespec *start)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0.0;
    return (double)timespec_diff_ns(start, &now) / 1e6;
}

/* The version (v in /api/datasets) of the data that this request is answered from; "" for a .gpt file. */
static const char *answer_version(const struct server_ctx *s, const struct conn *c)
{
    return c->view != NULL ? c->view->v_tag : s->ds[c->ds_idx].v_tag;
}

/* What each tile, count, histogram and list of hotspots says of itself: its Server-Timing, and as X-Snapshot its version, so that whoever
 * puts several answers together knows whether they fit. */
#define ANSWER_HEADERS 224
static void answer_headers(const struct server_ctx *s, const struct conn *c, double dur_ms, int is_inline, char out[ANSWER_HEADERS])
{
    const char *v = answer_version(s, c);
    char snapshot[SERVER_VTAG_LEN + 16] = "";
    if (v[0] != '\0')
        snprintf(snapshot, sizeof snapshot, "X-Snapshot: %s\r\n", v);
    const struct tilefile_explain *ex = &c->worker_ex;
    int n = is_inline ? snprintf(out, ANSWER_HEADERS, "Server-Timing: inline;dur=%.3f, reads;desc=\"0\", hits;desc=\"0\"\r\n%s",
                                 dur_ms, snapshot)
                      : snprintf(out, ANSWER_HEADERS,
                                 "Server-Timing: q;dur=%.3f, reads;desc=\"%" PRIu64 "\", hits;desc=\"%" PRIu64
                                 "\", ranks;desc=\"%" PRIu64 "\"\r\n%s",
                                 dur_ms, ex->chunk_reads, ex->cache_hits, ex->ranks, snapshot);
    if (n <= 0 || n >= ANSWER_HEADERS)
        out[0] = '\0';
}

static void set_resp_text(struct conn *c, struct server_ctx *s, struct text *t, const char *hdrs, size_t hlen, const char *st_hdr, const char *type,
                          const char *cc)
{
    if (t->failed) {
        free(t->data);
        set_resp_error(c, s, 500, "out of memory");
        return;
    }
    char etag[SERVER_ETAG_SIZE];
    server_etag_compute(t->data, t->length, 0, 0, etag);
    memcpy(c->req_etag, etag, sizeof etag);
    c->resp_tile_size = t->length;
    if (headers_match_etag(hdrs, hlen, etag)) {
        free(t->data);
        set_resp_304(c, s, etag, cc, st_hdr);
        return;
    }
    char extra[384];
    int en = snprintf(extra, sizeof extra, "ETag: %s\r\nCache-Control: %s\r\n%s", etag, cc, st_hdr);
    if (en <= 0 || (size_t)en >= sizeof extra)
        snprintf(extra, sizeof extra, "ETag: %s\r\nCache-Control: %s\r\n", etag, cc);
    set_resp_200(c, s, type, extra, (const unsigned char *)t->data, (unsigned char *)t->data, t->length);
}

static void set_resp_json_st(struct conn *c, struct server_ctx *s, struct text *t, const char *hdrs, size_t hlen,
                             const char *st_hdr)
{
    set_resp_text(c, s, t, hdrs, hlen, st_hdr, "application/json", "private, no-cache");
}

static int route_is_count(enum route_kind k)
{
    return k == ROUTE_COUNT || k == ROUTE_HISTOGRAM || k == ROUTE_HOTSPOTS || k == ROUTE_ZONAL;
}

static const char *tile_cache_control(const struct server_ctx *s, const struct conn *c)
{
    if (!c->v_match)
        return "private, no-cache";
    return (s != NULL && s->public_cache) ? "public, max-age=31536000, immutable"
                                          : "private, max-age=31536000, immutable";
}

int server_tile_should_downgrade(int v_match, int status, uint64_t dispatch_gen, uint64_t ds_gen, int corrupt,
                                 int mutated)
{
    return v_match != 0 && (status == 200 || status == 304) && !corrupt && !mutated && dispatch_gen != ds_gen;
}

static size_t format_tile_downgrade_headers(int status, const char *ctype, const char *date, const char *conn_hdr,
                                            const char *cors_hdr, const char *st_hdr, uint64_t tile_points, int is_diff,
                                            uint64_t points_a, uint64_t points_b, size_t tile_size, const char *etag,
                                            char *out, size_t cap)
{
    if (ctype == NULL || date == NULL || conn_hdr == NULL || etag == NULL || out == NULL || cap == 0u)
        return 0u;
    if (cors_hdr == NULL)
        cors_hdr = "";
    if (st_hdr == NULL)
        st_hdr = "";
    int n = 0;
    if (status == 304) {
        n = snprintf(out, cap,
                     "HTTP/1.1 304 Not Modified\r\nDate: %s\r\nETag: %s\r\nCache-Control: private, no-cache\r\n"
                     "X-Content-Type-Options: nosniff\r\n%s%s%s\r\n",
                     date, etag, conn_hdr, cors_hdr, st_hdr);
    } else if (status == 200 && is_diff) {
        n = snprintf(out, cap,
                     "HTTP/1.1 200 OK\r\nDate: %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "X-Content-Type-Options: nosniff\r\n%s%sX-Points: %" PRIu64 "\r\nX-Points-A: %" PRIu64
                     "\r\nX-Points-B: %" PRIu64 "\r\nETag: %s\r\nCache-Control: private, no-cache\r\n%s\r\n",
                     date, ctype, tile_size, conn_hdr, cors_hdr, tile_points, points_a, points_b, etag, st_hdr);
    } else if (status == 200) {
        n = snprintf(out, cap,
                     "HTTP/1.1 200 OK\r\nDate: %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "X-Content-Type-Options: nosniff\r\n%s%sX-Points: %" PRIu64
                     "\r\nETag: %s\r\nCache-Control: private, no-cache\r\n%s\r\n",
                     date, ctype, tile_size, conn_hdr, cors_hdr, tile_points, etag, st_hdr);
    } else {
        return 0u;
    }
    return (n > 0 && (size_t)n < cap) ? (size_t)n : 0u;
}

static size_t format_json_downgrade_headers(int status, const char *date, const char *conn_hdr, const char *cors_hdr,
                                            const char *st_hdr, size_t body_size, const char *etag, char *out,
                                            size_t cap)
{
    if (date == NULL || conn_hdr == NULL || etag == NULL || out == NULL || cap == 0u)
        return 0u;
    if (cors_hdr == NULL)
        cors_hdr = "";
    if (st_hdr == NULL)
        st_hdr = "";
    int n = 0;
    if (status == 304) {
        n = snprintf(out, cap,
                     "HTTP/1.1 304 Not Modified\r\nDate: %s\r\nETag: %s\r\nCache-Control: private, no-cache\r\n"
                     "X-Content-Type-Options: nosniff\r\n%s%s%s\r\n",
                     date, etag, conn_hdr, cors_hdr, st_hdr);
    } else if (status == 200) {
        n = snprintf(out, cap,
                     "HTTP/1.1 200 OK\r\nDate: %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n"
                     "X-Content-Type-Options: nosniff\r\n%s%sETag: %s\r\nCache-Control: private, no-cache\r\n%s\r\n",
                     date, body_size, conn_hdr, cors_hdr, etag, st_hdr);
    } else {
        return 0u;
    }
    return (n > 0 && (size_t)n < cap) ? (size_t)n : 0u;
}

size_t server_tile_downgrade_headers_ct(int status, const char *ctype, const char *date, const char *conn_hdr,
                                        uint64_t tile_points, size_t tile_size, const char *etag, char *out, size_t cap)
{
    return format_tile_downgrade_headers(status, ctype, date, conn_hdr, "", "", tile_points, 0, 0u, 0u, tile_size, etag,
                                         out, cap);
}

size_t server_tile_downgrade_headers(int status, const char *date, const char *conn_hdr, uint64_t tile_points,
                                     size_t tile_size, const char *etag, char *out, size_t cap)
{
    return server_tile_downgrade_headers_ct(status, "image/png", date, conn_hdr, tile_points, tile_size, etag, out,
                                            cap);
}

static void set_tile_counts_error(struct conn *c, struct server_ctx *s, int rc)
{
    if (rc == -3)
        c->worker_corrupt = 1;
    set_resp_error(c, s, rc == -1 ? 404 : 500,
                   rc == -1   ? "no such tile"
                   : rc == -2 ? "out of memory"
                   : rc == -4 ? "read error"
                              : "corrupt dataset");
}

static void finish_tile_resp(struct conn *c, struct server_ctx *s, const struct timespec *w_t0, const char *hdrs,
                             size_t hlen, const char *ctype, unsigned char *body, size_t size, uint64_t points)
{
    const struct route *r = &c->route;
    c->resp_tile_points = points;
    c->resp_tile_size = size;
    tilefile_explain_get(&c->worker_ex);
    c->worker_dur_ms = elapsed_ms_since(w_t0);
    char st_hdr[ANSWER_HEADERS];
    answer_headers(s, c, c->worker_dur_ms, 0, st_hdr);
    char etag_buf[SERVER_ETAG_SIZE];
    const char *etag;
    if (c->has_pre_etag) {
        etag = c->req_etag;
        c->etag_verified = 1;
    } else {
        server_etag_compute_tile(body, size, points, r->tile_fmt == 0u && r->has_max, r->max_scale, etag_buf);
        etag = etag_buf;
    }
    const char *cc = tile_cache_control(s, c);
    if (headers_match_etag(hdrs, hlen, etag)) {
        free(body);
        set_resp_304(c, s, etag, cc, st_hdr);
        return;
    }
    char extra[384];
    int en = snprintf(extra, sizeof extra, "X-Points: %" PRIu64 "\r\nETag: %s\r\nCache-Control: %s\r\n%s", points, etag,
                      cc, st_hdr);
    if (en <= 0 || (size_t)en >= sizeof extra)
        snprintf(extra, sizeof extra, "X-Points: %" PRIu64 "\r\nETag: %s\r\nCache-Control: %s\r\n", points, etag, cc);
    set_resp_200(c, s, ctype, extra, body, body, size);
}

static void set_area_error(struct conn *c, struct server_ctx *s, int arc, const char *why)
{
    if (arc == AREA_LIMIT || arc == AREA_BAD_POLY) {
        set_resp_error(c, s, arc == AREA_LIMIT ? 422 : 400, why != NULL ? why : "invalid polygon");
        return;
    }
    if (arc == AREA_DATA_ERROR)
        c->worker_corrupt = 1;
    set_resp_error(c, s, 500,
                   arc == AREA_NO_MEMORY  ? "out of memory"
                   : arc == AREA_IO_ERROR ? "read error"
                                          : "corrupt dataset");
}

static int run_poly_api(struct conn *c, struct server_ctx *s, const struct route *r, const struct manifest *man,
                        const struct area_poly_request *preq, struct area_poly_result *pres)
{
    struct area_polygon poly;
    const char *why = NULL;
    enum area_status pst = area_parse_poly_msg(r->poly_text, &poly, &why);
    if (pst == AREA_OK) {
        if (man != NULL) {
            struct manifest_poly_result mpres;
            memset(&mpres, 0, sizeof mpres);
            pst = manifest_poly_query_limits(man, &poly, preq, NULL, &mpres, &why);
            if (pst == AREA_OK) {
                memset(pres, 0, sizeof *pres);
                pres->total = mpres.total;
                pres->hist = mpres.hist;
            }
            free(mpres.rows);
        } else {
            pst = area_poly_query_limits(&r->dataset->file, &poly, preq, NULL, pres, &why);
        }
    }
    if (pst != AREA_OK) {
        set_area_error(c, s, pst, why);
        return -1;
    }
    return 0;
}

static void zones_version(const struct zones_set *z, char out[SERVER_VTAG_LEN + 1])
{
    snprintf(out, SERVER_VTAG_LEN + 1u, "%016" PRIx64 "%016" PRIx64, z->table[0]->zones.fp1, z->table[0]->zones.fp2);
}

/* The points in each zone of ?zones=, or those zones' shapes, or without it a list of what there is. A table is opened for each request, so a new
 * one is there as soon as gpstiles zones has written it. */
static void answer_zonal(struct server_ctx *s, struct conn *c, const char *hdrs, size_t hlen, const struct timespec *start)
{
    static const char *const types[] = {[ZONAL_JSON] = "application/json", [ZONAL_CSV] = "text/csv; charset=utf-8",
                                        [ZONAL_SHAPES] = "application/octet-stream"};
    const struct route *r = &c->route;
    const struct ds_state *ds = &s->ds[c->ds_idx];
    const struct manifest *man = c->view != NULL ? c->view->man : NULL;
    struct zones_file files[MANIFEST_MAX_SEGMENTS];
    size_t n = 1u;
    if (man != NULL)
        n = manifest_zones_files(man, files);
    else /* (of a manifest these numbers belong to the reactor, which may be changing them) */
        files[0] = (struct zones_file){ds->manifest_base, ds->fp1, ds->fp2, &r->dataset->file};
    struct text t = {NULL, 0, 0, 0}, sets = {NULL, 0, 0, 0};
    char why[320] = "this dataset can't have zones", zv[SERVER_VTAG_LEN + 1];
    int status = 404;
    if (r->zones[0] == '\0') {
        const char *comma = "";
        add(&t, "{\"id\":\"%s\",\"zones\":[", r->dataset->id);
        if (ds->is_v2 && ds->dir_fd >= 0 && zones_sets(ds->dir_fd, files[0].name, &sets) != 0) {
            status = 500;
            snprintf(why, sizeof why, "the dataset's folder can't be read");
        }
        for (size_t i = 0u; status == 404 && i < sets.length; i += ZONES_MOST_SET + 1u) {
            const char *set = sets.data + i;
            struct zones_set *z = zones_open_set(ds->dir_fd, set, 0, files, n, &status, why, sizeof why);
            if (z == NULL)
                continue; /* 404: the set isn't complete */
            status = 404;
            zones_version(z, zv);
            add(&t, "%s{\"name\":\"%s\",\"zv\":\"%s\",\"count\":%" PRIu32 ",\"bytes\":%" PRIu32 "}", comma, set, zv, z->table[0]->zones.zones,
                z->table[0]->zones_bytes);
            comma = ",";
            zones_close_set(z);
        }
        free(sets.data);
        if (status != 404) {
            free(t.data);
            set_resp_error(c, s, status, why);
            return;
        }
        add(&t, "]}\n");
    } else {
        struct zones_set *z = !ds->is_v2 || ds->dir_fd < 0 ? NULL : zones_open_set(ds->dir_fd, r->zones, 1, files, n, &status, why, sizeof why);
        if (z == NULL) {
            set_resp_error(c, s, status, why);
            return;
        }
        zones_version(z, zv);
        const int moved = r->zv[0] != '\0' && strcmp(r->zv, zv) != 0;
        c->v_match = r->has_snapshot && r->zv[0] != '\0'; /* both versions are the ones asked for: this answer stays right for ever */
        const struct zonal_ask ask = {r->has_time, r->t0, r->t1, r->every, r->zone[0] != '\0' ? r->zone : NULL, r->format == ZONAL_CSV};
        const enum zonal_status said =
            moved                         ? ZONAL_OK
            : r->format == ZONAL_SHAPES ? ztable_zones(z->table[0], &t)
                                          : zonal_answer((const struct ztable *const *)z->table, n, r->dataset->id, r->zones, &ask, &t);
        zones_close_set(z);
        if (moved || said != ZONAL_OK) {
            free(t.data);
            const char *reason = zonal_reason(said, &status);
            snprintf(why, sizeof why, "the zones' version is now %s", zv);
            set_resp_error(c, s, moved ? 409 : status, moved ? why : reason);
            return;
        }
    }
    char st_hdr[ANSWER_HEADERS];
    answer_headers(s, c, elapsed_ms_since(start), 0, st_hdr);
    set_resp_text(c, s, &t, hdrs, hlen, st_hdr, types[r->format], tile_cache_control(s, c));
}

/* The message for a ?snapshot= that isn't the version of the view this request holds, or NULL. */
static const char *snapshot_moved(const struct server_ctx *s, const struct conn *c, char msg[80])
{
    if (!c->route.has_snapshot)
        return NULL;
    const char *now = answer_version(s, c);
    if (strcmp(now, c->route.v_tag) == 0)
        return NULL;
    snprintf(msg, 80, "the dataset's version is now %s", now);
    return msg;
}

/* The page's files, unpacked (www.h) up to the end of this one; NULL: no memory. The first one who asks for a script waits for all of them, about 0.1 s.
 * The page itself lies in front: a health check, or a deploy that only looks whether the server answers, waits for a tenth of that. */
static const char *www_text(struct server_ctx *s, const struct www_file *file)
{
    /* tools/deploy.sh finds this in a program that has a page. `volatile` keeps it there in one piece. */
    static const char *const volatile script = "src=\"/app.js\"";
    char **www = &s->www[file != www_files];
    pthread_mutex_lock(&s->www_lock);
    if (*www == NULL && (*www = unpack(www_packed, www_packed_size, file != www_files ? www_size : file->at + file->size)) != NULL && strstr(*www, script) == NULL) {
        free(*www);
        *www = NULL;
    }
    const char *text = *www;
    pthread_mutex_unlock(&s->www_lock);
    return text;
}

/* Executes one non-export request purely in memory on an API worker thread. Never touches c->fd. */
static void run_api_request(struct server_ctx *s, struct conn *c)
{
    struct timespec w_t0;
    clock_gettime(CLOCK_MONOTONIC, &w_t0);
    tilefile_clear_error();
    tilefile_explain_reset();
    c->etag_verified = 0;
    c->worker_corrupt = 0;
    c->worker_png_encoded = 0;
    c->worker_dur_ms = 0.0;
    c->resp_tile_points = 0u;
    c->resp_is_diff = 0;
    c->resp_tile_points_a = 0u;
    c->resp_tile_points_b = 0u;
    c->export_abort = EXPORT_ABORT_NONE;
    memset(&c->worker_ex, 0, sizeof c->worker_ex);

    const char *hdrs = c->buf + c->headers_off;
    size_t hlen = c->headers_len;
    const struct route *r = &c->route;
    struct dsview *view = c->view;
    const struct manifest *man = view != NULL ? view->man : NULL;

    if (r->dataset != NULL && c->ds_idx < s->count) {
        int is_data_route = r->kind == ROUTE_TILE || route_is_count(r->kind);
        if (view != NULL) {
            dsview_drain_purge(view);
            if (is_data_route && verify_pending_hdr(NULL, man, &view->hdr_need_gen, &view->hdr_ok_gen) != 0) {
                c->worker_corrupt = 1;
                set_resp_error(c, s, 500, "corrupt dataset");
                tilefile_explain_get(&c->worker_ex);
                return;
            }
            if (is_data_route && r->has_poly) {
                const char *bad_reason = ds_latch_reason(&view->corrupt_latch, &view->mutated_latch);
                if (bad_reason != NULL) {
                    set_resp_error(c, s, 500, bad_reason);
                    return;
                }
            }
        } else {
            uint64_t pid = atomic_exchange_explicit(&s->ds[c->ds_idx].purge_ds_id, 0u, memory_order_acq_rel);
            if (pid != 0u)
                tilefile_purge_cache_id(&r->dataset->file, pid);
            if (is_data_route && verify_pending_hdr(&r->dataset->file, NULL, &s->ds[c->ds_idx].hdr_need_gen,
                                                    &s->ds[c->ds_idx].hdr_ok_gen) != 0) {
                c->worker_corrupt = 1;
                set_resp_error(c, s, 500, "corrupt dataset");
                tilefile_explain_get(&c->worker_ex);
                return;
            }
            /* Fail closed before traversing a mutated/corrupt v1 mmap or polygon route while preserving
             * per-request forensic CRC/truncation details on repeated v2 tile/bbox checks (test_step24). */
            if (is_data_route && (!s->ds[c->ds_idx].is_v2 || r->has_poly)) {
                const char *bad_reason =
                    ds_latch_reason(&s->ds[c->ds_idx].corrupt_latch, &s->ds[c->ds_idx].mutated_latch);
                if (bad_reason != NULL) {
                    set_resp_error(c, s, 500, bad_reason);
                    return;
                }
            }
        }
    }

    char snap[80];
    if (snapshot_moved(s, c, snap) != NULL) {
        set_resp_error(c, s, 409, snap);
        return;
    }
    switch (r->kind) {
    case ROUTE_FILE: {
        const char *etag = r->file->etag, *text = NULL;
        if (headers_match_etag(hdrs, hlen, etag)) {
            set_resp_304(c, s, etag, "private, no-cache", s->www_csp);
        } else if ((text = www_text(s, r->file)) == NULL) {
            set_resp_error(c, s, 500, "out of memory");
        } else {
            char extra[sizeof s->www_csp + 128u];
            snprintf(extra, sizeof extra, "ETag: %s\r\nCache-Control: private, no-cache\r\n%s", etag, s->www_csp);
            set_resp_200(c, s, r->file->type, extra, (const unsigned char *)text + r->file->at, NULL, r->file->size);
        }
        break;
    }
    case ROUTE_DATASETS: {
        const char *etag = s->datasets_etag;
        if (headers_match_etag(hdrs, hlen, etag)) {
            set_resp_304(c, s, etag, "private, no-cache", "");
        } else {
            char extra[128];
            snprintf(extra, sizeof extra, "ETag: %s\r\nCache-Control: private, no-cache\r\n", etag);
            set_resp_200(c, s, "application/json", extra, (const unsigned char *)s->datasets_json, NULL,
                         s->datasets_json_len);
        }
        break;
    }
    case ROUTE_DATASET: {
        size_t di = (size_t)(r->dataset - s->datasets);
        const char *etag = view != NULL ? view->json_etag : s->ds[di].json_etag;
        const char *jdata = view != NULL ? view->json : s->ds[di].json;
        size_t jlen = view != NULL ? view->json_len : s->ds[di].json_len;
        if (headers_match_etag(hdrs, hlen, etag)) {
            set_resp_304(c, s, etag, "private, no-cache", "");
        } else {
            char extra[128];
            snprintf(extra, sizeof extra, "ETag: %s\r\nCache-Control: private, no-cache\r\n", etag);
            set_resp_200(c, s, "application/json", extra, (const unsigned char *)jdata, NULL, jlen);
        }
        break;
    }
    case ROUTE_TILE: {
        if (c->has_pre_etag && headers_match_etag(hdrs, hlen, c->req_etag)) {
            /* Worker-side pre-render ETag match (unverified tile, wildcard *, or post-ctime/mutation):
             * verify every underlying superblock/pyramid/WM CRC-32 cleanly with ZERO PNG encoding. */
            int owned = 0;
            uint64_t *counts = tilefile_counts_acquire(&owned);
            uint64_t points = 0;
            int vrc = counts == NULL ? -2
                      : man != NULL  ? (r->has_time ? manifest_tile_counts_time(man, r->zoom, r->x, r->y, r->t0, r->t1,
                                                                                counts, &points)
                                                    : manifest_tile_counts(man, r->zoom, r->x, r->y, counts, &points))
                      : r->has_time  ? tilefile_tile_counts_time(&r->dataset->file, r->zoom, r->x, r->y, r->t0, r->t1,
                                                                 counts, &points)
                                     : tilefile_tile_counts_v2(&r->dataset->file, r->zoom, r->x, r->y, counts, &points);
            tilefile_counts_release(counts, owned);
            if (vrc != 0) {
                set_tile_counts_error(c, s, vrc);
                break;
            }
            c->etag_verified = 1;
            tilefile_explain_get(&c->worker_ex);
            c->worker_dur_ms = elapsed_ms_since(&w_t0);
            char st_hdr[ANSWER_HEADERS];
            answer_headers(s, c, c->worker_dur_ms, 0, st_hdr);
            set_resp_304(c, s, c->req_etag, tile_cache_control(s, c), st_hdr);
            break;
        }
        if (r->tile_fmt == 1u) {
            int owned = 0;
            uint64_t *counts = tilefile_counts_acquire(&owned);
            uint64_t points = 0u;
            int crc = 0;
            if (counts == NULL) {
                crc = -2;
            } else if (man != NULL) {
                crc = r->has_time ? manifest_tile_counts_time(man, r->zoom, r->x, r->y, r->t0, r->t1, counts, &points)
                                  : manifest_tile_counts(man, r->zoom, r->x, r->y, counts, &points);
            } else if (r->has_time) {
                crc = tilefile_tile_counts_time(&r->dataset->file, r->zoom, r->x, r->y, r->t0, r->t1, counts, &points);
            } else if (r->dataset->file.format == TILEFILE_FORMAT_V2) {
                crc = tilefile_tile_counts_v2(&r->dataset->file, r->zoom, r->x, r->y, counts, &points);
            } else {
                area_v1_tile_counts(&r->dataset->file, r->zoom, r->x, r->y, counts, &points);
            }
            if (crc != 0) {
                tilefile_counts_release(counts, owned);
                set_tile_counts_error(c, s, crc);
                break;
            }
            unsigned char *body = NULL;
            size_t size = 0u;
            int erc = counts_wire_encode(counts, r->zoom, r->x, r->y, r->has_time, r->t0, r->t1, &body, &size);
            tilefile_counts_release(counts, owned);
            if (erc != 0) {
                set_resp_error(c, s, 500, erc == -2 ? "out of memory" : "counts encode error");
                break;
            }
            finish_tile_resp(c, s, &w_t0, hdrs, hlen, "application/vnd.gpstiles.counts", body, size, points);
            break;
        }
        if (r->has_diff) {
            int owned_a = 0;
            uint64_t *counts_a = tilefile_counts_acquire(&owned_a);
            uint64_t *counts_b = malloc(RENDER_PIXELS * sizeof *counts_b);
            if (counts_a == NULL || counts_b == NULL) {
                free(counts_b);
                tilefile_counts_release(counts_a, owned_a);
                set_resp_error(c, s, 500, "out of memory");
                break;
            }
            uint64_t pts_a = 0u, pts_b = 0u;
            int rca = man != NULL ? manifest_tile_counts_time(man, r->zoom, r->x, r->y, r->t0, r->t1, counts_a, &pts_a)
                                  : tilefile_tile_counts_time(&r->dataset->file, r->zoom, r->x, r->y, r->t0, r->t1,
                                                              counts_a, &pts_a);
            int rcb = rca != 0 ? rca
                      : man != NULL
                          ? manifest_tile_counts_time(man, r->zoom, r->x, r->y, r->t0b, r->t1b, counts_b, &pts_b)
                          : tilefile_tile_counts_time(&r->dataset->file, r->zoom, r->x, r->y, r->t0b, r->t1b, counts_b,
                                                      &pts_b);
            unsigned char *png = NULL;
            size_t size = 0u;
            uint64_t scale = r->has_max  ? r->max_scale
                             : man != NULL ? man->header.max_pixel_count[r->zoom]
                                           : r->dataset->file.header.max_pixel_count[r->zoom];
            if (rca != 0 || rcb != 0) {
                free(counts_b);
                tilefile_counts_release(counts_a, owned_a);
                set_tile_counts_error(c, s, rca != 0 ? rca : rcb);
                break;
            }
            int prc = area_render_diff_png(counts_a, counts_b, scale, &png, &size);
            free(counts_b);
            tilefile_counts_release(counts_a, owned_a);
            if (prc != 0) {
                set_resp_error(c, s, 500, "out of memory");
                break;
            }
            c->worker_png_encoded = 1;
            c->resp_tile_points = pts_b;
            c->resp_is_diff = 1;
            c->resp_tile_points_a = pts_a;
            c->resp_tile_points_b = pts_b;
            c->resp_tile_size = size;
            tilefile_explain_get(&c->worker_ex);
            c->worker_dur_ms = elapsed_ms_since(&w_t0);
            char st_hdr[ANSWER_HEADERS];
            answer_headers(s, c, c->worker_dur_ms, 0, st_hdr);
            char etag_buf[SERVER_ETAG_SIZE];
            uint64_t mix_pts = pts_b ^ (pts_a * UINT64_C(0x9e3779b97f4a7c15));
            server_etag_compute_tile(png, size, mix_pts, 1, scale ^ UINT64_C(0xD1FF0000), etag_buf);
            memcpy(c->req_etag, etag_buf, sizeof etag_buf);
            if (headers_match_etag(hdrs, hlen, etag_buf)) {
                free(png);
                set_resp_304(c, s, etag_buf, tile_cache_control(s, c), st_hdr);
                break;
            }
            char extra[448];
            int en = snprintf(extra, sizeof extra,
                              "X-Points: %" PRIu64 "\r\nX-Points-A: %" PRIu64 "\r\nX-Points-B: %" PRIu64
                              "\r\nETag: %s\r\nCache-Control: %s\r\n%s",
                              pts_b, pts_a, pts_b, etag_buf, tile_cache_control(s, c), st_hdr);
            if (en <= 0 || (size_t)en >= sizeof extra) {
                snprintf(extra, sizeof extra,
                         "X-Points: %" PRIu64 "\r\nX-Points-A: %" PRIu64 "\r\nX-Points-B: %" PRIu64
                         "\r\nETag: %s\r\nCache-Control: %s\r\n",
                         pts_b, pts_a, pts_b, etag_buf, tile_cache_control(s, c));
            }
            set_resp_200(c, s, "image/png", extra, png, png, size);
            break;
        }
        unsigned char *png = NULL;
        size_t size = 0;
        uint64_t points = 0;
        uint64_t max_ov = r->has_max ? r->max_scale : 0u;
        int rrc = RENDER_OK;
        if (man != NULL) {
            int owned = 0;
            uint64_t *counts = tilefile_counts_acquire(&owned);
            int crc = counts == NULL ? -2
                      : r->has_time  ? manifest_tile_counts_time(man, r->zoom, r->x, r->y, r->t0, r->t1, counts, &points)
                                     : manifest_tile_counts(man, r->zoom, r->x, r->y, counts, &points);
            if (crc != 0) {
                tilefile_counts_release(counts, owned);
                set_tile_counts_error(c, s, crc);
                break;
            }
            uint64_t scale = max_ov > 0u ? max_ov : man->header.max_pixel_count[r->zoom];
            int prc = render_png(counts, scale, &png, &size);
            tilefile_counts_release(counts, owned);
            if (prc != 0)
                rrc = RENDER_NO_MEMORY;
        } else {
            rrc = r->has_time ? render_tile_time_max(&r->dataset->file, r->zoom, r->x, r->y, r->t0, r->t1, max_ov, &png,
                                                     &size, &points)
                              : render_tile_max(&r->dataset->file, r->zoom, r->x, r->y, max_ov, &png, &size, &points);
        }
        if (rrc != RENDER_OK) {
            if (rrc == RENDER_DATA_ERROR)
                c->worker_corrupt = 1;
            set_resp_error(c, s, rrc == RENDER_BAD_TILE ? 404 : 500,
                           rrc == RENDER_BAD_TILE    ? "no such tile"
                           : rrc == RENDER_NO_MEMORY ? "out of memory"
                           : rrc == RENDER_IO_ERROR  ? "read error"
                                                     : "corrupt dataset");
            break;
        }
        c->worker_png_encoded = 1;
        finish_tile_resp(c, s, &w_t0, hdrs, hlen, "image/png", png, size, points);
        break;
    }
    case ROUTE_COUNT: {
        uint64_t found = 0;
        if (r->has_poly) {
            struct area_poly_request preq = {.has_time = r->has_time, .t0 = r->t0, .t1 = r->t1};
            struct area_poly_result pres;
            if (run_poly_api(c, s, r, man, &preq, &pres) != 0)
                break;
            found = pres.total;
        } else {
            int arc = man != NULL ? manifest_area_count(man, &r->box, r->has_time, r->t0, r->t1, &found)
                      : r->has_time ? area_count_checked_time(&r->dataset->file, &r->box, r->t0, r->t1, &found, NULL)
                                    : area_count_checked(&r->dataset->file, &r->box, &found, NULL);
            if (arc != AREA_OK) {
                set_area_error(c, s, arc, NULL);
                break;
            }
        }
        tilefile_explain_get(&c->worker_ex);
        char st_hdr[ANSWER_HEADERS];
        answer_headers(s, c, elapsed_ms_since(&w_t0), 0, st_hdr);
        struct text t = {NULL, 0, 0, 0};
        add(&t, "{\"id\":\"%s\",\"count\":%" PRIu64 "}\n", r->dataset->id, found);
        set_resp_json_st(c, s, &t, hdrs, hlen, st_hdr);
        break;
    }
    case ROUTE_HISTOGRAM: {
        struct area_histogram hist;
        if (r->has_poly) {
            struct area_poly_request preq = {.bins = r->hist_bins};
            struct area_poly_result pres;
            if (run_poly_api(c, s, r, man, &preq, &pres) != 0)
                break;
            hist = pres.hist;
        } else {
            int arc = man != NULL ? manifest_area_histogram(man, &r->box, r->hist_bins, &hist)
                                  : area_histogram_checked(&r->dataset->file, &r->box, r->hist_bins, &hist, NULL);
            if (arc != AREA_OK) {
                set_area_error(c, s, arc, NULL);
                break;
            }
        }
        tilefile_explain_get(&c->worker_ex);
        char st_hdr[ANSWER_HEADERS];
        answer_headers(s, c, elapsed_ms_since(&w_t0), 0, st_hdr);
        struct text t = {NULL, 0, 0, 0};
        add(&t,
            "{\"id\":\"%s\",\"requested_bins\":%" PRIu32 ",\"bins\":%" PRIu32 ",\"active_bins\":%" PRIu32
            ",\"t_epoch\":%" PRId64 ",\"t_step\":%" PRIu32 ",\"t_max\":%" PRId64 ",\"max_bucket\":%" PRIu64
            ",\"bin_buckets\":%" PRIu64 ",\"bin_seconds\":%" PRIu64 ",\"total\":%" PRIu64 ",\"counts\":[",
            r->dataset->id, hist.requested_bins, hist.bins, hist.active_bins, hist.t_epoch, hist.t_step, hist.t_max,
            hist.max_bucket, hist.bin_buckets, hist.bin_seconds, hist.total);
        for (uint32_t j = 0u; j < hist.bins; j++)
            add(&t, "%s%" PRIu64, j > 0u ? "," : "", hist.counts[j]);
        add(&t, "]}\n");
        set_resp_json_st(c, s, &t, hdrs, hlen, st_hdr);
        break;
    }
    case ROUTE_HOTSPOTS: {
        struct area_hotspots_result res;
        int arc = man != NULL ? manifest_area_hotspots(man, &r->box, r->has_time, r->t0, r->t1, r->has_diff, r->t0b,
                                                       r->t1b, r->hotspot_k, &res)
                              : area_hotspots_checked(&r->dataset->file, &r->box, r->has_time, r->t0, r->t1,
                                                      r->has_diff, r->t0b, r->t1b, r->hotspot_k, &res);
        if (arc != AREA_OK) {
            set_area_error(c, s, arc, NULL);
            break;
        }
        tilefile_explain_get(&c->worker_ex);
        c->worker_dur_ms = elapsed_ms_since(&w_t0);
        char st_hdr[ANSWER_HEADERS];
        answer_headers(s, c, c->worker_dur_ms, 0, st_hdr);
        struct text t = {NULL, 0, 0, 0};
        add(&t, "{\"id\":\"%s\",\"mode\":\"%s\",\"eval_zoom\":%u,\"hotspots\":[", r->dataset->id,
            r->has_diff ? "diff" : "hotspots", res.eval_zoom);
        uint32_t emitted = 0u;
        if (!r->has_diff) {
            for (uint32_t j = 0u; j < res.count; j++) {
                const struct area_hotspot *h = &res.items[j];
                add(&t,
                    "%s{\"lon\":%.9f,\"lat\":%.9f,\"zoom\":%u,\"zoom_suggest\":%u,\"count\":%" PRIu64
                    ",\"count_a\":%" PRIu64 ",\"count_b\":%" PRIu64 ",\"delta\":%" PRId64
                    ",\"bbox\":[%.9f,%.9f,%.9f,%.9f]}",
                    emitted++ > 0u ? "," : "", h->lon, h->lat, h->zoom, h->zoom_suggest, h->count, h->count_a,
                    h->count_b, h->delta, h->west, h->south, h->east, h->north);
            }
        }
        add(&t, "],\"surges\":[");
        emitted = 0u;
        for (uint32_t j = 0u; j < res.count; j++) {
            const struct area_hotspot *h = &res.items[j];
            if (h->kind != 1)
                continue;
            add(&t,
                "%s{\"lon\":%.9f,\"lat\":%.9f,\"zoom\":%u,\"zoom_suggest\":%u,\"count\":%" PRIu64
                ",\"count_a\":%" PRIu64 ",\"count_b\":%" PRIu64 ",\"delta\":%" PRId64
                ",\"bbox\":[%.9f,%.9f,%.9f,%.9f]}",
                emitted++ > 0u ? "," : "", h->lon, h->lat, h->zoom, h->zoom_suggest, h->count, h->count_a, h->count_b,
                h->delta, h->west, h->south, h->east, h->north);
        }
        add(&t, "],\"drops\":[");
        emitted = 0u;
        for (uint32_t j = 0u; j < res.count; j++) {
            const struct area_hotspot *h = &res.items[j];
            if (h->kind != -1)
                continue;
            add(&t,
                "%s{\"lon\":%.9f,\"lat\":%.9f,\"zoom\":%u,\"zoom_suggest\":%u,\"count\":%" PRIu64
                ",\"count_a\":%" PRIu64 ",\"count_b\":%" PRIu64 ",\"delta\":%" PRId64
                ",\"bbox\":[%.9f,%.9f,%.9f,%.9f]}",
                emitted++ > 0u ? "," : "", h->lon, h->lat, h->zoom, h->zoom_suggest, h->count, h->count_a, h->count_b,
                h->delta, h->west, h->south, h->east, h->north);
        }
        add(&t, "]}\n");
        set_resp_text(c, s, &t, hdrs, hlen, st_hdr, "application/json", tile_cache_control(s, c));
        break;
    }
    case ROUTE_ZONAL:
        answer_zonal(s, c, hdrs, hlen, &w_t0);
        break;
    case ROUTE_BAD_REQUEST:
        set_resp_error(c, s, 400, r->message);
        break;
    case ROUTE_BAD_METHOD:
        set_resp_error(c, s, 405, r->message);
        break;
    case ROUTE_NOT_FOUND:
        set_resp_error(c, s, 404, r->message);
        break;
    case ROUTE_EXPORT:
    case ROUTE_METRICS:
    case ROUTE_HEALTHZ:
    case ROUTE_TILEJSON:
        set_resp_error(c, s, 500, "internal dispatch error");
        break;
    }
    tilefile_explain_get(&c->worker_ex);
}

static void *api_worker_main(void *arg)
{
    struct server_ctx *s = arg;
    for (;;) {
        struct conn *c = queue_pop_wait(&s->api_q);
        if (c == NULL)
            break;
        run_api_request(s, c);
        (void)queue_push(&s->ret_q, c, 0);
        wake_reactor(s);
    }
    return NULL;
}

static void *export_worker_main(void *arg)
{
    struct server_ctx *s = arg;
    for (;;) {
        struct conn *c = queue_pop_wait(&s->export_q);
        if (c == NULL)
            break;
        tilefile_explain_reset();
        struct client cl = {
            .fd = c->fd,
            .body = !c->is_head,
            .http11 = c->http11,
            .idle = 0,
            .write_deadline = seconds_from_now(6 * s->timeout),
        };
        int status = 500, corrupt = 0;
        enum export_abort_kind abort_k = EXPORT_ABORT_NONE;
        const _Atomic int *ds_cor = c->view != NULL      ? &c->view->corrupt_latch
                                    : c->ds_idx < s->count ? &s->ds[c->ds_idx].corrupt_latch
                                                           : NULL;
        const _Atomic int *ds_mut = c->view != NULL      ? &c->view->mutated_latch
                                    : c->ds_idx < s->count ? &s->ds[c->ds_idx].mutated_latch
                                                           : NULL;
        _Atomic uint64_t *ds_prg = c->view == NULL && c->ds_idx < s->count ? &s->ds[c->ds_idx].purge_ds_id : NULL;
        _Atomic uint64_t *ds_hn = c->view != NULL      ? &c->view->hdr_need_gen
                                  : c->ds_idx < s->count ? &s->ds[c->ds_idx].hdr_need_gen
                                                         : NULL;
        _Atomic uint64_t *ds_ho = c->view != NULL      ? &c->view->hdr_ok_gen
                                  : c->ds_idx < s->count ? &s->ds[c->ds_idx].hdr_ok_gen
                                                         : NULL;
        char snap[80];
        int rc = export_csv(&s->log_q, &cl, &c->route, c->view, c->buf + c->headers_off, c->headers_len, s->timeout,
                            s->cors_hdr, s->cors_enabled, ds_cor, ds_mut, ds_prg, ds_hn, ds_ho, &status, &corrupt,
                            &abort_k, snapshot_moved(s, c, snap));
        c->resp_status = status;
        c->resp_bytes = cl.bytes_written;
        c->worker_corrupt = corrupt;
        c->worker_png_encoded = 0;
        c->etag_verified = 0;
        c->export_abort = abort_k;
        tilefile_explain_get(&c->worker_ex);
        c->outcome = rc == 0 ? OUTCOME_LINGER : OUTCOME_CLOSE_NOW;
        (void)queue_push(&s->ret_q, c, 0);
        wake_reactor(s);
    }
    return NULL;
}

static int reload_queue_init(struct reload_queue *q)
{
    memset(q, 0, sizeof *q);
    if (pthread_mutex_init(&q->lock, NULL) != 0)
        return -1;
    if (pthread_cond_init(&q->not_empty, NULL) != 0) {
        pthread_mutex_destroy(&q->lock);
        return -1;
    }
    q->ready = 1;
    return 0;
}

static void reload_queue_stop(struct reload_queue *q)
{
    if (!q->ready)
        return;
    pthread_mutex_lock(&q->lock);
    q->stop = 1;
    pthread_cond_broadcast(&q->not_empty);
    pthread_mutex_unlock(&q->lock);
}

static void reload_queue_destroy(struct reload_queue *q)
{
    if (!q->ready)
        return;
    while (q->done_count > 0u) {
        dsview_release(q->dones[q->done_head].new_view);
        q->done_head = (q->done_head + 1u) % SERVER_MAX_DATASETS;
        q->done_count--;
    }
    while (q->retire_head != NULL) {
        struct dsview *rv = q->retire_head;
        q->retire_head = rv->retire_next;
        dsview_destroy_now(rv, NULL);
    }
    q->retire_tail = NULL;
    pthread_cond_destroy(&q->not_empty);
    pthread_mutex_destroy(&q->lock);
    q->ready = 0;
}

static void dsview_release_ctx(struct server_ctx *s, struct dsview *v)
{
    if (v == NULL)
        return;
    if (atomic_fetch_sub_explicit(&v->refs, 1u, memory_order_acq_rel) != 1u)
        return;
    if (s != NULL && s->reload_q.ready) {
        pthread_mutex_lock(&s->reload_q.lock);
        if (!s->reload_q.stop) {
            v->retire_next = NULL;
            if (s->reload_q.retire_tail != NULL)
                s->reload_q.retire_tail->retire_next = v;
            else
                s->reload_q.retire_head = v;
            s->reload_q.retire_tail = v;
            pthread_cond_signal(&s->reload_q.not_empty);
            pthread_mutex_unlock(&s->reload_q.lock);
            return;
        }
        pthread_mutex_unlock(&s->reload_q.lock);
    }
    dsview_destroy_now(v, s != NULL ? &s->live_view_fds : NULL);
}

static void dsview_set_ctx(struct server_ctx *s, struct dsview **slot, struct dsview *v)
{
    if (*slot == v)
        return;
    struct dsview *old = *slot;
    *slot = dsview_retain(v);
    dsview_release_ctx(s, old);
}

static int reload_queue_push_req(struct reload_queue *q, const struct reload_req *req)
{
    pthread_mutex_lock(&q->lock);
    if (q->stop || q->req_count >= SERVER_MAX_DATASETS) {
        pthread_mutex_unlock(&q->lock);
        return -1;
    }
    q->reqs[q->req_tail] = *req;
    q->req_tail = (q->req_tail + 1u) % SERVER_MAX_DATASETS;
    q->req_count++;
    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->lock);
    return 0;
}

static int reload_queue_pop_done(struct reload_queue *q, struct reload_done *out)
{
    if (!q->ready)
        return 0;
    pthread_mutex_lock(&q->lock);
    if (q->done_count == 0u) {
        pthread_mutex_unlock(&q->lock);
        return 0;
    }
    *out = q->dones[q->done_head];
    q->done_head = (q->done_head + 1u) % SERVER_MAX_DATASETS;
    q->done_count--;
    pthread_mutex_unlock(&q->lock);
    return 1;
}

static void *reload_worker_main(void *arg)
{
    struct server_ctx *s = arg;
    for (;;) {
        struct reload_req req;
        struct dsview *retire = NULL;
        int have_req = 0;
        pthread_mutex_lock(&s->reload_q.lock);
        while (s->reload_q.req_count == 0u && s->reload_q.retire_head == NULL && !s->reload_q.stop)
            pthread_cond_wait(&s->reload_q.not_empty, &s->reload_q.lock);
        if (s->reload_q.retire_head != NULL) {
            retire = s->reload_q.retire_head;
            s->reload_q.retire_head = retire->retire_next;
            if (s->reload_q.retire_head == NULL)
                s->reload_q.retire_tail = NULL;
        } else if (s->reload_q.req_count > 0u) {
            req = s->reload_q.reqs[s->reload_q.req_head];
            s->reload_q.req_head = (s->reload_q.req_head + 1u) % SERVER_MAX_DATASETS;
            s->reload_q.req_count--;
            have_req = 1;
        } else if (s->reload_q.stop) {
            pthread_mutex_unlock(&s->reload_q.lock);
            break;
        }
        pthread_mutex_unlock(&s->reload_q.lock);

        if (retire != NULL) {
            dsview_destroy_now(retire, &s->live_view_fds);
            continue;
        }
        if (!have_req)
            continue;

        struct reload_done done;
        memset(&done, 0, sizeof done);
        done.ds_idx = req.ds_idx;

        struct manifest *new_man = NULL;
        if (manifest_open_at_stat(req.dir_fd, req.base, s->cache, &new_man, &done.seen_stat, &done.err_errno, done.err,
                                  sizeof done.err) == 0) {
            struct dsview *nv = dsview_create(req.ds_id, new_man, s->cache, 1, s->render_fp1, s->render_fp2);
            if (nv != NULL) {
                atomic_fetch_add_explicit(&s->live_view_fds, (uint64_t)nv->fd_count, memory_order_acq_rel);
                done.ok = 1;
                done.new_view = nv;
            } else {
                manifest_close(new_man);
                done.err_errno = ENOMEM;
                snprintf(done.err, sizeof done.err, "out of memory");
            }
        }
        pthread_mutex_lock(&s->reload_q.lock);
        if (s->reload_q.done_count < SERVER_MAX_DATASETS) {
            s->reload_q.dones[s->reload_q.done_tail] = done;
            s->reload_q.done_tail = (s->reload_q.done_tail + 1u) % SERVER_MAX_DATASETS;
            s->reload_q.done_count++;
        } else {
            dsview_destroy_now(done.new_view, &s->live_view_fds);
        }
        pthread_mutex_unlock(&s->reload_q.lock);
        wake_reactor(s);
    }
    return NULL;
}

/* ---- Reactor helpers (called exclusively from server_run_opts's main thread) ---- */

static enum metric_route metric_route_of_route(const struct route *r)
{
    if (r == NULL)
        return MROUTE_ERROR;
    switch (r->kind) {
    case ROUTE_FILE:
        return MROUTE_FILE;
    case ROUTE_DATASETS:
        return MROUTE_DATASETS;
    case ROUTE_DATASET:
        return MROUTE_DATASET;
    case ROUTE_TILEJSON:
        return MROUTE_TILEJSON;
    case ROUTE_TILE:
        return r->tile_fmt != 0u ? MROUTE_COUNTS_TILE : MROUTE_TILE;
    case ROUTE_COUNT:
        return MROUTE_COUNT;
    case ROUTE_HISTOGRAM:
        return MROUTE_HISTOGRAM;
    case ROUTE_HOTSPOTS:
        return MROUTE_HOTSPOTS;
    case ROUTE_ZONAL:
        return MROUTE_ZONAL;
    case ROUTE_EXPORT:
        return MROUTE_EXPORT;
    case ROUTE_METRICS:
        return MROUTE_METRICS;
    case ROUTE_HEALTHZ:
        return MROUTE_HEALTHZ;
    case ROUTE_NOT_FOUND:
    case ROUTE_BAD_REQUEST:
    case ROUTE_BAD_METHOD:
        return MROUTE_ERROR;
    }
    return MROUTE_ERROR;
}

static enum metric_code metric_code_of(int status)
{
    switch (status) {
    case 200:
        return MCODE_200;
    case 204:
        return MCODE_204;
    case 304:
        return MCODE_304;
    case 400:
        return MCODE_400;
    case 403:
        return MCODE_403;
    case 404:
        return MCODE_404;
    case 405:
        return MCODE_405;
    case 408:
        return MCODE_408;
    case 409:
        return MCODE_409;
    case 414:
        return MCODE_414;
    case 422:
        return MCODE_422;
    case 431:
        return MCODE_431;
    case 503:
        return MCODE_503;
    default:
        return MCODE_500;
    }
}

static enum server_http_method classify_method_prefix(const char *buf, size_t len)
{
    if (len >= 4u && memcmp(buf, "GET ", 4u) == 0)
        return SERVER_METHOD_GET;
    if (len >= 5u && memcmp(buf, "HEAD ", 5u) == 0)
        return SERVER_METHOD_HEAD;
    return SERVER_METHOD_OTHER;
}

static void reactor_record_completion(struct server_ctx *s, const struct conn *c, enum metric_route mr, int status,
                                      uint64_t bytes, int is_inline)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t dur_ns = (uint64_t)timespec_diff_ns(&c->req_start, &now);
    enum metric_code mc = metric_code_of(status);
    s->metrics.requests_total[mr][mc]++;
    s->metrics.dur_sum_ns[mr] += dur_ns;
    s->metrics.dur_count[mr]++;
    for (size_t b = 0u; b < MBUCKET_N; b++) {
        if (dur_ns <= MBUCKET_NS[b]) {
            s->metrics.dur_buckets[mr][b]++;
            break;
        }
    }
    if (s->log_q.access_enabled) {
        const char *ds_id = (c->route.dataset != NULL) ? c->route.dataset->id : "-";
        log_access_event(&s->log_q, c->req_meth, MROUTE_NAMES[mr], ds_id, status, bytes, dur_ns / 1000u, is_inline);
    }
}

static void reactor_flush_completion(struct server_ctx *s, struct conn *c, uint64_t wire_bytes)
{
    if (!c->completion_pending)
        return;
    c->completion_pending = 0;
    reactor_record_completion(s, c, c->comp_mroute, c->comp_status, wire_bytes, c->comp_inline);
}

static int etag_cache_lookup(const struct server_ctx *s, size_t ds_idx, uint64_t gen, const struct route *r,
                             uint64_t h1, uint64_t h2)
{
    if (s->etag_table == NULL || gen == 0u)
        return 0;
    uint32_t zf =
        ((uint32_t)r->zoom << 3u) | ((uint32_t)(r->tile_fmt ? 1u : 0u) << 2u) | (r->has_time ? 2u : 0u) | (r->has_max ? 1u : 0u);
    int64_t t0 = r->has_time ? r->t0 : 0;
    int64_t t1 = r->has_time ? r->t1 : 0;
    uint64_t ms = r->has_max ? r->max_scale : 0u;
    size_t set = (size_t)((h1 ^ (h1 >> 32)) & (ETAG_CACHE_SETS - 1u));
    for (size_t w = 0u; w < 2u; w++) {
        const struct etag_slot *e = &s->etag_table[set][w];
        if (e->gen == gen && e->h1 == h1 && e->h2 == h2 && e->ds_idx == (uint32_t)ds_idx && e->zoom_flags == zf &&
            e->x == r->x && e->y == r->y && e->t0 == t0 && e->t1 == t1 && e->max_scale == ms)
            return 1;
    }
    return 0;
}

static void etag_cache_insert(struct server_ctx *s, size_t ds_idx, uint64_t gen, const struct route *r, uint64_t h1,
                              uint64_t h2)
{
    if (s->etag_table == NULL || gen == 0u)
        return;
    uint32_t zf =
        ((uint32_t)r->zoom << 3u) | ((uint32_t)(r->tile_fmt ? 1u : 0u) << 2u) | (r->has_time ? 2u : 0u) | (r->has_max ? 1u : 0u);
    int64_t t0 = r->has_time ? r->t0 : 0;
    int64_t t1 = r->has_time ? r->t1 : 0;
    uint64_t ms = r->has_max ? r->max_scale : 0u;
    size_t set = (size_t)((h1 ^ (h1 >> 32)) & (ETAG_CACHE_SETS - 1u));
    size_t way = 2u;
    for (size_t w = 0u; w < 2u; w++) {
        const struct etag_slot *e = &s->etag_table[set][w];
        if (e->gen == 0u || (e->ds_idx < s->count && e->gen != s->ds[e->ds_idx].gen) ||
            (e->ds_idx == (uint32_t)ds_idx && e->zoom_flags == zf && e->x == r->x && e->y == r->y && e->t0 == t0 &&
             e->t1 == t1 && e->max_scale == ms)) {
            way = w;
            break;
        }
    }
    if (way == 2u) {
        way = s->etag_rr & 1u;
        s->etag_rr ^= 1u;
    }
    s->etag_table[set][way] = (struct etag_slot){
        .gen = gen,
        .h1 = h1,
        .h2 = h2,
        .ds_idx = (uint32_t)ds_idx,
        .zoom_flags = zf,
        .x = r->x,
        .y = r->y,
        .t0 = t0,
        .t1 = t1,
        .max_scale = ms,
    };
}

static void reactor_queue_view_purge(struct dsview *v, const uint64_t *ids, uint32_t n)
{
    if (v == NULL || ids == NULL || n == 0u)
        return;
    pthread_mutex_lock(&v->purge_mu);
    for (uint32_t i = 0u; i < n; i++) {
        if (ids[i] == 0u)
            continue;
        if (v->purge_count < DSVIEW_PURGE_RING)
            v->purge_ring[v->purge_count++] = ids[i];
        else
            v->purge_overflow = 1;
    }
    atomic_store_explicit(&v->has_purge, 1, memory_order_release);
    pthread_mutex_unlock(&v->purge_mu);
}

static void reactor_try_queue_reload(struct server_ctx *s, size_t ds_idx)
{
    struct ds_state *ds = &s->ds[ds_idx];
    if (!ds->is_manifest || ds->dir_fd < 0 || ds->view == NULL || ds->view->man == NULL)
        return;
    if (ds->reload_retry_at.tv_sec != 0 && ms_left(&ds->reload_retry_at) > 0)
        return;
    struct stat path_st;
    if (fstatat(ds->dir_fd, ds->manifest_base, &path_st, AT_SYMLINK_NOFOLLOW) != 0)
        return;
    struct tilefile_stat_snap ps;
    tilefile_stat_take(&path_st, &ps);
    const struct tilefile_stat_snap *open_st = &ds->view->man->manifest_stat;
    if (ps.dev == open_st->dev && ps.ino == open_st->ino)
        return;
    if (tilefile_stat_compare(&ps, &ds->failed_reload_stat) == TILEFILE_STAT_UNCHANGED)
        return;
    if (ds->reload_inflight) {
        ds->reload_again = 1;
        return;
    }
    uint64_t fd_need = 1u + (uint64_t)MANIFEST_MAX_FILES;
    if (s->fd_manifest_budget > 0u &&
        atomic_load_explicit(&s->live_view_fds, memory_order_acquire) + s->reload_reserved_fds + fd_need >
            s->fd_manifest_budget)
        return;
    struct reload_req req;
    memset(&req, 0, sizeof req);
    req.ds_idx = ds_idx;
    req.dir_fd = ds->dir_fd;
    req.base = ds->manifest_base;
    memcpy(req.ds_id, s->datasets[ds_idx].id, sizeof req.ds_id);
    if (reload_queue_push_req(&s->reload_q, &req) == 0) {
        s->reload_reserved_fds += fd_need;
        ds->reload_inflight = 1;
        ds->reload_again = 0;
        ds->reload_retry_at = (struct timespec){0, 0};
    }
}

static void reactor_check_dataset_stat(struct server_ctx *s, size_t ds_idx);

/* Rechecks the exact dsview pinned by an in-flight connection without blocking the reactor on file reads. */
static void reactor_check_retained_view(struct server_ctx *s, struct dsview *v, size_t ds_idx)
{
    if (ds_idx >= s->count)
        return;
    struct ds_state *ds = &s->ds[ds_idx];
    if (!ds->is_manifest || v == NULL || v == ds->view) {
        reactor_check_dataset_stat(s, ds_idx);
        return;
    }
    if (v->man == NULL)
        return;
    enum tilefile_stat_cmp sc = manifest_check_stat_all(v->man, &v->man_last_stat, v->seg_last_stats);
    if (sc == TILEFILE_STAT_MUTATED) {
        atomic_store_explicit(&v->mutated_latch, 1, memory_order_release);
        manifest_set_bypass_cache(v->man, 1);
        uint64_t ids[MANIFEST_MAX_FILES];
        reactor_queue_view_purge(v, ids, manifest_cache_ids(v->man, ids));
    } else if (sc == TILEFILE_STAT_CTIME_ONLY) {
        uint64_t old_ids[MANIFEST_MAX_FILES];
        uint32_t old_n = 0u;
        manifest_rotate_cache_epoch(v->man, old_ids, &old_n);
        reactor_queue_view_purge(v, old_ids, old_n);
        atomic_fetch_add_explicit(&v->hdr_need_gen, 1u, memory_order_acq_rel);
    }
}

static void reactor_check_dataset_stat(struct server_ctx *s, size_t ds_idx)
{
    struct ds_state *ds = &s->ds[ds_idx];
    if (ds->is_manifest) {
        reactor_try_queue_reload(s, ds_idx);
        if (ds->view == NULL || ds->view->man == NULL)
            return;
        enum tilefile_stat_cmp sc =
            manifest_check_stat_all(ds->view->man, &ds->view->man_last_stat, ds->view->seg_last_stats);
        if (sc == TILEFILE_STAT_MUTATED) {
            if (!ds->mutated) {
                ds->mutated = 1;
                atomic_store_explicit(&ds->view->mutated_latch, 1, memory_order_release);
                ds->gen++;
                manifest_set_bypass_cache(ds->view->man, 1);
                uint64_t ids[MANIFEST_MAX_FILES];
                reactor_queue_view_purge(ds->view, ids, manifest_cache_ids(ds->view->man, ids));
            }
        } else if (sc == TILEFILE_STAT_CTIME_ONLY) {
            ds->gen++;
            ds->ctime_gen = ds->gen;
            uint64_t old_ids[MANIFEST_MAX_FILES];
            uint32_t old_n = 0u;
            manifest_rotate_cache_epoch(ds->view->man, old_ids, &old_n);
            reactor_queue_view_purge(ds->view, old_ids, old_n);
            atomic_store_explicit(&ds->view->hdr_need_gen, ds->gen, memory_order_release);
        }
        return;
    }
    struct tilefile_stat_snap cur;
    memset(&cur, 0, sizeof cur);
    enum tilefile_stat_cmp sc = tilefile_check_stat_against(&s->datasets[ds_idx].file, &ds->last_stat, &cur);
    if (sc == TILEFILE_STAT_NO_FD)
        return;
    if (sc == TILEFILE_STAT_MUTATED) {
        if (!ds->mutated) {
            ds->mutated = 1;
            atomic_store_explicit(&ds->mutated_latch, 1, memory_order_release);
            ds->gen++;
            if (ds->is_v2) {
                tilefile_set_bypass_cache(&s->datasets[ds_idx].file, 1);
                atomic_store_explicit(&ds->purge_ds_id, tilefile_dataset_id(&s->datasets[ds_idx].file),
                                      memory_order_release);
            }
        }
    } else if (sc == TILEFILE_STAT_CTIME_ONLY) {
        ds->last_stat = cur;
        ds->gen++;
        ds->ctime_gen = ds->gen;
        if (ds->is_v2) {
            /* Rotate cache epoch to a fresh dataset_id (and require on-disk 512B header revalidation on worker):
             * stale pre-ctime blocks are unreachable and purged on worker (defeating write+utimes tampering),
             * while healthy chmod/rename keeps the checked-data cache active under the new epoch! */
            uint64_t old_id = tilefile_rotate_cache_epoch(&s->datasets[ds_idx].file);
            if (old_id != 0u)
                atomic_store_explicit(&ds->purge_ds_id, old_id, memory_order_release);
            atomic_store_explicit(&ds->hdr_need_gen, ds->gen, memory_order_release);
        }
    }
}

static int socket_has_error(int fd)
{
    int err = 0;
    socklen_t len = sizeof err;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0)
        return 1;
    return err != 0;
}

static int api_wait_add(struct server_api_queue *wl, struct conn *c)
{
    return server_apiq_push(wl, c, route_is_count(c->route.kind));
}

static void api_wait_remove(struct server_api_queue *wl, struct conn *c)
{
    server_apiq_remove(wl, c);
}

static struct conn *api_wait_pop_eligible(struct server_api_queue *wl, int allow_count)
{
    return (struct conn *)server_apiq_pop(wl, allow_count);
}

struct reload_wait_list {
    struct conn *items[SERVER_MAX_CONNECTIONS];
    size_t count;
};

static int reload_wait_add(struct reload_wait_list *wl, struct conn *c)
{
    if (wl->count >= SERVER_MAX_CONNECTIONS)
        return -1;
    wl->items[wl->count++] = c;
    return 0;
}

static void reload_wait_remove(struct reload_wait_list *wl, struct conn *c)
{
    for (size_t i = 0u; i < wl->count; i++) {
        if (wl->items[i] == c) {
            for (size_t j = i + 1u; j < wl->count; j++)
                wl->items[j - 1u] = wl->items[j];
            wl->count--;
            return;
        }
    }
}

struct export_wait_list {
    struct conn *items[SERVER_EXPORT_QUEUE];
    size_t count;
};

static int export_wait_add(struct export_wait_list *wl, struct conn *c)
{
    if (wl->count >= SERVER_EXPORT_QUEUE)
        return -1;
    wl->items[wl->count++] = c;
    return 0;
}

static void export_wait_remove(struct export_wait_list *wl, struct conn *c)
{
    for (size_t i = 0; i < wl->count; i++) {
        if (wl->items[i] == c) {
            for (size_t j = i + 1; j < wl->count; j++)
                wl->items[j - 1] = wl->items[j];
            wl->count--;
            return;
        }
    }
}

static struct conn *export_wait_pop_front(struct export_wait_list *wl)
{
    if (wl->count == 0)
        return NULL;
    struct conn *c = wl->items[0];
    for (size_t j = 1; j < wl->count; j++)
        wl->items[j - 1] = wl->items[j];
    wl->count--;
    return c;
}

static uint64_t current_rss_bytes(void)
{
#ifdef __APPLE__
    struct mach_task_basic_info info;
    mach_msg_type_number_t cnt = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &cnt) == KERN_SUCCESS)
        return (uint64_t)info.resident_size;
    return 0u;
#elif defined(__linux__)
    int fd;
    do {
        fd = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
        return 0u;
    char buf[128];
    ssize_t n;
    do {
        n = read(fd, buf, sizeof buf - 1u);
    } while (n < 0 && errno == EINTR);
    close(fd);
    if (n <= 0)
        return 0u;
    buf[n] = '\0';
    char *p = buf;
    while (*p == ' ' || *p == '\t')
        p++;
    while (*p >= '0' && *p <= '9')
        p++;
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p < '0' || *p > '9')
        return 0u;
    char *end = NULL;
    errno = 0;
    unsigned long long pages = strtoull(p, &end, 10);
    if (errno == ERANGE || end == p)
        return 0u;
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0)
        return 0u;
    uint64_t ups = (uint64_t)ps;
    return (uint64_t)pages <= UINT64_MAX / ups ? (uint64_t)pages * ups : 0u;
#else
    return 0u;
#endif
}

static void format_metrics_body(const struct server_ctx *s, size_t active_conns, size_t running_api,
                                size_t running_counts, size_t running_exports, const struct server_api_queue *api_wait,
                                const struct export_wait_list *export_wait, struct text *t)
{
    add(t, "# HELP gpstiles_http_requests_total Total HTTP responses by route and status code.\n");
    add(t, "# TYPE gpstiles_http_requests_total counter\n");
    for (size_t r = 0u; r < MROUTE_N; r++) {
        for (size_t c = 0u; c < MCODE_N; c++) {
            uint64_t v = s->metrics.requests_total[r][c];
            int baseline = (r != MROUTE_ERROR && r != MROUTE_OPTIONS && c == MCODE_200) ||
                           ((r == MROUTE_TILE || r == MROUTE_COUNTS_TILE) && c == MCODE_304);
            if (v > 0u || baseline)
                add(t, "gpstiles_http_requests_total{route=\"%s\",code=\"%s\"} %" PRIu64 "\n", MROUTE_NAMES[r],
                    MCODE_NAMES[c], v);
        }
    }

    add(t, "# HELP gpstiles_http_request_duration_seconds Request handling duration in seconds by route.\n");
    add(t, "# TYPE gpstiles_http_request_duration_seconds histogram\n");
    for (size_t r = 0u; r < MROUTE_N; r++) {
        uint64_t total = s->metrics.dur_count[r];
        uint64_t cum = 0u;
        for (size_t b = 0u; b < MBUCKET_N; b++) {
            cum += s->metrics.dur_buckets[r][b];
            add(t, "gpstiles_http_request_duration_seconds_bucket{route=\"%s\",le=\"%s\"} %" PRIu64 "\n",
                MROUTE_NAMES[r], MBUCKET_LE[b], cum);
        }
        add(t, "gpstiles_http_request_duration_seconds_bucket{route=\"%s\",le=\"+Inf\"} %" PRIu64 "\n",
            MROUTE_NAMES[r], total);
        add(t, "gpstiles_http_request_duration_seconds_sum{route=\"%s\"} %.6f\n", MROUTE_NAMES[r],
            (double)s->metrics.dur_sum_ns[r] / 1e9);
        add(t, "gpstiles_http_request_duration_seconds_count{route=\"%s\"} %" PRIu64 "\n", MROUTE_NAMES[r], total);
    }

    add(t, "# HELP gpstiles_tile_304_inline_total Total tile 304 responses served inline on the reactor.\n");
    add(t, "# TYPE gpstiles_tile_304_inline_total counter\n");
    add(t, "gpstiles_tile_304_inline_total %" PRIu64 "\n", s->metrics.tile_304_inline_total);

    add(t, "# HELP gpstiles_tile_304_bypass_total Total conditional tile requests bypassed from inline 304.\n");
    add(t, "# TYPE gpstiles_tile_304_bypass_total counter\n");
    for (size_t i = 0u; i < BYPASS_N; i++)
        add(t, "gpstiles_tile_304_bypass_total{reason=\"%s\"} %" PRIu64 "\n", MBYPASS_NAMES[i],
            s->metrics.tile_304_bypass_total[i]);

    uint64_t png_now = tilefile_total_png_encodes();
    uint64_t png_enc = png_now >= s->base_png_encodes ? png_now - s->base_png_encodes : 0u;
    add(t, "# HELP gpstiles_png_encodes_total Total PNG tile encodes executed by the server.\n");
    add(t, "# TYPE gpstiles_png_encodes_total counter\n");
    add(t, "gpstiles_png_encodes_total %" PRIu64 "\n", png_enc);

    uint64_t rd_now = tilefile_total_chunk_reads();
    uint64_t rd_cnt = rd_now >= s->base_chunk_reads ? rd_now - s->base_chunk_reads : 0u;
    add(t, "# HELP gpstiles_chunk_reads_total Total disk block or chunk reads performed by the server.\n");
    add(t, "# TYPE gpstiles_chunk_reads_total counter\n");
    add(t, "gpstiles_chunk_reads_total %" PRIu64 "\n", rd_cnt);

    add(t, "# HELP gpstiles_connections_active Current number of active client connections.\n");
    add(t, "# TYPE gpstiles_connections_active gauge\n");
    add(t, "gpstiles_connections_active %zu\n", active_conns);

    size_t non_count_busy = running_api >= running_counts ? running_api - running_counts : 0u;
    add(t, "# HELP gpstiles_workers_busy Current number of busy worker slots by disjoint pool.\n");
    add(t, "# TYPE gpstiles_workers_busy gauge\n");
    add(t, "gpstiles_workers_busy{pool=\"api\"} %zu\n", non_count_busy);
    add(t, "gpstiles_workers_busy{pool=\"count\"} %zu\n", running_counts);
    add(t, "gpstiles_workers_busy{pool=\"export\"} %zu\n", running_exports);

    size_t non_count_wait = api_wait->count >= api_wait->waiting_counts ? api_wait->count - api_wait->waiting_counts : 0u;
    add(t, "# HELP gpstiles_queue_depth Current number of queued connections waiting for workers.\n");
    add(t, "# TYPE gpstiles_queue_depth gauge\n");
    add(t, "gpstiles_queue_depth{queue=\"api\"} %zu\n", non_count_wait);
    add(t, "gpstiles_queue_depth{queue=\"count\"} %zu\n", api_wait->waiting_counts);
    add(t, "gpstiles_queue_depth{queue=\"export\"} %zu\n", export_wait->count);

    add(t, "# HELP gpstiles_dataset_corrupt Dataset corruption latch state (1 if corruption detected, else 0).\n");
    add(t, "# TYPE gpstiles_dataset_corrupt gauge\n");
    for (size_t i = 0u; i < s->count; i++)
        add(t, "gpstiles_dataset_corrupt{dataset=\"%s\"} %d\n", s->datasets[i].id, s->ds[i].corrupt ? 1 : 0);

    add(t, "# HELP gpstiles_dataset_mutated Dataset on-disk mutation latch state (1 if dev/ino/size/mtime changed, else 0).\n");
    add(t, "# TYPE gpstiles_dataset_mutated gauge\n");
    for (size_t i = 0u; i < s->count; i++)
        add(t, "gpstiles_dataset_mutated{dataset=\"%s\"} %d\n", s->datasets[i].id, s->ds[i].mutated ? 1 : 0);

    add(t, "# HELP gpstiles_export_aborts_total Total aborted CSV exports by reason.\n");
    add(t, "# TYPE gpstiles_export_aborts_total counter\n");
    add(t, "gpstiles_export_aborts_total{reason=\"slow_client\"} %" PRIu64 "\n", s->metrics.export_aborts_slow);
    add(t, "gpstiles_export_aborts_total{reason=\"error\"} %" PRIu64 "\n", s->metrics.export_aborts_err);

    struct blkcache_stats cs;
    blkcache_stats_snapshot(s->cache, &cs);
    add(t, "# HELP gpstiles_cache_used_bytes Current bytes occupied in the checked-data block cache.\n");
    add(t, "# TYPE gpstiles_cache_used_bytes gauge\n");
    add(t, "gpstiles_cache_used_bytes %" PRIu64 "\n", cs.used_bytes);

    add(t, "# HELP gpstiles_cache_capacity_bytes Configured capacity of the checked-data block cache in bytes.\n");
    add(t, "# TYPE gpstiles_cache_capacity_bytes gauge\n");
    add(t, "gpstiles_cache_capacity_bytes %" PRIu64 "\n", cs.capacity_bytes);

    add(t, "# HELP gpstiles_cache_entries Current number of cached blocks in the checked-data block cache.\n");
    add(t, "# TYPE gpstiles_cache_entries gauge\n");
    add(t, "gpstiles_cache_entries %" PRIu64 "\n", cs.entries);

    add(t, "# HELP gpstiles_cache_hits_total Total checked-data block cache hits.\n");
    add(t, "# TYPE gpstiles_cache_hits_total counter\n");
    add(t, "gpstiles_cache_hits_total %" PRIu64 "\n", cs.hits);

    add(t, "# HELP gpstiles_cache_misses_total Total checked-data block cache misses.\n");
    add(t, "# TYPE gpstiles_cache_misses_total counter\n");
    add(t, "gpstiles_cache_misses_total %" PRIu64 "\n", cs.misses);

    uint64_t err_drop = atomic_load_explicit(&s->log_q.err_dropped_total, memory_order_relaxed);
    uint64_t acc_drop = atomic_load_explicit(&s->log_q.access_dropped_total, memory_order_relaxed);
    add(t, "# HELP gpstiles_log_dropped_total Total log lines dropped due to full async stderr ring.\n");
    add(t, "# TYPE gpstiles_log_dropped_total counter\n");
    add(t, "gpstiles_log_dropped_total{stream=\"error\"} %" PRIu64 "\n", err_drop);
    add(t, "gpstiles_log_dropped_total{stream=\"access\"} %" PRIu64 "\n", acc_drop);

    add(t, "# HELP gpstiles_process_resident_bytes Current resident set size (RSS) of the gpstiles process in bytes.\n");
    add(t, "# TYPE gpstiles_process_resident_bytes gauge\n");
    add(t, "gpstiles_process_resident_bytes %" PRIu64 "\n", current_rss_bytes());

    char ver_safe[65];
    log_sanitize(ver_safe, sizeof ver_safe, GPSTILES_VERSION);
    for (char *vp = ver_safe; *vp != '\0'; vp++) {
        if (*vp == '\\')
            *vp = '/';
    }
    add(t, "# HELP gpstiles_build_info Build version metadata for the running gpstiles server.\n");
    add(t, "# TYPE gpstiles_build_info gauge\n");
    add(t, "gpstiles_build_info{version=\"%s\"} 1\n", ver_safe);
}

static void reactor_free_resp(struct server_ctx *s, struct conn *c)
{
    free(c->resp_owned_body);
    c->resp_owned_body = NULL;
    c->resp_body = NULL;
    c->resp_head_len = 0;
    c->resp_head_sent = 0;
    c->resp_body_len = 0;
    c->resp_body_sent = 0;
    if (c->view != NULL) {
        dsview_release_ctx(s, c->view);
        c->view = NULL;
    }
}

static void reactor_close_conn(struct server_ctx *s, struct conn *c, size_t *active_conns)
{
    if (c->completion_pending) {
        uint64_t wb = c->state == CONN_WRITING_ERR ? (uint64_t)c->err_sent
                                                   : (uint64_t)(c->resp_head_sent + c->resp_body_sent);
        reactor_flush_completion(s, c, wb);
    }
    reactor_free_resp(s, c);
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    c->state = CONN_FREE;
    c->used = 0;
    c->scan_pos = 0;
    c->head_len = 0;
    c->skipped_leading_crlf = 0;
    c->req_count = 0;
    c->was_export = 0;
    c->was_count = 0;
    c->has_pre_etag = 0;
    c->pipelined_pending = 0;
    c->completion_pending = 0;
    c->linger_dropped = 0;
    c->read_closed = 0;
    (*active_conns)--;
}

static void reactor_start_linger(struct server_ctx *s, struct conn *c, size_t *active_conns)
{
    reactor_free_resp(s, c);
    if (shutdown(c->fd, SHUT_WR) != 0) {
        reactor_close_conn(s, c, active_conns);
        return;
    }
    c->state = CONN_LINGER;
    c->linger_dropped = 0;
    c->deadline = seconds_from_now(1);
}

static void reactor_arm_completion(struct conn *c, enum metric_route mr, int status, int is_inline)
{
    c->completion_pending = 1;
    c->comp_mroute = mr;
    c->comp_status = status;
    c->comp_inline = is_inline;
}

static void reactor_start_error(struct server_ctx *s, struct conn *c, int status, const char *message, int send_body,
                                int linger, int timeout, size_t *active_conns)
{
    if (status >= 500)
        log_http_event(&s->log_q, status, &c->route, message, NULL);
    reactor_free_resp(s, c);
    c->err_len = format_error_response(c->err_buf, sizeof c->err_buf, status, message, send_body, 0, 0, 0, s->cors_hdr,
                                       s->cors_enabled);
    c->err_sent = 0;
    c->linger_after_err = linger;
    reactor_arm_completion(c, metric_route_of_route(&c->route), status, 1);
    if (c->err_len == 0) {
        reactor_close_conn(s, c, active_conns);
        return;
    }
    c->state = CONN_WRITING_ERR;
    c->deadline = seconds_from_now(timeout < 2 ? timeout : 2);
}

/* Writes as much of CONN_WRITING_RESP as possible non-blockingly via writev().
 * Returns 1 if the response finished on a keep-alive connection with pipelined bytes already buffered
 * (so the caller should continue dispatching iteratively without recursion), 0 otherwise. */
static int reactor_write_resp_step(struct server_ctx *s, struct conn *c, size_t *active_conns)
{
    struct iovec iov[2];
    int iovcnt = 0;
    if (c->resp_head_sent < c->resp_head_len) {
        iov[iovcnt].iov_base = c->resp_head + c->resp_head_sent;
        iov[iovcnt].iov_len = c->resp_head_len - c->resp_head_sent;
        iovcnt++;
    }
    if (c->resp_body_sent < c->resp_body_len) {
        iov[iovcnt].iov_base = (void *)(uintptr_t)(c->resp_body + c->resp_body_sent);
        iov[iovcnt].iov_len = c->resp_body_len - c->resp_body_sent;
        iovcnt++;
    }
    ssize_t sent = iovcnt > 0 ? writev(c->fd, iov, iovcnt) : 0;
    if (sent < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            return 0;
        reactor_close_conn(s, c, active_conns);
        return 0;
    }
    if (sent == 0 && iovcnt > 0) {
        reactor_close_conn(s, c, active_conns);
        return 0;
    }
    size_t n = (size_t)sent;
    size_t head_rem = c->resp_head_len - c->resp_head_sent;
    if (n <= head_rem) {
        c->resp_head_sent += n;
    } else {
        c->resp_head_sent = c->resp_head_len;
        c->resp_body_sent += (n - head_rem);
    }
    if (c->resp_head_sent >= c->resp_head_len && c->resp_body_sent >= c->resp_body_len) {
        reactor_flush_completion(s, c, (uint64_t)(c->resp_head_sent + c->resp_body_sent));
        int keep = c->resp_keep_alive;
        reactor_free_resp(s, c);
        if (keep) {
            size_t rem = c->used - c->head_len;
            if (rem > 0)
                memmove(c->buf, c->buf + c->head_len, rem);
            c->used = rem;
            c->scan_pos = 0;
            c->head_len = 0;
            c->skipped_leading_crlf = 0;
            c->req_count++;
            if (c->used > 0) {
                c->state = CONN_READING;
                c->deadline = seconds_from_now(s->timeout);
                return 1; /* iterative pipelined re-dispatch */
            }
            if (c->read_closed) {
                reactor_close_conn(s, c, active_conns);
                return 0;
            }
            c->state = CONN_IDLE;
            c->deadline = seconds_from_now(s->idle_timeout);
            return 0;
        }
        reactor_start_linger(s, c, active_conns);
    }
    return 0;
}

/* Finds the byte offset right after the first "\r\n\r\n" in buf[start..used), or 0 if not complete yet. */
static size_t find_head_end_from(const char *buf, size_t start, size_t used)
{
    if (used < 4)
        return 0;
    for (size_t i = start; i + 4 <= used; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n')
            return i + 4;
    }
    return 0;
}

static int has_crlf(const char *buf, size_t used)
{
    for (size_t i = 0; i + 2 <= used; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n')
            return 1;
    }
    return 0;
}

NOINLINE void server_head_decide_opts(char *buf, struct server_head_state *st, const struct dataset *datasets,
                                             size_t count, const char *const *allow_hosts, size_t allow_host_count,
                                             int allow_cors, struct server_head_decision *out)
{
    memset(out, 0, sizeof *out);
    if (buf == NULL || st == NULL) {
        out->status = SERVER_HEAD_ERROR;
        out->error_code = 400;
        out->error_msg = "bad request";
        out->route = error_route(ROUTE_BAD_REQUEST, "bad request");
        return;
    }
    /* RFC 9112 §2.2: ignore at most one leading CRLF before the request line, even if split across reads. */
    if (!st->skipped_leading_crlf && st->used >= 2u) {
        st->skipped_leading_crlf = 1;
        if (buf[0] == '\r' && buf[1] == '\n') {
            st->used -= 2u;
            if (st->used > 0u)
                memmove(buf, buf + 2, st->used);
            st->scan_pos = st->scan_pos >= 2u ? st->scan_pos - 2u : 0u;
        }
    }

    size_t search_from = st->scan_pos >= 3u ? st->scan_pos - 3u : 0u;
    size_t hlen = find_head_end_from(buf, search_from, st->used);
    if (hlen == 0u) {
        if (st->used > st->scan_pos && memchr(buf + st->scan_pos, '\0', st->used - st->scan_pos) != NULL) {
            enum server_http_method rm = classify_method_prefix(buf, st->used);
            out->status = SERVER_HEAD_ERROR;
            out->error_code = 400;
            out->error_msg = "bad request";
            out->method_kind = rm;
            out->is_head = (rm == SERVER_METHOD_HEAD);
            out->route = error_route(ROUTE_BAD_REQUEST, "bad request");
            return;
        }
        st->scan_pos = st->used;
        if (st->used >= SERVER_MAX_REQUEST) {
            enum server_http_method rm = classify_method_prefix(buf, st->used);
            int has_line = has_crlf(buf, st->used);
            out->status = SERVER_HEAD_ERROR;
            out->error_code = has_line ? 431 : 414;
            out->error_msg = has_line ? "request headers too large" : "request line too long";
            out->method_kind = rm;
            out->is_head = (rm == SERVER_METHOD_HEAD);
            out->route = error_route(ROUTE_BAD_REQUEST, "too large");
            return;
        }
        out->status = SERVER_HEAD_INCOMPLETE;
        return;
    }

    enum server_http_method rm = classify_method_prefix(buf, hlen);
    out->method_kind = rm;
    out->is_head = (rm == SERVER_METHOD_HEAD);
    out->route = error_route(ROUTE_BAD_REQUEST, "bad request");
    if (hlen > st->scan_pos && memchr(buf + st->scan_pos, '\0', hlen - st->scan_pos) != NULL) {
        out->status = SERVER_HEAD_ERROR;
        out->error_code = 400;
        out->error_msg = "bad request";
        return;
    }

    struct request req;
    const char *bad = parse_head(buf, hlen, &req);
    if (bad != NULL) {
        out->status = SERVER_HEAD_ERROR;
        out->error_code = 400;
        out->error_msg = bad;
        return;
    }
    rm = strcmp(req.method, "GET") == 0    ? SERVER_METHOD_GET
         : strcmp(req.method, "HEAD") == 0 ? SERVER_METHOD_HEAD
                                           : SERVER_METHOD_OTHER;
    out->method_kind = rm;
    out->is_head = (rm == SERVER_METHOD_HEAD);
    if (req.host != NULL && !safe_host_ex(req.host, req.host_length, allow_hosts, allow_host_count)) {
        out->status = SERVER_HEAD_ERROR;
        out->error_code = 403;
        out->error_msg = "this server only answers requests for localhost, an IP address, or an allowed host";
        return;
    }
    if (allow_cors && strcmp(req.method, "OPTIONS") == 0) {
        if (req.has_body) {
            out->status = SERVER_HEAD_ERROR;
            out->error_code = 400;
            out->error_msg = "request body not supported";
            out->route = error_route(ROUTE_BAD_REQUEST, "request body not supported");
            return;
        }
        out->route = server_route("GET", req.target, datasets, count, st->poly_text);
        out->is_options = 1;
        out->status = SERVER_HEAD_OK;
        out->head_len = hlen;
        out->headers_off = (size_t)(req.headers - buf);
        out->headers_len = req.headers_len;
        out->http11 = req.http11;
        out->keep_alive = req.saw_close ? 0 : (req.http11 ? 1 : req.saw_keep_alive);
        return;
    }

    struct route r = server_route(req.method, req.target, datasets, count, st->poly_text);
    out->route = r;
    if (r.kind == ROUTE_BAD_METHOD) {
        out->status = SERVER_HEAD_ERROR;
        out->error_code = 405;
        out->error_msg = r.message;
        return;
    }
    if (req.has_body) {
        out->status = SERVER_HEAD_ERROR;
        out->error_code = 400;
        out->error_msg = "request body not supported";
        out->route = error_route(ROUTE_BAD_REQUEST, "request body not supported");
        return;
    }
    if (r.kind == ROUTE_BAD_REQUEST) {
        out->status = SERVER_HEAD_ERROR;
        out->error_code = 400;
        out->error_msg = r.message;
        return;
    }

    out->status = SERVER_HEAD_OK;
    out->head_len = hlen;
    out->headers_off = (size_t)(req.headers - buf);
    out->headers_len = req.headers_len;
    out->host_off = req.host != NULL ? (size_t)(req.host - buf) : 0u;
    out->host_len = req.host != NULL ? req.host_length : 0u;
    out->http11 = req.http11;
    out->keep_alive = req.saw_close ? 0 : (req.http11 ? 1 : req.saw_keep_alive);
}

void server_head_decide(char *buf, struct server_head_state *st, const struct dataset *datasets, size_t count,
                        struct server_head_decision *out)
{
    server_head_decide_opts(buf, st, datasets, count, NULL, 0u, 0, out);
}

static void reactor_finish_inline(struct server_ctx *s, struct conn *c, enum metric_route mr, size_t *active_conns,
                                  int *inline_ready)
{
    reactor_arm_completion(c, mr, c->resp_status, 1);
    if (c->outcome == OUTCOME_WRITE_RESP) {
        c->resp_head_sent = 0;
        c->resp_body_sent = 0;
        c->state = CONN_WRITING_RESP;
        c->deadline = seconds_from_now(6 * s->timeout);
        *inline_ready = 1;
    } else {
        reactor_close_conn(s, c, active_conns);
    }
}

static NOINLINE void reactor_enqueue_api(struct server_ctx *s, struct conn *c, size_t *active_conns,
                                                size_t *running_api, size_t *running_counts,
                                                struct server_api_queue *api_wait)
{
    int is_count = route_is_count(c->route.kind);
    int can_run = (*running_api < SERVER_API_WORKERS) && (!is_count || *running_counts < SERVER_MAX_COUNTS);
    if (can_run) {
        c->state = CONN_IN_API;
        c->was_count = is_count;
        (*running_api)++;
        if (is_count)
            (*running_counts)++;
        if (queue_push(&s->api_q, c, 1) != 0) {
            (*running_api)--;
            if (is_count)
                (*running_counts)--;
            c->was_count = 0;
            reactor_start_error(s, c, 503, "server busy", !c->is_head, 1, s->timeout, active_conns);
        }
        return;
    }
    if (api_wait_add(api_wait, c) == 0) {
        c->state = CONN_API_WAIT;
        c->read_closed = 0;
        c->deadline = seconds_from_now(6 * s->timeout);
        return;
    }
    reactor_start_error(s, c, 503, is_count ? "too many concurrent counts" : "server busy", !c->is_head, 1, s->timeout,
                        active_conns);
}

static int reactor_park_reload(struct server_ctx *s, struct conn *c, struct reload_wait_list *reload_wait,
                               size_t *active_conns)
{
    if (reload_wait_add(reload_wait, c) == 0) {
        if (c->state != CONN_RELOAD_WAIT)
            c->deadline = seconds_from_now(s->timeout);
        c->state = CONN_RELOAD_WAIT;
        c->read_closed = 0;
        return 0;
    }
    reactor_start_error(s, c, 503, "server busy", !c->is_head, 1, s->timeout, active_conns);
    return -1;
}

static void reactor_dispatch_parsed(struct server_ctx *s, struct conn *c, size_t *active_conns, size_t *running_api,
                                    size_t *running_counts, struct server_api_queue *api_wait, size_t *running_exports,
                                    struct export_wait_list *export_wait, struct reload_wait_list *reload_wait,
                                    int *inline_ready)
{
    *inline_ready = 0;
    const struct route r = c->route;
    const char *hdrs = c->buf + c->headers_off;
    size_t hdrs_len = c->headers_len;

    /* Check manifest hot-reload before serving /api/datasets or any dataset-scoped route. */
    if (r.kind == ROUTE_DATASETS && s->has_manifests) {
        int any_reloading = 0;
        for (size_t i = 0u; i < s->count; i++) {
            if (s->ds[i].is_manifest) {
                reactor_check_dataset_stat(s, i);
                if (s->ds[i].reload_inflight)
                    any_reloading = 1;
            }
        }
        if (any_reloading) {
            c->reload_all = 1;
            (void)reactor_park_reload(s, c, reload_wait, active_conns);
            return;
        }
        const char *etag = s->datasets_etag;
        if (headers_match_etag(hdrs, hdrs_len, etag)) {
            set_resp_304(c, s, etag, "private, no-cache", "");
        } else {
            unsigned char *copy = malloc(s->datasets_json_len > 0u ? s->datasets_json_len : 1u);
            if (copy == NULL) {
                set_resp_error(c, s, 500, "out of memory");
            } else {
                if (s->datasets_json_len > 0u)
                    memcpy(copy, s->datasets_json, s->datasets_json_len);
                char extra[128];
                snprintf(extra, sizeof extra, "ETag: %s\r\nCache-Control: private, no-cache\r\n", etag);
                set_resp_200(c, s, "application/json", extra, copy, copy, s->datasets_json_len);
            }
        }
        reactor_finish_inline(s, c, MROUTE_DATASETS, active_conns, inline_ready);
        return;
    }

    size_t ds_idx = 0u;
    c->v_match = 0;
    if (r.dataset != NULL) {
        ds_idx = (size_t)(r.dataset - s->datasets);
        c->ds_idx = ds_idx;
        if (s->ds[ds_idx].is_manifest) {
            reactor_check_dataset_stat(s, ds_idx);
            if (s->ds[ds_idx].reload_inflight) {
                c->reload_all = 0;
                (void)reactor_park_reload(s, c, reload_wait, active_conns);
                return;
            }
        } else if (r.kind == ROUTE_TILE || route_is_count(r.kind) || r.kind == ROUTE_EXPORT ||
                   r.kind == ROUTE_TILEJSON) {
            reactor_check_dataset_stat(s, ds_idx);
        }
    }

    /* 1c. Reactor-inline TileJSON 3.0.0 metadata (checks dataset health; absolute URLs from validated Host). */
    if (r.kind == ROUTE_TILEJSON) {
        if (s->ds[ds_idx].corrupt || s->ds[ds_idx].mutated) {
            set_resp_error(c, s, 500, s->ds[ds_idx].corrupt ? "corrupt dataset" : "mutated dataset");
        } else {
            const char *req_host = c->host_len > 0u ? (c->buf + c->host_off) : s->default_host;
            size_t req_host_len = c->host_len > 0u ? c->host_len : strlen(s->default_host);
            const char *scheme = (host_is_allowed_name(req_host, req_host_len, s->allow_hosts, s->allow_host_count) &&
                                  headers_is_https_proto(hdrs, hdrs_len))
                                     ? "https"
                                     : "http";
            struct text t = {NULL, 0, 0, 0};
            const struct manifest *man = s->ds[ds_idx].is_manifest ? s->ds[ds_idx].view->man : NULL;
            add_tilejson_view(&t, r.dataset->id, &r.dataset->file, man, s->ds[ds_idx].is_v2 ? s->ds[ds_idx].v_tag : NULL,
                              scheme, req_host, req_host_len);
            set_resp_json_st(c, s, &t, hdrs, hdrs_len, "");
        }
        reactor_finish_inline(s, c, MROUTE_TILEJSON, active_conns, inline_ready);
        return;
    }

    /* 2. Reactor-inline 304 for immutable embedded files & precomputed dataset metadata. */
    if (r.kind == ROUTE_FILE || r.kind == ROUTE_DATASETS || r.kind == ROUTE_DATASET) {
        const char *etag = NULL;
        const char *extra = "";
        if (r.kind == ROUTE_FILE) {
            etag = r.file->etag;
            extra = s->www_csp;
        } else if (r.kind == ROUTE_DATASETS) {
            etag = s->datasets_etag;
        } else {
            etag = s->ds[ds_idx].is_manifest ? s->ds[ds_idx].view->json_etag : s->ds[ds_idx].json_etag;
        }
        if (etag != NULL && !headers_match_etag(hdrs, hdrs_len, NULL) && headers_match_etag(hdrs, hdrs_len, etag)) {
            set_resp_304(c, s, etag, "private, no-cache", extra);
            reactor_finish_inline(s, c, metric_route_of_route(&r), active_conns, inline_ready);
            return;
        }
    }

    if (r.dataset != NULL && r.kind == ROUTE_HOTSPOTS && s->ds[ds_idx].is_v2) {
        struct ds_state *ds = &s->ds[ds_idx];
        c->dispatch_gen = ds->gen;
        c->v_match = (r.has_v && !ds->corrupt && !ds->mutated && strcmp(r.v_tag, ds->v_tag) == 0);
    }

    /* 4. Pre-render strong ETag + reactor-inline 304 for verified .gpt2/.gpsm tiles (0 preads, 0 PNG encodes). */
    if (r.kind == ROUTE_TILE && s->ds[ds_idx].is_v2) {
        struct ds_state *ds = &s->ds[ds_idx];
        c->dispatch_gen = ds->gen;
        c->v_match = (r.has_v && !ds->corrupt && !ds->mutated && strcmp(r.v_tag, ds->v_tag) == 0);
        if (!r.has_diff) {
            c->has_pre_etag = 1;
            server_tile_etag_fmt(r.dataset->id, ds->fp1, ds->fp2, s->render_fp1, s->render_fp2, r.tile_fmt, r.zoom,
                                 r.x, r.y, r.has_time, r.t0, r.t1, r.has_max, r.max_scale, c->req_etag, &c->etag_h1,
                                 &c->etag_h2);
            if (headers_match_etag(hdrs, hdrs_len, NULL)) {
                /* RFC 9110 wildcard '*': MUST run on worker path so corrupt files still return 500 + no-store. */
                s->metrics.tile_304_bypass_total[BYPASS_WILDCARD]++;
            } else if (headers_match_etag(hdrs, hdrs_len, c->req_etag)) {
                if (ds->corrupt) {
                    s->metrics.tile_304_bypass_total[BYPASS_CORRUPT]++;
                } else if (ds->mutated) {
                    s->metrics.tile_304_bypass_total[BYPASS_MUTATED]++;
                } else if (!etag_cache_lookup(s, ds_idx, ds->gen, &r, c->etag_h1, c->etag_h2)) {
                    if (ds->ctime_gen == ds->gen)
                        s->metrics.tile_304_bypass_total[BYPASS_CTIME]++;
                    else
                        s->metrics.tile_304_bypass_total[BYPASS_UNVERIFIED]++;
                } else {
                    s->metrics.tile_304_inline_total++;
                    char st_hdr[ANSWER_HEADERS];
                    answer_headers(s, c, elapsed_ms_since(&c->req_start), 1, st_hdr);
                    set_resp_304(c, s, c->req_etag, tile_cache_control(s, c), st_hdr);
                    reactor_finish_inline(s, c, metric_route_of_route(&r), active_conns, inline_ready);
                    return;
                }
            }
        }
    }

    /* Retain active manifest view across worker/export lifetime before queuing or dispatching. */
    if (r.dataset != NULL && s->ds[ds_idx].is_manifest)
        dsview_set_ctx(s, &c->view, s->ds[ds_idx].view);

    if (r.kind == ROUTE_EXPORT) {
        c->keep_alive = 0;
        if (*running_exports < SERVER_MAX_EXPORTS) {
            c->was_export = 1;
            c->state = CONN_IN_EXPORT;
            (*running_exports)++;
            if (queue_push(&s->export_q, c, 1) != 0) {
                (*running_exports)--;
                c->was_export = 0;
                reactor_start_error(s, c, 503, "too many concurrent exports", !c->is_head, 1, s->timeout, active_conns);
            }
            return;
        }
        if (export_wait_add(export_wait, c) == 0) {
            c->state = CONN_EXPORT_WAIT;
            c->linger_dropped = 0;
            c->read_closed = 0;
            c->deadline = seconds_from_now(s->timeout);
            return;
        }
        reactor_start_error(s, c, 503, "too many concurrent exports", !c->is_head, 1, s->timeout, active_conns);
        return;
    }

    reactor_enqueue_api(s, c, active_conns, running_api, running_counts, api_wait);
}

/* Inspects newly arrived bytes in CONN_READING in O(new bytes) time. Handles reactor-inline routes
 * (/metrics and verified non-wildcard 304s), otherwise dispatches to API / Export worker pools.
 * Sets *inline_ready = 1 when c enters CONN_WRITING_RESP inline so the caller can optimistically flush. */
static void reactor_try_dispatch(struct server_ctx *s, struct conn *c, size_t *active_conns, size_t *running_api,
                                 size_t *running_counts, struct server_api_queue *api_wait, size_t *running_exports,
                                 struct export_wait_list *export_wait, struct reload_wait_list *reload_wait,
                                 int *inline_ready)
{
    *inline_ready = 0;
    c->pipelined_pending = 0;

    struct timespec req_t0;
    clock_gettime(CLOCK_MONOTONIC, &req_t0);
    struct server_head_state hst = {
        .used = c->used,
        .scan_pos = c->scan_pos,
        .skipped_leading_crlf = c->skipped_leading_crlf,
        .poly_text = c->poly_buf,
    };
    struct server_head_decision dec;
    server_head_decide_opts(c->buf, &hst, s->datasets, s->count, s->allow_hosts, s->allow_host_count, s->cors_enabled, &dec);
    c->used = hst.used;
    c->scan_pos = hst.scan_pos;
    c->skipped_leading_crlf = hst.skipped_leading_crlf;
    if (dec.status == SERVER_HEAD_INCOMPLETE)
        return;

    c->req_start = req_t0;
    c->req_meth = dec.method_kind;
    c->is_head = dec.is_head;
    c->route = dec.route;
    c->reload_all = 0;
    if (dec.status == SERVER_HEAD_ERROR) {
        reactor_start_error(s, c, dec.error_code, dec.error_msg, !c->is_head, 1, s->timeout, active_conns);
        return;
    }

    int keep = dec.keep_alive;
    if (c->req_count + 1u >= SERVER_KEEPALIVE_MAX)
        keep = 0;

    c->head_len = dec.head_len;
    c->headers_off = dec.headers_off;
    c->headers_len = dec.headers_len;
    c->host_off = dec.host_off;
    c->host_len = dec.host_len;
    c->http11 = dec.http11;
    c->keep_alive = keep;
    c->was_export = 0;
    c->was_count = 0;
    c->has_pre_etag = 0;

    const char *hdrs = c->buf + c->headers_off;
    size_t hdrs_len = c->headers_len;

    /* 0. Reactor-inline CORS preflight OPTIONS 204 (only reachable when --cors is enabled). */
    if (dec.is_options) {
        set_resp_204_options(c, s);
        reactor_finish_inline(s, c, MROUTE_OPTIONS, active_conns, inline_ready);
        return;
    }

    /* 1. Reactor-inline /healthz readiness & corruption/mutation probe (never queued behind workers). */
    if (dec.route.kind == ROUTE_HEALTHZ) {
        size_t unhealthy = 0u;
        for (size_t i = 0u; i < s->count; i++) {
            reactor_check_dataset_stat(s, i);
            if (s->ds[i].corrupt || s->ds[i].mutated)
                unhealthy++;
        }
        struct text t = {NULL, 0, 0, 0};
        if (unhealthy > 0u)
            add(&t, "{\"status\":\"degraded\",\"datasets\":%zu,\"unhealthy\":%zu}\n", s->count, unhealthy);
        else
            add(&t, "{\"status\":\"ok\",\"datasets\":%zu}\n", s->count);
        if (t.failed) {
            free(t.data);
            set_resp_error(c, s, 500, "out of memory");
        } else {
            set_resp_status_body(c, s, unhealthy > 0u ? 503 : 200, "application/json", "Cache-Control: no-store\r\n",
                                 (const unsigned char *)t.data, (unsigned char *)t.data, t.length);
        }
        reactor_finish_inline(s, c, MROUTE_HEALTHZ, active_conns, inline_ready);
        return;
    }

    /* 1b. Reactor-inline Prometheus /metrics (never queued behind API or export workers). */
    if (dec.route.kind == ROUTE_METRICS) {
        if (headers_match_etag(hdrs, hdrs_len, NULL)) {
            set_resp_304(c, s, NULL, "no-store", "");
        } else {
            struct text t = {NULL, 0, 0, 0};
            format_metrics_body(s, *active_conns, *running_api, *running_counts, *running_exports, api_wait,
                                export_wait, &t);
            if (t.failed) {
                free(t.data);
                set_resp_error(c, s, 500, "out of memory");
            } else {
                set_resp_200(c, s, "text/plain; version=0.0.4; charset=utf-8", "Cache-Control: no-store\r\n",
                             (const unsigned char *)t.data, (unsigned char *)t.data, t.length);
            }
        }
        reactor_finish_inline(s, c, MROUTE_METRICS, active_conns, inline_ready);
        return;
    }

    reactor_dispatch_parsed(s, c, active_conns, running_api, running_counts, api_wait, running_exports, export_wait,
                            reload_wait, inline_ready);
}

/* Iteratively dispatches and optimistically flushes up to 8 inline responses per reactor tick so
 * one pipelining client cannot monopolize the reactor across other sockets. */
static void reactor_drive_conn(struct server_ctx *s, struct conn *c, size_t *active_conns, size_t *running_api,
                               size_t *running_counts, struct server_api_queue *api_wait, size_t *running_exports,
                               struct export_wait_list *export_wait, struct reload_wait_list *reload_wait)
{
    for (unsigned iter = 0u; iter < 8u; iter++) {
        int inline_ready = 0;
        reactor_try_dispatch(s, c, active_conns, running_api, running_counts, api_wait, running_exports, export_wait,
                             reload_wait, &inline_ready);
        if (!inline_ready)
            return;
        if (!reactor_write_resp_step(s, c, active_conns))
            return;
    }
    if (c->state == CONN_READING && c->used > 0u) {
        if (find_head_end_from(c->buf, 0u, c->used) > 0u)
            c->pipelined_pending = 1;
        else if (c->read_closed) {
            clock_gettime(CLOCK_MONOTONIC, &c->req_start);
            c->req_meth = classify_method_prefix(c->buf, c->used);
            c->is_head = (c->req_meth == SERVER_METHOD_HEAD);
            c->route = error_route(ROUTE_BAD_REQUEST, "request cut short");
            reactor_start_error(s, c, 400, "request cut short", !c->is_head, 0, s->timeout, active_conns);
        }
    }
}

static void reactor_promote_api_waiters(struct server_ctx *s, size_t *active_conns, size_t *running_api,
                                        size_t *running_counts, struct server_api_queue *api_wait)
{
    while (*running_api < SERVER_API_WORKERS && api_wait->count > 0) {
        struct conn *w = api_wait_pop_eligible(api_wait, *running_counts < SERVER_MAX_COUNTS);
        if (w == NULL)
            break;
        if (socket_has_error(w->fd)) {
            reactor_close_conn(s, w, active_conns);
            continue;
        }
        if (w->route.dataset != NULL && w->ds_idx < s->count &&
            (w->route.kind == ROUTE_TILE || route_is_count(w->route.kind)))
            reactor_check_retained_view(s, w->view, w->ds_idx);
        int is_count = route_is_count(w->route.kind);
        w->was_export = 0;
        w->was_count = is_count;
        w->state = CONN_IN_API;
        (*running_api)++;
        if (is_count)
            (*running_counts)++;
        if (queue_push(&s->api_q, w, 1) != 0) {
            (*running_api)--;
            if (is_count)
                (*running_counts)--;
            w->was_count = 0;
            reactor_start_error(s, w, 503, "server busy", !w->is_head, 1, s->timeout, active_conns);
        }
    }
}

static void reactor_promote_export_waiters(struct server_ctx *s, size_t *active_conns, size_t *running_exports,
                                           struct export_wait_list *export_wait)
{
    while (*running_exports < SERVER_MAX_EXPORTS && export_wait->count > 0) {
        struct conn *w = export_wait_pop_front(export_wait);
        if (socket_has_error(w->fd)) {
            reactor_close_conn(s, w, active_conns);
            continue;
        }
        if (w->route.dataset != NULL && w->ds_idx < s->count)
            reactor_check_retained_view(s, w->view, w->ds_idx);
        w->was_export = 1;
        w->state = CONN_IN_EXPORT;
        (*running_exports)++;
        if (queue_push(&s->export_q, w, 1) != 0) {
            (*running_exports)--;
            w->was_export = 0;
            reactor_start_error(s, w, 503, "too many concurrent exports", !w->is_head, 1, s->timeout, active_conns);
        }
    }
}

static int set_nonblock_cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0)
        return -1;
    int fdflags = fcntl(fd, F_GETFD);
    if (fdflags >= 0)
        (void)fcntl(fd, F_SETFD, fdflags | FD_CLOEXEC);
    return 0;
}

static size_t spawn_workers(pthread_t *threads, size_t n, void *(*fn)(void *), void *arg)
{
    sigset_t all, saved;
    sigfillset(&all);
    (void)pthread_sigmask(SIG_SETMASK, &all, &saved);
    size_t started = 0;
    for (; started < n; started++) {
        if (pthread_create(&threads[started], NULL, fn, arg) != 0)
            break;
    }
    (void)pthread_sigmask(SIG_SETMASK, &saved, NULL);
    return started;
}

static int build_datasets_json_with(const struct server_ctx *s, size_t ov_idx, const struct dsview *ov_view,
                                    char **json_out, size_t *len_out, char etag_out[SERVER_ETAG_SIZE])
{
    struct text td = {NULL, 0, 0, 0};
    add(&td, "{\"datasets\":[");
    for (size_t i = 0u; i < s->count; i++) {
        add(&td, i > 0u ? "," : "");
        const struct dsview *v = (ov_view != NULL && i == ov_idx) ? ov_view : s->ds[i].view;
        const struct manifest *man = s->ds[i].is_manifest && v != NULL ? v->man : NULL;
        const char *vtag = s->ds[i].is_manifest && v != NULL ? v->v_tag : (s->ds[i].is_v2 ? s->ds[i].v_tag : NULL);
        add_dataset_view(&td, s->datasets[i].id, &s->datasets[i].file, man, vtag);
    }
    add(&td, "]%s}\n", s->basemap_json);
    if (td.failed || td.data == NULL) {
        free(td.data);
        return -1;
    }
    *json_out = td.data;
    *len_out = td.length;
    server_etag_compute(td.data, td.length, 0, 0, etag_out);
    return 0;
}

static int rebuild_datasets_json(struct server_ctx *s)
{
    char *nj = NULL;
    size_t nlen = 0u;
    char netag[SERVER_ETAG_SIZE];
    if (build_datasets_json_with(s, SERVER_MAX_DATASETS, NULL, &nj, &nlen, netag) != 0)
        return -1;
    free(s->datasets_json);
    s->datasets_json = nj;
    s->datasets_json_len = nlen;
    memcpy(s->datasets_etag, netag, sizeof s->datasets_etag);
    return 0;
}

static void server_ctx_free_precomputed(struct server_ctx *s)
{
    free(s->www[0]);
    free(s->www[1]);
    s->www[0] = s->www[1] = NULL;
    free(s->datasets_json);
    s->datasets_json = NULL;
    for (size_t i = 0u; i < s->count && i < SERVER_MAX_DATASETS; i++) {
        free(s->ds[i].json);
        s->ds[i].json = NULL;
        dsview_release(s->ds[i].view);
        s->ds[i].view = NULL;
        if (s->ds[i].dir_fd >= 0) {
            close(s->ds[i].dir_fd);
            s->ds[i].dir_fd = -1;
        }
    }
    free(s->etag_table);
    s->etag_table = NULL;
}

int server_run(const char *host, unsigned port, unsigned timeout, const struct dataset *datasets, size_t count)
{
    return server_run_opts(host, port, timeout, datasets, count, NULL);
}

static void on_pid1_stop(int sig)
{
    _exit(128 + sig);
}

static void install_pid1_signal_handlers(void)
{
    if (getpid() != 1)
        return;
    static const int sigs[] = {SIGINT, SIGTERM};
    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++) {
        struct sigaction old_sa;
        if (sigaction(sigs[i], NULL, &old_sa) == 0 && old_sa.sa_handler == SIG_DFL) {
            struct sigaction sa;
            memset(&sa, 0, sizeof sa);
            sa.sa_handler = on_pid1_stop;
            sigemptyset(&sa.sa_mask);
            (void)sigaction(sigs[i], &sa, NULL);
        }
    }
}

/* Writes the "basemap" member of /api/datasets for --basemap URL|none (checked by the caller) into
 * out[1024] and returns the length of the URL's origin, which the page's CSP names (0 for none). */
static int basemap_member(const char *bm, const char *cr, char *out)
{
    strcpy(out, ",\"basemap\":null");
    if (bm[0] == 'n') /* none; a URL starts with http */
        return 0;
    const char *host = strstr(bm, "://") + 3;
    int n = snprintf(out, 1024, ",\"basemap\":{\"url\":\"%s\",\"credit\":\"", bm);
    /* The credit, or by default the URL's host, which ends at its port or path. */
    for (const char *p = cr != NULL ? cr : host; *p != '\0' && (cr != NULL || (*p != ':' && *p != '/')) && n < 1020;
         p++) {
        if (*p == '"' || *p == '\\')
            out[n++] = '\\';
        out[n++] = *p;
    }
    memcpy(out + n, "\"}", 3u);
    return (int)(strchr(host, '/') - bm);
}

int server_run_opts(const char *host, unsigned port, unsigned timeout, const struct dataset *datasets, size_t count,
                    const struct server_opts *opts)
{
    if (count > SERVER_MAX_DATASETS || (count > 0u && datasets == NULL)) {
        fprintf(stderr, "gpstiles serve: dataset count %zu exceeds limit %d\n", count, SERVER_MAX_DATASETS);
        return 2;
    }
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &address.sin_addr) != 1) {
        fprintf(stderr, "gpstiles serve: bad --host (want an IPv4 address such as 127.0.0.1)\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    install_pid1_signal_handlers();
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    if (listener < 0 || setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) != 0 ||
        bind(listener, (struct sockaddr *)&address, sizeof address) != 0 || listen(listener, 128) != 0 ||
        set_nonblock_cloexec(listener) != 0) {
        fprintf(stderr, "gpstiles serve: can't listen on %s:%u: %s\n", host, port, strerror(errno));
        if (listener >= 0)
            close(listener);
        return 1;
    }

    struct server_ctx s;
    memset(&s, 0, sizeof s);
    s.datasets = datasets;
    s.count = count;
    s.cache = opts != NULL ? opts->cache : NULL;
    s.timeout = (int)timeout;
    s.idle_timeout = (int)(timeout < 2u ? timeout : 2u);
    s.wake_pipe[0] = s.wake_pipe[1] = -1;
    int access_log = opts != NULL ? opts->access_log : 0;
    s.public_cache = (opts != NULL && opts->public_cache != 0);
    s.allow_hosts = (opts != NULL && opts->allow_host_count > 0u) ? opts->allow_hosts : NULL;
    s.allow_host_count = (opts != NULL && opts->allow_hosts != NULL) ? opts->allow_host_count : 0u;
    if (s.allow_host_count > SERVER_MAX_ALLOW_HOSTS)
        s.allow_host_count = SERVER_MAX_ALLOW_HOSTS;
    if (opts != NULL && opts->cors_origin != NULL && opts->cors_origin[0] != '\0') {
        s.cors_enabled = 1;
        int cn = strcmp(opts->cors_origin, "*") == 0
                     ? snprintf(s.cors_hdr, sizeof s.cors_hdr,
                                "Access-Control-Allow-Origin: *\r\n"
                                "Access-Control-Expose-Headers: X-Points, X-Points-A, X-Points-B, X-Rows, X-Total-Points, X-Snapshot, ETag, Server-Timing\r\n")
                     : snprintf(s.cors_hdr, sizeof s.cors_hdr,
                                "Access-Control-Allow-Origin: %s\r\nVary: Origin\r\n"
                                "Access-Control-Expose-Headers: X-Points, X-Points-A, X-Points-B, X-Rows, X-Total-Points, X-Snapshot, ETag, Server-Timing\r\n",
                                opts->cors_origin);
        if (cn <= 0 || (size_t)cn >= sizeof s.cors_hdr) {
            fprintf(stderr, "gpstiles serve: --cors origin too long\n");
            close(listener);
            return 2;
        }
    }
    const char *fo = opts != NULL && opts->frame_origin != NULL && opts->frame_origin[0] != '\0' ? opts->frame_origin
                                                                                                  : NULL;
    if (fo != NULL && !server_valid_frame_origin(fo)) {
        fprintf(stderr, "gpstiles serve: invalid --allow-frame-origin\n");
        close(listener);
        return 2;
    }
    /* The page's base map comes from this origin only; the page learns its URL from /api/datasets. */
    const char *bm = opts != NULL ? opts->basemap : NULL, *origin = "https://tile.openstreetmap.org";
    int origin_len = bm == NULL ? 30 : basemap_member(bm, opts->basemap_credit, s.basemap_json);
    if (bm != NULL)
        origin = bm;
    snprintf(s.www_csp, sizeof s.www_csp, "%s%s%.*s%s%s%s\r\n", WWW_CSP_A, origin_len > 0 ? " " : "", origin_len,
             origin, WWW_CSP_B, fo != NULL ? "'self' " : "'none'", fo != NULL ? fo : "");

    struct conn *conns = calloc(SERVER_MAX_CONNECTIONS, sizeof *conns);
    s.etag_table = calloc(ETAG_CACHE_SETS, sizeof *s.etag_table);

    int precomp_ok = pthread_mutex_init(&s.www_lock, NULL) == 0 && server_render_fingerprint(&s.render_fp1, &s.render_fp2) == 0;
    s.base_png_encodes = tilefile_total_png_encodes();
    s.base_chunk_reads = tilefile_total_chunk_reads();
    for (size_t i = 0u; i < SERVER_MAX_DATASETS; i++)
        s.ds[i].dir_fd = -1;
    /* Open any path-backed .gpsm manifests and compute every dataset's fingerprint + v-tag BEFORE JSON. */
    char man_err[192];
    man_err[0] = '\0';
    const char *man_err_path = NULL;
    for (size_t i = 0; i < count && precomp_ok; i++) {
        struct ds_state *ds = &s.ds[i];
        ds->gen = 1u;
        if (datasets[i].manifest_path != NULL || datasets[i].manifest != NULL) {
            ds->is_manifest = 1;
            ds->is_v2 = 1;
            s.has_manifests = 1;
            struct manifest *man = datasets[i].manifest;
            int owns_man = 0;
            if (datasets[i].manifest_path != NULL) {
                if (manifest_open_folder(datasets[i].manifest_path, &ds->dir_fd, &ds->manifest_base, man_err,
                                         sizeof man_err) != 0) {
                    man_err_path = datasets[i].manifest_path;
                    precomp_ok = 0;
                    break;
                }
                if (man == NULL) {
                    if (manifest_open_at(ds->dir_fd, ds->manifest_base, s.cache, &man, man_err, sizeof man_err) != 0) {
                        man_err_path = datasets[i].manifest_path;
                        precomp_ok = 0;
                        break;
                    }
                    owns_man = 1;
                }
            }
            ds->view = dsview_create(datasets[i].id, man, s.cache, owns_man, s.render_fp1, s.render_fp2);
            if (ds->view == NULL) {
                if (owns_man)
                    manifest_close(man);
                precomp_ok = 0;
                break;
            }
            atomic_fetch_add_explicit(&s.live_view_fds, (uint64_t)ds->view->fd_count, memory_order_relaxed);
            ds->fp1 = ds->view->fp1;
            ds->fp2 = ds->view->fp2;
            memcpy(ds->v_tag, ds->view->v_tag, sizeof ds->v_tag);
        } else {
            ds->last_stat = datasets[i].file.open_stat;
            if (datasets[i].path != NULL) /* for its tables of zones; without the folder it has none */
                (void)manifest_open_folder(datasets[i].path, &ds->dir_fd, &ds->manifest_base, man_err, sizeof man_err);
            if (tilefile_header_fingerprint(&datasets[i].file, &ds->fp1, &ds->fp2) == 0) {
                ds->is_v2 = 1;
                server_dataset_vtag(ds->fp1, ds->fp2, s.render_fp1, s.render_fp2, ds->v_tag);
            }
        }
    }
    if (precomp_ok && s.has_manifests) {
        struct rlimit rl;
        if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
            uint64_t reserve = 64u + (uint64_t)SERVER_MAX_CONNECTIONS + (uint64_t)count;
            if ((uint64_t)rl.rlim_cur > reserve)
                s.fd_manifest_budget = (uint64_t)rl.rlim_cur - reserve;
        }
    }
    if (precomp_ok && rebuild_datasets_json(&s) != 0)
        precomp_ok = 0;
    for (size_t i = 0; i < count && precomp_ok; i++) {
        struct ds_state *ds = &s.ds[i];
        if (ds->is_manifest)
            continue;
        struct text t1 = {NULL, 0, 0, 0};
        add_dataset_view(&t1, datasets[i].id, &datasets[i].file, NULL, ds->is_v2 ? ds->v_tag : NULL);
        add(&t1, "\n");
        if (t1.failed || t1.data == NULL) {
            free(t1.data);
            precomp_ok = 0;
            break;
        }
        ds->json = t1.data;
        ds->json_len = t1.length;
        server_etag_compute(ds->json, ds->json_len, 0, 0, ds->json_etag);
    }

    if (conns == NULL || s.etag_table == NULL || !precomp_ok || pipe(s.wake_pipe) != 0 ||
        set_nonblock_cloexec(s.wake_pipe[0]) != 0 || set_nonblock_cloexec(s.wake_pipe[1]) != 0 ||
        queue_init(&s.api_q, SERVER_API_WORKERS) != 0 || queue_init(&s.export_q, SERVER_MAX_EXPORTS) != 0 ||
        queue_init(&s.ret_q, SERVER_MAX_CONNECTIONS) != 0 || log_queue_init(&s.log_q, access_log) != 0 ||
        (s.has_manifests && reload_queue_init(&s.reload_q) != 0)) {
        if (man_err_path != NULL && man_err[0] != '\0')
            fprintf(stderr, "gpstiles serve: %s: %s\n", man_err_path, man_err);
        else
            fprintf(stderr, "gpstiles serve: out of memory or pipe error\n");
        close(listener);
        if (s.wake_pipe[0] >= 0)
            close(s.wake_pipe[0]);
        if (s.wake_pipe[1] >= 0)
            close(s.wake_pipe[1]);
        queue_destroy(&s.api_q);
        queue_destroy(&s.export_q);
        queue_destroy(&s.ret_q);
        reload_queue_destroy(&s.reload_q);
        log_queue_destroy(&s.log_q);
        server_ctx_free_precomputed(&s);
        free(conns);
        return 1;
    }
    for (size_t i = 0; i < SERVER_MAX_CONNECTIONS; i++)
        conns[i].fd = -1;

    pthread_t api_threads[SERVER_API_WORKERS];
    pthread_t export_threads[SERVER_MAX_EXPORTS];
    pthread_t log_thread;
    pthread_t reload_thread;
    size_t api_started = spawn_workers(api_threads, SERVER_API_WORKERS, api_worker_main, &s);
    size_t exp_started = api_started == SERVER_API_WORKERS
                             ? spawn_workers(export_threads, SERVER_MAX_EXPORTS, export_worker_main, &s)
                             : 0u;
    size_t log_started = (api_started == SERVER_API_WORKERS && exp_started == SERVER_MAX_EXPORTS)
                             ? spawn_workers(&log_thread, 1u, log_worker_main, &s.log_q)
                             : 0u;
    size_t rel_started = (s.has_manifests && api_started == SERVER_API_WORKERS && exp_started == SERVER_MAX_EXPORTS &&
                          log_started == 1u)
                             ? spawn_workers(&reload_thread, 1u, reload_worker_main, &s)
                             : 0u;
    if (api_started != SERVER_API_WORKERS || exp_started != SERVER_MAX_EXPORTS || log_started != 1u ||
        (s.has_manifests && rel_started != 1u)) {
        fprintf(stderr, "gpstiles serve: can't start worker threads\n");
        queue_stop(&s.api_q);
        queue_stop(&s.export_q);
        reload_queue_stop(&s.reload_q);
        log_queue_stop(&s.log_q);
        for (size_t i = 0; i < api_started; i++)
            pthread_join(api_threads[i], NULL);
        for (size_t i = 0; i < exp_started; i++)
            pthread_join(export_threads[i], NULL);
        if (log_started == 1u)
            pthread_join(log_thread, NULL);
        if (rel_started == 1u)
            pthread_join(reload_thread, NULL);
        close(listener);
        close(s.wake_pipe[0]);
        close(s.wake_pipe[1]);
        queue_destroy(&s.api_q);
        queue_destroy(&s.export_q);
        queue_destroy(&s.ret_q);
        reload_queue_destroy(&s.reload_q);
        log_queue_destroy(&s.log_q);
        server_ctx_free_precomputed(&s);
        free(conns);
        return 1;
    }

    socklen_t length = sizeof address;
    getsockname(listener, (struct sockaddr *)&address, &length);
    const char *pub_host = strcmp(host, "0.0.0.0") == 0 ? "127.0.0.1" : host;
    snprintf(s.default_host, sizeof s.default_host, "%s:%u", pub_host, (unsigned)ntohs(address.sin_port));
    printf("gpstiles serve: http://%s:%u/\n", host, (unsigned)ntohs(address.sin_port));
    fflush(stdout);

    struct pollfd pfds[SERVER_MAX_CONNECTIONS + 2];
    int pmap[SERVER_MAX_CONNECTIONS + 2];
    size_t active_conns = 0, running_api = 0, running_counts = 0, running_exports = 0;
    struct server_api_queue api_wait;
    struct export_wait_list export_wait;
    struct reload_wait_list reload_wait;
    memset(&api_wait, 0, sizeof api_wait);
    memset(&export_wait, 0, sizeof export_wait);
    memset(&reload_wait, 0, sizeof reload_wait);
    int accept_paused = 0;
    struct timespec accept_retry_at = {0, 0};

    for (;;) {
        /* 1. Drain wake pipe and collect all completed manifest reloads and worker returns. */
        unsigned char drain[256];
        while (read(s.wake_pipe[0], drain, sizeof drain) > 0) {
        }
        struct reload_done rdone;
        while (s.has_manifests && reload_queue_pop_done(&s.reload_q, &rdone)) {
            uint64_t fd_rel = 1u + (uint64_t)MANIFEST_MAX_FILES;
            if (s.reload_reserved_fds >= fd_rel)
                s.reload_reserved_fds -= fd_rel;
            else
                s.reload_reserved_fds = 0u;
            size_t di = rdone.ds_idx;
            if (di >= s.count || !s.ds[di].is_manifest) {
                dsview_release_ctx(&s, rdone.new_view);
                continue;
            }
            struct ds_state *ds = &s.ds[di];
            ds->reload_inflight = 0;
            if (rdone.ok && rdone.new_view != NULL) {
                /* Prepare replacement /api/datasets JSON BEFORE swapping view so publication is atomic! */
                char *new_dj = NULL;
                size_t new_dlen = 0u;
                char new_detag[SERVER_ETAG_SIZE];
                if (build_datasets_json_with(&s, di, rdone.new_view, &new_dj, &new_dlen, new_detag) != 0) {
                    dsview_release_ctx(&s, rdone.new_view);
                    ds->reload_retry_at = ms_from_now(250);
                    struct route fake_r = {.kind = ROUTE_DATASET, .dataset = &s.datasets[di]};
                    log_http_event(&s.log_q, 500, &fake_r, "manifest_reload_deferred", "out of memory");
                } else {
                    struct dsview *old_view = ds->view;
                    ds->view = rdone.new_view;
                    ds->fp1 = ds->view->fp1;
                    ds->fp2 = ds->view->fp2;
                    memcpy(ds->v_tag, ds->view->v_tag, sizeof ds->v_tag);
                    ds->corrupt = 0;
                    ds->mutated = 0;
                    ds->failed_reload_stat.valid = 0;
                    ds->reload_retry_at = (struct timespec){0, 0};
                    ds->gen++;
                    ds->ctime_gen = 0u;
                    free(s.datasets_json);
                    s.datasets_json = new_dj;
                    s.datasets_json_len = new_dlen;
                    memcpy(s.datasets_etag, new_detag, sizeof s.datasets_etag);
                    dsview_release_ctx(&s, old_view);
                }
            } else {
                dsview_release_ctx(&s, rdone.new_view);
                if (rdone.err_errno != 0) {
                    /* Transient I/O, missing/partial companion, or resource error: retry with 250ms backoff
                     * (unless reload_again already observed a newer manifest superseding this one). */
                    if (!ds->reload_again)
                        ds->reload_retry_at = ms_from_now(250);
                } else if (rdone.seen_stat.valid) {
                    ds->failed_reload_stat = rdone.seen_stat;
                }
                struct route fake_r = {.kind = ROUTE_DATASET, .dataset = &s.datasets[di]};
                log_http_event(&s.log_q, 500, &fake_r, "manifest_reload_rejected",
                               rdone.err[0] != '\0' ? rdone.err : "invalid manifest");
            }
            if (ds->reload_again) {
                ds->reload_again = 0;
                ds->reload_retry_at = (struct timespec){0, 0};
                reactor_try_queue_reload(&s, di);
            }
            int any_inflight = 0;
            for (size_t j = 0u; j < s.count; j++) {
                if (s.ds[j].is_manifest && s.ds[j].reload_inflight)
                    any_inflight = 1;
            }
            struct conn *resumed[SERVER_MAX_CONNECTIONS];
            size_t n_res = 0u;
            for (size_t k = 0u; k < reload_wait.count;) {
                struct conn *w = reload_wait.items[k];
                int ready_w = w->reload_all ? !any_inflight : (w->ds_idx == di && !ds->reload_inflight);
                if (ready_w) {
                    resumed[n_res++] = w;
                    for (size_t m = k + 1u; m < reload_wait.count; m++)
                        reload_wait.items[m - 1u] = reload_wait.items[m];
                    reload_wait.count--;
                } else {
                    k++;
                }
            }
            for (size_t k = 0u; k < n_res; k++) {
                struct conn *w = resumed[k];
                if (socket_has_error(w->fd) || ms_left(&w->deadline) <= 0) {
                    reactor_close_conn(&s, w, &active_conns);
                    continue;
                }
                int inline_ready = 0;
                reactor_dispatch_parsed(&s, w, &active_conns, &running_api, &running_counts, &api_wait,
                                        &running_exports, &export_wait, &reload_wait, &inline_ready);
                if (inline_ready && reactor_write_resp_step(&s, w, &active_conns)) {
                    reactor_drive_conn(&s, w, &active_conns, &running_api, &running_counts, &api_wait,
                                       &running_exports, &export_wait, &reload_wait);
                }
            }
        }
        struct conn *ret;
        while ((ret = queue_try_pop(&s.ret_q)) != NULL) {
            if (ret->export_abort == EXPORT_ABORT_SLOW)
                s.metrics.export_aborts_slow++;
            else if (ret->export_abort == EXPORT_ABORT_ERR)
                s.metrics.export_aborts_err++;
            if (ret->worker_corrupt && ret->route.dataset != NULL && ret->ds_idx < s.count) {
                struct ds_state *ds = &s.ds[ret->ds_idx];
                if (ds->is_manifest) {
                    if (ret->view != NULL) {
                        atomic_store_explicit(&ret->view->corrupt_latch, 1, memory_order_release);
                        manifest_set_bypass_cache(ret->view->man, 1);
                        uint64_t ids[MANIFEST_MAX_FILES];
                        reactor_queue_view_purge(ret->view, ids, manifest_cache_ids(ret->view->man, ids));
                    }
                    if (ret->view == ds->view && !ds->corrupt) {
                        ds->corrupt = 1;
                        ds->gen++;
                    }
                } else if (!ds->corrupt) {
                    ds->corrupt = 1;
                    atomic_store_explicit(&ds->corrupt_latch, 1, memory_order_release);
                    ds->gen++;
                    tilefile_set_bypass_cache(&s.datasets[ret->ds_idx].file, 1);
                    atomic_store_explicit(&ds->purge_ds_id, tilefile_dataset_id(&s.datasets[ret->ds_idx].file),
                                          memory_order_release);
                }
            }
            /* Close the in-place-write race before emitting any immutable response: re-stat right before release. */
            if ((ret->route.kind == ROUTE_TILE || ret->route.kind == ROUTE_HOTSPOTS) && ret->v_match &&
                ret->resp_status < 500 && ret->route.dataset != NULL && ret->ds_idx < s.count) {
                reactor_check_retained_view(&s, ret->view, ret->ds_idx);
                struct ds_state *ds = &s.ds[ret->ds_idx];
                if (server_tile_should_downgrade(ret->v_match, ret->resp_status, ret->dispatch_gen, ds->gen,
                                                 ds->corrupt, ds->mutated)) {
                    /* A ctime-only event or reload happened mid-render: downgrade immutable -> private, no-cache. */
                    ret->v_match = 0;
                    char date[32], conn_hdr[96], st_hdr[ANSWER_HEADERS];
                    format_http_date(date);
                    unsigned max_left = SERVER_KEEPALIVE_MAX - ret->req_count - 1u;
                    format_conn_header(ret->keep_alive, s.idle_timeout, max_left, conn_hdr);
                    answer_headers(&s, ret, ret->worker_dur_ms, 0, st_hdr);
                    const char *tile_ct =
                        ret->route.tile_fmt != 0u ? "application/vnd.gpstiles.counts" : "image/png";
                    size_t hlen = ret->route.kind == ROUTE_TILE
                                      ? format_tile_downgrade_headers(ret->resp_status, tile_ct, date, conn_hdr,
                                                                      s.cors_hdr, st_hdr, ret->resp_tile_points,
                                                                      ret->resp_is_diff, ret->resp_tile_points_a,
                                                                      ret->resp_tile_points_b, ret->resp_tile_size,
                                                                      ret->req_etag, ret->resp_head,
                                                                      sizeof ret->resp_head)
                                      : format_json_downgrade_headers(ret->resp_status, date, conn_hdr, s.cors_hdr,
                                                                      st_hdr, ret->resp_tile_size, ret->req_etag,
                                                                      ret->resp_head, sizeof ret->resp_head);
                    if (hlen == 0u) {
                        reactor_free_resp(&s, ret);
                        ret->resp_status = 500;
                        ret->outcome = OUTCOME_CLOSE_NOW;
                    } else {
                        ret->resp_head_len = hlen;
                    }
                }
            }
            /* Fail closed across ALL tile/count/histogram routes once a dataset latches corrupt or mutated,
             * re-stating right before committing polygon responses so in-flight mutations never return 200/422. */
            if ((ret->route.kind == ROUTE_TILE || route_is_count(ret->route.kind)) && ret->route.dataset != NULL &&
                ret->ds_idx < s.count) {
                if (ret->route.has_poly && ret->resp_status < 500)
                    reactor_check_retained_view(&s, ret->view, ret->ds_idx);
                struct ds_state *ds = &s.ds[ret->ds_idx];
                int view_bad = 0;
                const char *bad_msg = "mutated dataset";
                if (ds->is_manifest) {
                    if (ret->view != NULL && atomic_load_explicit(&ret->view->corrupt_latch, memory_order_acquire)) {
                        view_bad = 1;
                        bad_msg = "corrupt dataset";
                    } else if (ret->view != NULL &&
                               atomic_load_explicit(&ret->view->mutated_latch, memory_order_acquire)) {
                        view_bad = 1;
                        bad_msg = "mutated dataset";
                    } else if (ret->view == ds->view && (ds->corrupt || ds->mutated)) {
                        view_bad = 1;
                        bad_msg = ds->corrupt ? "corrupt dataset" : "mutated dataset";
                    }
                } else if (ds->corrupt || ds->mutated) {
                    view_bad = 1;
                    bad_msg = ds->corrupt ? "corrupt dataset" : "mutated dataset";
                }
                if (view_bad && ret->resp_status < 500) {
                    reactor_free_resp(&s, ret);
                    set_resp_error(ret, &s, 500, bad_msg);
                    ret->etag_verified = 0;
                }
            }
            if (ret->etag_verified && ret->has_pre_etag && ret->ds_idx < s.count) {
                struct ds_state *ds = &s.ds[ret->ds_idx];
                if (!ds->corrupt && !ds->mutated && ret->dispatch_gen == ds->gen)
                    etag_cache_insert(&s, ret->ds_idx, ds->gen, &ret->route, ret->etag_h1, ret->etag_h2);
            }

            if (ret->was_export) {
                /* Export worker already completed all socket writes; record exact wire bytes now. */
                reactor_record_completion(&s, ret, MROUTE_EXPORT, ret->resp_status, ret->resp_bytes, 0);
                running_exports--;
                ret->was_export = 0;
                reactor_promote_export_waiters(&s, &active_conns, &running_exports, &export_wait);
            } else {
                running_api--;
                if (ret->was_count) {
                    running_counts--;
                    ret->was_count = 0;
                }
                reactor_promote_api_waiters(&s, &active_conns, &running_api, &running_counts, &api_wait);
            }
            if (ret->outcome == OUTCOME_WRITE_RESP) {
                reactor_arm_completion(ret, metric_route_of_route(&ret->route), ret->resp_status, 0);
                ret->resp_head_sent = 0;
                ret->resp_body_sent = 0;
                ret->state = CONN_WRITING_RESP;
                ret->deadline = seconds_from_now(6 * s.timeout);
                if (reactor_write_resp_step(&s, ret, &active_conns)) {
                    reactor_drive_conn(&s, ret, &active_conns, &running_api, &running_counts, &api_wait,
                                       &running_exports, &export_wait, &reload_wait);
                }
            } else if (ret->outcome == OUTCOME_LINGER) {
                reactor_start_linger(&s, ret, &active_conns);
            } else {
                reactor_close_conn(&s, ret, &active_conns);
            }
        }

        /* 2. Build pollfd set and compute earliest monotonic deadline across active reactor sockets. */
        nfds_t nfds = 0;
        int poll_ms = -1;
        int has_pipelined = 0;
        pfds[nfds] = (struct pollfd){.fd = s.wake_pipe[0], .events = POLLIN, .revents = 0};
        pmap[nfds++] = -2;
        if (accept_paused) {
            int left = ms_left(&accept_retry_at);
            if (left == 0)
                accept_paused = 0;
            else
                poll_ms = left;
        }
        if (active_conns < SERVER_MAX_CONNECTIONS && !accept_paused) {
            pfds[nfds] = (struct pollfd){.fd = listener, .events = POLLIN, .revents = 0};
            pmap[nfds++] = -1;
        }
        for (size_t i = 0; i < SERVER_MAX_CONNECTIONS; i++) {
            enum conn_state st = conns[i].state;
            if (st == CONN_READING && conns[i].pipelined_pending) {
                has_pipelined = 1;
                poll_ms = 0;
            }
            if (st == CONN_READING || st == CONN_IDLE || st == CONN_RELOAD_WAIT || st == CONN_API_WAIT ||
                st == CONN_WRITING_RESP || st == CONN_EXPORT_WAIT || st == CONN_WRITING_ERR || st == CONN_LINGER) {
                int left = ms_left(&conns[i].deadline);
                if (poll_ms < 0 || left < poll_ms)
                    poll_ms = left;
                if (st == CONN_READING && conns[i].read_closed)
                    continue;
                if (st == CONN_EXPORT_WAIT && conns[i].read_closed)
                    continue;
                if ((st == CONN_API_WAIT || st == CONN_RELOAD_WAIT) &&
                    (conns[i].read_closed || conns[i].used >= SERVER_MAX_REQUEST))
                    continue;
                short ev = (st == CONN_WRITING_RESP || st == CONN_WRITING_ERR) ? POLLOUT : POLLIN;
                pfds[nfds] = (struct pollfd){.fd = conns[i].fd, .events = ev, .revents = 0};
                pmap[nfds++] = (int)i;
            }
        }

        int ready = poll(pfds, nfds, poll_ms);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            nanosleep(&(struct timespec){0, 50000000}, NULL);
            continue;
        }

        /* 3. Process ready fds (listener accepts + reactor socket reads/writes). */
        for (nfds_t k = 0; k < nfds; k++) {
            short rev = pfds[k].revents;
            int idx = pmap[k];
            if (rev == 0)
                continue;
            if (idx == -2)
                continue;
            if (idx == -1) {
                while (active_conns < SERVER_MAX_CONNECTIONS) {
                    int fd = accept(listener, NULL, NULL);
                    if (fd < 0) {
                        if (errno == EINTR || errno == ECONNABORTED)
                            continue;
                        if (errno != EAGAIN && errno != EWOULDBLOCK) {
                            accept_paused = 1;
                            accept_retry_at = ms_from_now(50);
                        }
                        break;
                    }
                    if (set_nonblock_cloexec(fd) != 0) {
                        close(fd);
                        continue;
                    }
                    int nodelay = 1;
                    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof nodelay);
                    size_t slot = SERVER_MAX_CONNECTIONS;
                    for (size_t i = 0; i < SERVER_MAX_CONNECTIONS; i++) {
                        if (conns[i].state == CONN_FREE) {
                            slot = i;
                            break;
                        }
                    }
                    if (slot == SERVER_MAX_CONNECTIONS) {
                        close(fd);
                        break;
                    }
                    struct conn *c = &conns[slot];
                    c->fd = fd;
                    c->state = CONN_READING;
                    c->deadline = seconds_from_now(s.timeout);
                    c->used = 0;
                    c->scan_pos = 0;
                    c->head_len = 0;
                    c->skipped_leading_crlf = 0;
                    c->req_count = 0;
                    c->was_export = 0;
                    c->was_count = 0;
                    c->has_pre_etag = 0;
                    c->pipelined_pending = 0;
                    c->completion_pending = 0;
                    c->linger_dropped = 0;
                    c->read_closed = 0;
                    active_conns++;
                }
                continue;
            }

            struct conn *c = &conns[(size_t)idx];
            if (c->state == CONN_READING || c->state == CONN_IDLE) {
                if (rev & (POLLERR | POLLNVAL)) {
                    reactor_close_conn(&s, c, &active_conns);
                    continue;
                }
                ssize_t got = read(c->fd, c->buf + c->used, SERVER_MAX_REQUEST - c->used);
                if (got < 0) {
                    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                        continue;
                    reactor_close_conn(&s, c, &active_conns);
                    continue;
                }
                if (got == 0) {
                    if (c->state == CONN_READING && c->used > 0) {
                        if (find_head_end_from(c->buf, 0u, c->used) > 0u) {
                            /* Complete pipelined request(s) already buffered before peer SHUT_WR: drain them first. */
                            c->read_closed = 1;
                            reactor_drive_conn(&s, c, &active_conns, &running_api, &running_counts, &api_wait,
                                               &running_exports, &export_wait, &reload_wait);
                        } else {
                            clock_gettime(CLOCK_MONOTONIC, &c->req_start);
                            c->req_meth = classify_method_prefix(c->buf, c->used);
                            c->is_head = (c->req_meth == SERVER_METHOD_HEAD);
                            c->route = error_route(ROUTE_BAD_REQUEST, "request cut short");
                            reactor_start_error(&s, c, 400, "request cut short", !c->is_head, 0, s.timeout,
                                                &active_conns);
                        }
                    } else {
                        reactor_close_conn(&s, c, &active_conns);
                    }
                    continue;
                }
                if (c->state == CONN_IDLE) {
                    c->state = CONN_READING;
                    c->deadline = seconds_from_now(s.timeout);
                }
                c->used += (size_t)got;
                reactor_drive_conn(&s, c, &active_conns, &running_api, &running_counts, &api_wait, &running_exports,
                                   &export_wait, &reload_wait);
            } else if (c->state == CONN_RELOAD_WAIT || c->state == CONN_API_WAIT) {
                /* Discard confirmed client resets while queued; preserve half-close and pipelined bytes. */
                int is_rel = (c->state == CONN_RELOAD_WAIT);
                if ((rev & (POLLERR | POLLNVAL)) || socket_has_error(c->fd)) {
                    if (is_rel)
                        reload_wait_remove(&reload_wait, c);
                    else
                        api_wait_remove(&api_wait, c);
                    reactor_close_conn(&s, c, &active_conns);
                    continue;
                }
                if (c->used < SERVER_MAX_REQUEST) {
                    ssize_t got = read(c->fd, c->buf + c->used, SERVER_MAX_REQUEST - c->used);
                    if (got < 0) {
                        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                            if (is_rel)
                                reload_wait_remove(&reload_wait, c);
                            else
                                api_wait_remove(&api_wait, c);
                            reactor_close_conn(&s, c, &active_conns);
                        }
                    } else if (got == 0) {
                        c->read_closed = 1;
                    } else {
                        c->used += (size_t)got;
                    }
                }
            } else if (c->state == CONN_WRITING_RESP) {
                if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
                    reactor_close_conn(&s, c, &active_conns);
                    continue;
                }
                if (reactor_write_resp_step(&s, c, &active_conns)) {
                    reactor_drive_conn(&s, c, &active_conns, &running_api, &running_counts, &api_wait,
                                       &running_exports, &export_wait, &reload_wait);
                }
            } else if (c->state == CONN_EXPORT_WAIT) {
                /* Poll waiting export sockets for confirmed client reset so dead waiters free slots immediately.
                 * Preserve clean half-close (SHUT_WR, read == 0) per RFC 9112 §9.6; stop polling its read side. */
                if ((rev & (POLLERR | POLLNVAL)) || socket_has_error(c->fd)) {
                    export_wait_remove(&export_wait, c);
                    reactor_close_conn(&s, c, &active_conns);
                    continue;
                }
                unsigned char discard[256];
                ssize_t dr = read(c->fd, discard, sizeof discard);
                if (dr < 0) {
                    if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                        export_wait_remove(&export_wait, c);
                        reactor_close_conn(&s, c, &active_conns);
                    }
                } else if (dr == 0) {
                    c->read_closed = 1;
                } else {
                    c->linger_dropped += (size_t)dr;
                    if (c->linger_dropped >= 65536u) {
                        export_wait_remove(&export_wait, c);
                        reactor_close_conn(&s, c, &active_conns);
                    }
                }
            } else if (c->state == CONN_WRITING_ERR) {
                if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
                    reactor_close_conn(&s, c, &active_conns);
                    continue;
                }
                ssize_t sent = write(c->fd, c->err_buf + c->err_sent, c->err_len - c->err_sent);
                if (sent < 0) {
                    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                        continue;
                    reactor_close_conn(&s, c, &active_conns);
                    continue;
                }
                if (sent == 0) {
                    reactor_close_conn(&s, c, &active_conns);
                    continue;
                }
                c->err_sent += (size_t)sent;
                if (c->err_sent >= c->err_len) {
                    reactor_flush_completion(&s, c, (uint64_t)c->err_sent);
                    if (c->linger_after_err)
                        reactor_start_linger(&s, c, &active_conns);
                    else
                        reactor_close_conn(&s, c, &active_conns);
                }
            } else if (c->state == CONN_LINGER) {
                if (rev & (POLLERR | POLLNVAL)) {
                    reactor_close_conn(&s, c, &active_conns);
                    continue;
                }
                ssize_t got = read(c->fd, c->buf, SERVER_MAX_REQUEST);
                if (got < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                    continue;
                if (got <= 0) {
                    reactor_close_conn(&s, c, &active_conns);
                    continue;
                }
                c->linger_dropped += (size_t)got;
                if (c->linger_dropped >= 65536u)
                    reactor_close_conn(&s, c, &active_conns);
            }
        }

        /* 3b. Fairly resume any connections that yielded after 8 pipelined inline responses. */
        if (has_pipelined) {
            for (size_t i = 0; i < SERVER_MAX_CONNECTIONS; i++) {
                if (conns[i].state == CONN_READING && conns[i].pipelined_pending) {
                    reactor_drive_conn(&s, &conns[i], &active_conns, &running_api, &running_counts, &api_wait,
                                       &running_exports, &export_wait, &reload_wait);
                }
            }
        }

        /* 4. Expire deadlines across reactor-owned sockets. */
        for (size_t i = 0; i < SERVER_MAX_CONNECTIONS; i++) {
            struct conn *c = &conns[i];
            if (c->state == CONN_READING && ms_left(&c->deadline) == 0) {
                if (c->used > 0) {
                    clock_gettime(CLOCK_MONOTONIC, &c->req_start);
                    c->req_meth = classify_method_prefix(c->buf, c->used);
                    c->is_head = (c->req_meth == SERVER_METHOD_HEAD);
                    c->route = error_route(ROUTE_BAD_REQUEST, "request not received in time");
                    reactor_start_error(&s, c, 408, "request not received in time", !c->is_head, 1, s.timeout,
                                        &active_conns);
                } else {
                    reactor_close_conn(&s, c, &active_conns);
                }
            } else if (c->state == CONN_RELOAD_WAIT && ms_left(&c->deadline) == 0) {
                reload_wait_remove(&reload_wait, c);
                reactor_start_error(&s, c, 503, "server busy", !c->is_head, 1, s.timeout, &active_conns);
            } else if (c->state == CONN_API_WAIT && ms_left(&c->deadline) == 0) {
                api_wait_remove(&api_wait, c);
                reactor_start_error(&s, c, 503, "server busy", !c->is_head, 1, s.timeout, &active_conns);
            } else if (c->state == CONN_EXPORT_WAIT && ms_left(&c->deadline) == 0) {
                export_wait_remove(&export_wait, c);
                reactor_start_error(&s, c, 503, "too many concurrent exports", !c->is_head, 1, s.timeout, &active_conns);
            } else if ((c->state == CONN_IDLE || c->state == CONN_WRITING_RESP || c->state == CONN_WRITING_ERR ||
                        c->state == CONN_LINGER) &&
                       ms_left(&c->deadline) == 0) {
                reactor_close_conn(&s, c, &active_conns);
            }
        }
    }
}
