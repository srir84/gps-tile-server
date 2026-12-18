/* server.c: the web server declared in server.h (DESIGN §7, §9.2). */
#define _POSIX_C_SOURCE 200809L /* sockets, pthreads, strncasecmp, gmtime_r with -std=c11 */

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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include "geo.h"
#include "render.h"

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

enum { QUERY_TWICE = -1, QUERY_TOO_LONG = -2, QUERY_BAD_ESCAPE = -3 };
static int query_value(const char *query, const char *name, char *out, size_t size)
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
        for (const char *v = p + name_length + 1; v < p + length; v++) {
            int c = (unsigned char)*v;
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
                return QUERY_TOO_LONG;
            out[n++] = (char)c;
        }
        out[n] = '\0';
    }
    return found;
}

static int known_parameters(const char *query, const char *const *allowed)
{
    for (const char *p = query; p != NULL && *p != '\0'; p = strchr(p, '&'), p = p != NULL ? p + 1 : NULL) {
        size_t seg_len = strcspn(p, "&");
        size_t length = strcspn(p, "=&");
        if (seg_len == 0 || length == 0 || length >= seg_len || p[length] != '=')
            return 0;
        int known = 0;
        for (const char *const *a = allowed; *a != NULL; a++)
            known |= strlen(*a) == length && memcmp(*a, p, length) == 0;
        if (!known)
            return 0;
    }
    return 1;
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

static int parse_time_query(const char *query, const struct dataset *d, int *has_time, int64_t *t0_out,
                            int64_t *t1_out, const char **why)
{
    *has_time = 0;
    int bare0 = 0, bare1 = 0;
    int m0 = query_mentions_name(query, "t0", &bare0);
    int m1 = query_mentions_name(query, "t1", &bare1);
    if (m0 == 0 && m1 == 0)
        return 0;
    if (m0 > 1 || m1 > 1) {
        *why = "t0 or t1 is given more than once";
        return -1;
    }
    if (m0 == 0 || m1 == 0) {
        *why = "t0 and t1 must both be set";
        return -1;
    }
    if (bare0 || bare1) {
        *why = "t0 and t1 must be whole signed integers";
        return -1;
    }
    char s0[32], s1[32];
    int f0 = query_value(query, "t0", s0, sizeof s0);
    int f1 = query_value(query, "t1", s1, sizeof s1);
    if (f0 <= 0 || f1 <= 0) {
        *why = f0 == QUERY_BAD_ESCAPE || f1 == QUERY_BAD_ESCAPE ? "t0 or t1 has a bad %-escape"
                                                                : "t0 and t1 must be whole signed integers";
        return -1;
    }
    int64_t t0 = 0, t1 = 0;
    if (parse_i64(s0, &t0) != 0 || parse_i64(s1, &t1) != 0) {
        *why = "t0 and t1 must be whole signed integers";
        return -1;
    }
    if (t0 > t1) {
        *why = "t0 must be <= t1";
        return -1;
    }
    if (!tilefile_has_time(&d->file)) {
        *why = "dataset has no time index";
        return -1;
    }
    *has_time = 1;
    *t0_out = t0;
    *t1_out = t1;
    return 0;
}

static struct route box_route(enum route_kind kind, const struct dataset *d, const char *query)
{
    static const char *const count_names[] = {"bbox", "t0", "t1", NULL};
    static const char *const export_names[] = {"bbox", "limit", "t0", "t1", NULL};
    if (!known_parameters(query, kind == ROUTE_COUNT ? count_names : export_names))
        return error_route(ROUTE_BAD_REQUEST,
                           kind == ROUTE_COUNT ? "unknown parameter: count takes bbox and optional t0, t1"
                                               : "unknown parameter: export takes bbox, optional limit, t0, t1");
    char text[128];
    const char *why = "bbox=west,south,east,north is required";
    struct route r = {.kind = kind, .dataset = d, .limit = SERVER_MAX_EXPORT};
    int found = query_value(query, "bbox", text, sizeof text);
    if (found < 0)
        return error_route(ROUTE_BAD_REQUEST, found == QUERY_TWICE      ? "bbox is given more than once"
                                              : found == QUERY_TOO_LONG ? "bbox is too long (127 characters at most)"
                                                                        : "bbox has a bad %-escape");
    if (found == 0 || area_parse_bbox(text, &r.box, &why) != 0)
        return error_route(ROUTE_BAD_REQUEST, why);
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
    return r;
}

struct route server_route(const char *method, const char *target, const struct dataset *datasets, size_t count)
{
    if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0)
        return error_route(ROUTE_BAD_METHOD, "only GET and HEAD are supported");
    size_t length = strcspn(target, "?");
    const char *end = target + length, *query = target[length] == '?' ? target + length + 1 : "";
    static const char api[] = "/api/datasets", tiles[] = "/tiles/";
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
        enum route_kind kind = rest == 0                                              ? ROUTE_DATASET
                               : rest == 6 && memcmp(id_end, "/count", 6) == 0        ? ROUTE_COUNT
                               : rest == 11 && memcmp(id_end, "/export.csv", 11) == 0 ? ROUTE_EXPORT
                                                                                      : ROUTE_NOT_FOUND;
        if (kind == ROUTE_NOT_FOUND)
            return error_route(ROUTE_NOT_FOUND, "not found");
        const struct dataset *d = find_dataset(id, (size_t)(id_end - id), datasets, count);
        if (d == NULL)
            return error_route(ROUTE_NOT_FOUND, "unknown dataset");
        return kind == ROUTE_DATASET ? (struct route){.kind = ROUTE_DATASET, .dataset = d} : box_route(kind, d, query);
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
        if (end - part[3] < 4 || memcmp(end - 4, ".png", 4) != 0)
            return error_route(ROUTE_NOT_FOUND, "not found");
        const struct dataset *d = find_dataset(part[0], (size_t)(part[1] - 1 - part[0]), datasets, count);
        if (d == NULL)
            return error_route(ROUTE_NOT_FOUND, "unknown dataset");
        uint32_t zoom, x, y;
        if (parse_number(part[1], part[2] - 1, &zoom) != 0 || parse_number(part[2], part[3] - 1, &x) != 0 ||
            parse_number(part[3], end - 4, &y) != 0)
            return error_route(ROUTE_BAD_REQUEST, "bad tile address: zoom, x and y must be whole numbers");
        if (zoom > GEO_MAX_ZOOM || x >> zoom != 0 || y >> zoom != 0)
            return error_route(ROUTE_NOT_FOUND, "no such tile");
        struct route r = {.kind = ROUTE_TILE, .dataset = d, .zoom = zoom, .x = x, .y = y};
        const char *why = NULL;
        if (parse_time_query(query, d, &r.has_time, &r.t0, &r.t1, &why) != 0)
            return error_route(ROUTE_BAD_REQUEST, why);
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
};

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

static int wait_for(int fd, short events, const struct timespec *deadline)
{
    for (;;) {
        struct pollfd p = {fd, events, 0};
        int ready = poll(&p, 1, ms_left(deadline));
        if (ready < 0 && errno == EINTR)
            continue;
        return ready < 0 ? -1 : ready > 0;
    }
}

static int send_all(struct client *c, const void *data, size_t size)
{
    const char *p = data;
    while (size > 0) {
        if (wait_for(c->fd, POLLOUT, &c->write_deadline) != 1)
            return -1;
        ssize_t sent = write(c->fd, p, size);
        if (sent < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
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
    } reasons[] = {{400, "Bad Request"},
                   {403, "Forbidden"},
                   {404, "Not Found"},
                   {405, "Method Not Allowed"},
                   {408, "Request Timeout"},
                   {414, "URI Too Long"},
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
                                    int keep_alive, int idle_timeout, unsigned max_left)
{
    if (status != 404)
        keep_alive = 0;
    char date[32], conn_hdr[96], body[160];
    format_http_date(date);
    format_conn_header(keep_alive, idle_timeout, max_left, conn_hdr);
    int bn = snprintf(body, sizeof body, "%d %s\n", status, message);
    size_t blen = bn < 0 ? 0 : (size_t)bn < sizeof body ? (size_t)bn : sizeof body - 1;
    const char *extra = status == 405   ? "Allow: GET, HEAD\r\nCache-Control: no-store\r\n"
                        : status == 503 ? "Retry-After: 1\r\nCache-Control: no-store\r\n"
                                        : "Cache-Control: no-store\r\n";
    int hn = snprintf(out, cap,
                      "HTTP/1.1 %d %s\r\nDate: %s\r\nContent-Type: text/plain; charset=utf-8\r\n"
                      "Content-Length: %zu\r\nX-Content-Type-Options: nosniff\r\n%s%s\r\n",
                      status, status_reason(status), date, blen, conn_hdr, extra);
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

struct text {
    char *data;
    size_t length, capacity;
    int failed;
};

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

static void add_dataset(struct text *t, const struct dataset *d)
{
    const struct build_header *h = &d->file.header;
    add(t, "{\"id\":\"%s\",\"points\":%" PRIu64 ",", d->id, h->count);
    add_box(t, "bounds", h->count, h->min_x, h->min_y, h->max_x, h->max_y);
    add(t, ",");
    add_box(t, "view", h->count, h->view_min_x, h->view_min_y, h->view_max_x, h->view_max_y);
    add(t, ",\"max_zoom\":%d,\"max_pixel\":[", GEO_MAX_ZOOM);
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++)
        add(t, "%" PRIu64 "%s", h->max_pixel_count[z], z < GEO_MAX_ZOOM ? "," : "]");
    add(t, ",\"format\":%d", d->file.format == TILEFILE_FORMAT_V2 ? 2 : 1);
    int64_t tmin = 0, tmax = 0;
    uint32_t tstep = 0, tbits = 0;
    if (tilefile_time_info(&d->file, &tmin, &tmax, &tstep, &tbits) == 0) {
        add(t, ",\"time\":{\"min\":%" PRId64 ",\"max\":%" PRId64 ",\"step\":%" PRIu32 ",\"bits\":%" PRIu32 "}",
            tmin, tmax, tstep, tbits);
    }
    add(t, "}");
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

/* ---- Streaming CSV export (runs exclusively on the isolated export worker pool) ---- */

struct csv {
    struct client *client;
    const struct area_box *box;
    int chunked;
    int failed;
    size_t used;
    char data[65536];
};

static int flush_csv(struct csv *c)
{
    char size[24];
    int n = snprintf(size, sizeof size, "%zx\r\n", c->used);
    if (c->used > 0 && ((c->chunked && send_all(c->client, size, (size_t)n) != 0) ||
                        send_all(c->client, c->data, c->used) != 0 || (c->chunked && send_all(c->client, "\r\n", 2) != 0)))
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

static int export_send_error(struct client *client, int status, const char *message)
{
    char buf[512];
    size_t n = format_error_response(buf, sizeof buf, status, message, client->body, 0, 0, 0);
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
    case ROUTE_TILE:
        return "tile";
    case ROUTE_COUNT:
        return "count";
    case ROUTE_EXPORT:
        return "export";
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

/* Bounded non-blocking stderr log queue (64 * 640 B = 40 KiB) drained by a dedicated logger thread so
 * neither the reactor nor API/export workers can ever block on a stalled stderr pipe. */
#define LOG_QUEUE_CAP 64u
#define LOG_LINE_MAX 640u

struct log_queue {
    pthread_mutex_t lock;
    pthread_cond_t not_empty;
    char lines[LOG_QUEUE_CAP][LOG_LINE_MAX];
    size_t lens[LOG_QUEUE_CAP];
    size_t head, tail, count;
    uint64_t dropped;
    int stop;
    int mutex_ready;
    int cond_ready;
};

static int log_queue_init(struct log_queue *q)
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
    for (;;) {
        pthread_mutex_lock(&q->lock);
        while (q->count == 0u && !q->stop)
            pthread_cond_wait(&q->not_empty, &q->lock);
        if (q->count == 0u && q->stop) {
            pthread_mutex_unlock(&q->lock);
            break;
        }
        size_t len = q->lens[q->head];
        memcpy(line, q->lines[q->head], len);
        q->head = (q->head + 1u) % LOG_QUEUE_CAP;
        q->count--;
        pthread_mutex_unlock(&q->lock);
        write_stderr_all(q, line, len);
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
 * When the bounded queue is full (e.g. stalled stderr pipe), drops are counted and reported on the next accepted line. */
static void log_http_event(struct log_queue *q, int status, const struct route *r, const char *reason,
                           const char *detail)
{
    if (q == NULL || !q->mutex_ready)
        return;

    pthread_mutex_lock(&q->lock);
    if (q->count >= LOG_QUEUE_CAP) {
        q->dropped++;
        pthread_mutex_unlock(&q->lock);
        return;
    }
    uint64_t dropped = q->dropped;
    q->dropped = 0u;

    const char *rk = r != NULL ? route_kind_name(r->kind) : "other";
    const char *ds = (r != NULL && r->dataset != NULL) ? r->dataset->id : "-";
    char ts[24], clean_reason[96], clean_detail[192], suffix[40];
    format_iso_utc(ts);
    log_sanitize(clean_reason, sizeof clean_reason, reason != NULL ? reason : "error");
    log_sanitize(clean_detail, sizeof clean_detail, detail);
    suffix[0] = '\0';
    if (dropped > 0u)
        snprintf(suffix, sizeof suffix, " dropped=%" PRIu64, dropped);

    char *dst = q->lines[q->tail];
    int n = 0;
    if (r != NULL && r->kind == ROUTE_TILE && clean_detail[0] != '\0') {
        n = snprintf(dst, LOG_LINE_MAX,
                     "gpstiles serve: ts=%s status=%d route=%s dataset=%s z=%u x=%" PRIu32 " y=%" PRIu32
                     " reason=\"%s\" detail=\"%s\"%s\n",
                     ts, status, rk, ds, r->zoom, r->x, r->y, clean_reason, clean_detail, suffix);
    } else if (r != NULL && r->kind == ROUTE_TILE) {
        n = snprintf(dst, LOG_LINE_MAX,
                     "gpstiles serve: ts=%s status=%d route=%s dataset=%s z=%u x=%" PRIu32 " y=%" PRIu32
                     " reason=\"%s\"%s\n",
                     ts, status, rk, ds, r->zoom, r->x, r->y, clean_reason, suffix);
    } else if (clean_detail[0] != '\0') {
        n = snprintf(dst, LOG_LINE_MAX,
                     "gpstiles serve: ts=%s status=%d route=%s dataset=%s reason=\"%s\" detail=\"%s\"%s\n",
                     ts, status, rk, ds, clean_reason, clean_detail, suffix);
    } else {
        n = snprintf(dst, LOG_LINE_MAX, "gpstiles serve: ts=%s status=%d route=%s dataset=%s reason=\"%s\"%s\n",
                     ts, status, rk, ds, clean_reason, suffix);
    }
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

static int export_csv(struct log_queue *log_q, struct client *client, const struct route *r, const char *headers,
                      size_t headers_len, int timeout)
{
    tilefile_clear_error();
    struct csv *c = malloc(sizeof *c);
    if (c == NULL) {
        log_http_event(log_q, 500, r, "out of memory", "export buffer allocation failed");
        (void)export_send_error(client, 500, "out of memory");
        return -1;
    }
    uint64_t total = 0;
    int area_rc = r->has_time ? area_count_checked_time(&r->dataset->file, &r->box, r->t0, r->t1, &total, NULL)
                              : area_count_checked(&r->dataset->file, &r->box, &total, NULL);
    if (area_rc != AREA_OK) {
        const char *reason = area_rc == AREA_NO_MEMORY  ? "out of memory"
                           : area_rc == AREA_IO_ERROR ? "read error"
                                                      : "corrupt dataset";
        log_http_event(log_q, 500, r, reason, tilefile_last_error());
        free(c);
        (void)export_send_error(client, 500, reason);
        return -1;
    }
    char date[32];
    format_http_date(date);
    /* RFC 9110 §13.1.2: If-None-Match: * matches any existing representation even without an ETag. */
    if (headers_match_etag(headers, headers_len, NULL)) {
        free(c);
        char head304[256];
        int m = snprintf(head304, sizeof head304,
                         "HTTP/1.1 304 Not Modified\r\nDate: %s\r\nCache-Control: no-store\r\n"
                         "X-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n",
                         date);
        return m > 0 && (size_t)m < sizeof head304 && send_all(client, head304, (size_t)m) == 0 ? 0 : -1;
    }
    uint64_t rows = total < r->limit ? total : r->limit;
    client->idle = 3 * timeout;
    client->write_deadline = seconds_from_now(client->idle);
    char head[512];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 200 OK\r\nDate: %s\r\nContent-Type: text/csv; charset=utf-8\r\n"
                     "Content-Disposition: attachment; filename=\"%s-export.csv\"\r\n"
                     "Cache-Control: no-store\r\n"
                     "X-Total-Points: %" PRIu64 "\r\nX-Rows: %" PRIu64 "\r\n%s"
                     "X-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n",
                     date, r->dataset->id, total, rows, client->http11 ? "Transfer-Encoding: chunked\r\n" : "");
    *c = (struct csv){.client = client, .box = &r->box, .chunked = client->http11};
    int ok = 0;
    if (n > 0 && (size_t)n < sizeof head && send_all(client, head, (size_t)n) == 0) {
        ok = 1;
        if (client->body) {
            memcpy(c->data, "lon,lat\n", 8);
            c->used = 8;
            enum area_points_status st =
                r->has_time ? area_points_checked_time(&r->dataset->file, &r->box, r->t0, r->t1, rows, add_row, c, NULL)
                            : area_points_checked(&r->dataset->file, &r->box, rows, add_row, c, NULL);
            if (st < 0) {
                log_http_event(log_q, 200, r, "stream_aborted", tilefile_last_error());
                ok = 0;
            } else if (flush_csv(c) != 0 || (c->chunked && send_all(client, "0\r\n\r\n", 5) != 0)) {
                ok = 0;
            }
        }
    }
    free(c);
    return ok ? 0 : -1;
}

/* ---- Request head parsing (RFC 9112, smuggling-safe, pipelining-safe) ---- */

static int safe_host(const char *value, size_t length)
{
    char name[64];
    if (length == 0 || length >= sizeof name)
        return 0;
    memcpy(name, value, length);
    name[length] = '\0';
    char *port = name[0] == '[' ? strchr(name, ']') : strchr(name, ':');
    if (port != NULL && name[0] == '[')
        port++;
    if (port != NULL && *port != '\0') {
        if (*port != ':' || port[1] == '\0' || strspn(port + 1, "0123456789") != strlen(port + 1) || strlen(port + 1) > 5)
            return 0;
        *port = '\0';
    }
    struct in_addr address;
    return strcasecmp(name, "localhost") == 0 || strcmp(name, "[::1]") == 0 || inet_pton(AF_INET, name, &address) == 1;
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

struct conn {
    int fd;
    enum conn_state state;
    struct timespec deadline;

    char buf[SERVER_MAX_REQUEST + 1];
    size_t used;
    size_t scan_pos; /* incremental NUL / CRLFCRLF scan cursor (linear-time O(N)) */
    size_t head_len;
    int skipped_leading_crlf;

    /* Request context captured by reactor before dispatch to worker. */
    struct route route;
    size_t headers_off;
    size_t headers_len;
    int http11;
    int is_head;
    int keep_alive;
    unsigned req_count;
    int was_export;
    enum worker_outcome outcome;

    /* API worker response payload written non-blockingly by reactor in CONN_WRITING_RESP. */
    char resp_head[1024];
    size_t resp_head_len;
    size_t resp_head_sent;
    const unsigned char *resp_body;
    unsigned char *resp_owned_body; /* heap buffer owned by conn; freed by reactor on finish/close */
    size_t resp_body_len;
    size_t resp_body_sent;
    int resp_keep_alive;

    /* Reactor-only non-blocking error / linger / wait state. */
    char err_buf[512];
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

struct server_ctx {
    const struct dataset *datasets;
    size_t count;
    int timeout;
    int idle_timeout;
    char (*www_etags)[SERVER_ETAG_SIZE];
    struct conn_queue api_q;
    struct conn_queue export_q;
    struct conn_queue ret_q;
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
                                     s->idle_timeout, max_left);
    c->resp_head_len = n;
    c->resp_body = NULL;
    c->resp_owned_body = NULL;
    c->resp_body_len = 0;
    c->resp_keep_alive = keep;
    c->outcome = n > 0 ? OUTCOME_WRITE_RESP : OUTCOME_CLOSE_NOW;
}

static void set_resp_304(struct conn *c, const struct server_ctx *s, const char *etag, const char *cache_control,
                         const char *extra)
{
    char date[32], conn_hdr[96];
    format_http_date(date);
    unsigned max_left = SERVER_KEEPALIVE_MAX - c->req_count - 1u;
    format_conn_header(c->keep_alive, s->idle_timeout, max_left, conn_hdr);
    int n = snprintf(c->resp_head, sizeof c->resp_head,
                     "HTTP/1.1 304 Not Modified\r\nDate: %s\r\nETag: %s\r\nCache-Control: %s\r\n"
                     "X-Content-Type-Options: nosniff\r\n%s%s\r\n",
                     date, etag, cache_control, conn_hdr, extra);
    c->resp_head_len = (n > 0 && (size_t)n < sizeof c->resp_head) ? (size_t)n : 0;
    c->resp_body = NULL;
    c->resp_owned_body = NULL;
    c->resp_body_len = 0;
    c->resp_keep_alive = c->keep_alive;
    c->outcome = c->resp_head_len > 0 ? OUTCOME_WRITE_RESP : OUTCOME_CLOSE_NOW;
}

/* Takes ownership of `owned_body` (if non-NULL) and prepares a 200 response for the reactor to write. */
static void set_resp_200(struct conn *c, const struct server_ctx *s, const char *type, const char *extra,
                         const unsigned char *body, unsigned char *owned_body, size_t size)
{
    char date[32], conn_hdr[96];
    format_http_date(date);
    unsigned max_left = SERVER_KEEPALIVE_MAX - c->req_count - 1u;
    format_conn_header(c->keep_alive, s->idle_timeout, max_left, conn_hdr);
    int n = snprintf(c->resp_head, sizeof c->resp_head,
                     "HTTP/1.1 200 OK\r\nDate: %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "X-Content-Type-Options: nosniff\r\n%s%s\r\n",
                     date, type, size, conn_hdr, extra);
    if (n <= 0 || (size_t)n >= sizeof c->resp_head) {
        free(owned_body);
        c->resp_head_len = 0;
        c->resp_body = NULL;
        c->resp_owned_body = NULL;
        c->resp_body_len = 0;
        c->outcome = OUTCOME_CLOSE_NOW;
        return;
    }
    c->resp_head_len = (size_t)n;
    if (c->is_head || size == 0) {
        free(owned_body);
        c->resp_body = NULL;
        c->resp_owned_body = NULL;
        c->resp_body_len = 0;
    } else {
        c->resp_body = body;
        c->resp_owned_body = owned_body;
        c->resp_body_len = size;
    }
    c->resp_keep_alive = c->keep_alive;
    c->outcome = OUTCOME_WRITE_RESP;
}

static void set_resp_json(struct conn *c, struct server_ctx *s, struct text *t, const char *hdrs, size_t hlen)
{
    if (t->failed) {
        free(t->data);
        set_resp_error(c, s, 500, "out of memory");
        return;
    }
    char etag[SERVER_ETAG_SIZE];
    server_etag_compute(t->data, t->length, 0, 0, etag);
    if (headers_match_etag(hdrs, hlen, etag)) {
        free(t->data);
        set_resp_304(c, s, etag, "private, no-cache", "");
        return;
    }
    char extra[128];
    snprintf(extra, sizeof extra, "ETag: %s\r\nCache-Control: private, no-cache\r\n", etag);
    set_resp_200(c, s, "application/json", extra, (const unsigned char *)t->data, (unsigned char *)t->data, t->length);
}

/* Executes one non-export request purely in memory on an API worker thread. Never touches c->fd. */
static void run_api_request(struct server_ctx *s, struct conn *c)
{
    tilefile_clear_error();
    const char *hdrs = c->buf + c->headers_off;
    size_t hlen = c->headers_len;
    const struct route *r = &c->route;

    switch (r->kind) {
    case ROUTE_FILE: {
        static const char csp[] =
            "Content-Security-Policy: default-src 'none'; script-src 'self'; style-src 'self'; "
            "img-src 'self' data: blob: https://tile.openstreetmap.org; connect-src 'self'; base-uri 'none'; "
            "form-action 'none'; frame-ancestors 'none'\r\n";
        size_t idx = (size_t)(r->file - www_files);
        const char *etag = s->www_etags[idx];
        if (headers_match_etag(hdrs, hlen, etag)) {
            set_resp_304(c, s, etag, "private, no-cache", csp);
        } else {
            char extra[512];
            snprintf(extra, sizeof extra, "ETag: %s\r\nCache-Control: private, no-cache\r\n%s", etag, csp);
            set_resp_200(c, s, r->file->type, extra, r->file->data, NULL, r->file->size);
        }
        return;
    }
    case ROUTE_DATASETS: {
        struct text t = {NULL, 0, 0, 0};
        add(&t, "{\"datasets\":[");
        for (size_t i = 0; i < s->count; i++) {
            add(&t, i > 0 ? "," : "");
            add_dataset(&t, &s->datasets[i]);
        }
        add(&t, "]}\n");
        set_resp_json(c, s, &t, hdrs, hlen);
        return;
    }
    case ROUTE_DATASET: {
        struct text t = {NULL, 0, 0, 0};
        add_dataset(&t, r->dataset);
        add(&t, "\n");
        set_resp_json(c, s, &t, hdrs, hlen);
        return;
    }
    case ROUTE_TILE: {
        unsigned char *png = NULL;
        size_t size = 0;
        uint64_t points = 0;
        int rrc = r->has_time ? render_tile_time(&r->dataset->file, r->zoom, r->x, r->y, r->t0, r->t1, &png, &size, &points)
                              : render_tile(&r->dataset->file, r->zoom, r->x, r->y, &png, &size, &points);
        if (rrc != RENDER_OK) {
            set_resp_error(c, s, rrc == RENDER_BAD_TILE ? 404 : 500,
                           rrc == RENDER_BAD_TILE    ? "no such tile"
                           : rrc == RENDER_NO_MEMORY ? "out of memory"
                           : rrc == RENDER_IO_ERROR  ? "read error"
                                                     : "corrupt dataset");
            return;
        }
        char etag[SERVER_ETAG_SIZE];
        server_etag_compute(png, size, 1, points, etag);
        if (headers_match_etag(hdrs, hlen, etag)) {
            free(png);
            set_resp_304(c, s, etag, "private, no-cache", "");
            return;
        }
        char extra[160];
        snprintf(extra, sizeof extra, "X-Points: %" PRIu64 "\r\nETag: %s\r\nCache-Control: private, no-cache\r\n",
                 points, etag);
        set_resp_200(c, s, "image/png", extra, png, png, size);
        return;
    }
    case ROUTE_COUNT: {
        uint64_t found = 0;
        int arc = r->has_time ? area_count_checked_time(&r->dataset->file, &r->box, r->t0, r->t1, &found, NULL)
                              : area_count_checked(&r->dataset->file, &r->box, &found, NULL);
        if (arc != AREA_OK) {
            set_resp_error(c, s, 500,
                           arc == AREA_NO_MEMORY  ? "out of memory"
                           : arc == AREA_IO_ERROR ? "read error"
                                                  : "corrupt dataset");
            return;
        }
        struct text t = {NULL, 0, 0, 0};
        add(&t, "{\"id\":\"%s\",\"count\":%" PRIu64 "}\n", r->dataset->id, found);
        set_resp_json(c, s, &t, hdrs, hlen);
        return;
    }
    case ROUTE_BAD_REQUEST:
        set_resp_error(c, s, 400, r->message);
        return;
    case ROUTE_BAD_METHOD:
        set_resp_error(c, s, 405, r->message);
        return;
    case ROUTE_NOT_FOUND:
        set_resp_error(c, s, 404, r->message);
        return;
    case ROUTE_EXPORT:
        set_resp_error(c, s, 500, "internal dispatch error");
        return;
    }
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
        struct client cl = {
            .fd = c->fd,
            .body = !c->is_head,
            .http11 = c->http11,
            .idle = 0,
            .write_deadline = seconds_from_now(6 * s->timeout),
        };
        int rc = export_csv(&s->log_q, &cl, &c->route, c->buf + c->headers_off, c->headers_len, s->timeout);
        c->outcome = rc == 0 ? OUTCOME_LINGER : OUTCOME_CLOSE_NOW;
        (void)queue_push(&s->ret_q, c, 0);
        wake_reactor(s);
    }
    return NULL;
}

/* ---- Reactor helpers (called exclusively from server_run's main thread) ---- */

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

static int socket_has_error(int fd)
{
    int err = 0;
    socklen_t len = sizeof err;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0)
        return 1;
    return err != 0;
}

struct api_wait_list {
    struct conn *items[SERVER_MAX_CONNECTIONS];
    size_t count;
};

static int api_wait_add(struct api_wait_list *wl, struct conn *c)
{
    if (wl->count >= SERVER_MAX_CONNECTIONS)
        return -1;
    wl->items[wl->count++] = c;
    return 0;
}

static void api_wait_remove(struct api_wait_list *wl, struct conn *c)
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

static struct conn *api_wait_pop_front(struct api_wait_list *wl)
{
    if (wl->count == 0)
        return NULL;
    struct conn *c = wl->items[0];
    for (size_t j = 1; j < wl->count; j++)
        wl->items[j - 1] = wl->items[j];
    wl->count--;
    return c;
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

static void reactor_free_resp(struct conn *c)
{
    free(c->resp_owned_body);
    c->resp_owned_body = NULL;
    c->resp_body = NULL;
    c->resp_head_len = 0;
    c->resp_head_sent = 0;
    c->resp_body_len = 0;
    c->resp_body_sent = 0;
}

static void reactor_close_conn(struct conn *c, size_t *active_conns)
{
    reactor_free_resp(c);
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
    c->linger_dropped = 0;
    c->read_closed = 0;
    (*active_conns)--;
}

static void reactor_start_linger(struct conn *c, size_t *active_conns)
{
    reactor_free_resp(c);
    if (shutdown(c->fd, SHUT_WR) != 0) {
        reactor_close_conn(c, active_conns);
        return;
    }
    c->state = CONN_LINGER;
    c->linger_dropped = 0;
    c->deadline = seconds_from_now(1);
}

static void reactor_start_error(struct server_ctx *s, struct conn *c, int status, const char *message, int send_body,
                                int linger, int timeout, size_t *active_conns)
{
    if (status >= 500)
        log_http_event(&s->log_q, status, &c->route, message, NULL);
    reactor_free_resp(c);
    c->err_len = format_error_response(c->err_buf, sizeof c->err_buf, status, message, send_body, 0, 0, 0);
    c->err_sent = 0;
    c->linger_after_err = linger;
    if (c->err_len == 0) {
        reactor_close_conn(c, active_conns);
        return;
    }
    c->state = CONN_WRITING_ERR;
    c->deadline = seconds_from_now(timeout < 2 ? timeout : 2);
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

/* Inspects newly arrived bytes in CONN_READING in O(new bytes) time. Dispatches complete requests to the
 * API pool (or reactor-polled CONN_API_WAIT), the Export pool (or CONN_EXPORT_WAIT), or CONN_WRITING_ERR. */
static void reactor_try_dispatch(struct server_ctx *s, struct conn *c, size_t *active_conns, size_t *running_api,
                                 struct api_wait_list *api_wait, size_t *running_exports,
                                 struct export_wait_list *export_wait)
{
    /* RFC 9112 §2.2: ignore at most one leading CRLF before the request line, even if split across reads. */
    if (!c->skipped_leading_crlf && c->used >= 2) {
        c->skipped_leading_crlf = 1;
        if (c->buf[0] == '\r' && c->buf[1] == '\n') {
            c->used -= 2;
            if (c->used > 0)
                memmove(c->buf, c->buf + 2, c->used);
            c->scan_pos = c->scan_pos >= 2 ? c->scan_pos - 2 : 0;
        }
    }

    size_t search_from = c->scan_pos >= 3 ? c->scan_pos - 3 : 0;
    size_t hlen = find_head_end_from(c->buf, search_from, c->used);
    if (hlen == 0) {
        if (c->used > c->scan_pos && memchr(c->buf + c->scan_pos, '\0', c->used - c->scan_pos) != NULL) {
            int send_body = !(c->used >= 5 && memcmp(c->buf, "HEAD ", 5) == 0);
            reactor_start_error(s, c, 400, "bad request", send_body, 1, s->timeout, active_conns);
            return;
        }
        c->scan_pos = c->used;
        if (c->used == SERVER_MAX_REQUEST) {
            int send_body = !(c->used >= 5 && memcmp(c->buf, "HEAD ", 5) == 0);
            int has_line = has_crlf(c->buf, c->used);
            reactor_start_error(s, c, has_line ? 431 : 414,
                                has_line ? "request headers too large" : "request line too long", send_body, 1,
                                s->timeout, active_conns);
        }
        return;
    }

    c->is_head = (hlen >= 5 && memcmp(c->buf, "HEAD ", 5) == 0);
    if (hlen > c->scan_pos && memchr(c->buf + c->scan_pos, '\0', hlen - c->scan_pos) != NULL) {
        reactor_start_error(s, c, 400, "bad request", !c->is_head, 1, s->timeout, active_conns);
        return;
    }

    struct request req;
    const char *bad = parse_head(c->buf, hlen, &req);
    if (bad != NULL) {
        reactor_start_error(s, c, 400, bad, !c->is_head, 1, s->timeout, active_conns);
        return;
    }
    if (req.host != NULL && !safe_host(req.host, req.host_length)) {
        reactor_start_error(s, c, 403, "this server only answers requests for localhost or an IP address", !c->is_head,
                            1, s->timeout, active_conns);
        return;
    }

    struct route r = server_route(req.method, req.target, s->datasets, s->count);
    if (r.kind == ROUTE_BAD_METHOD) {
        reactor_start_error(s, c, 405, r.message, !c->is_head, 1, s->timeout, active_conns);
        return;
    }
    if (req.has_body) {
        reactor_start_error(s, c, 400, "request body not supported", !c->is_head, 1, s->timeout, active_conns);
        return;
    }
    if (r.kind == ROUTE_BAD_REQUEST) {
        reactor_start_error(s, c, 400, r.message, !c->is_head, 1, s->timeout, active_conns);
        return;
    }

    int keep = req.saw_close ? 0 : (req.http11 ? 1 : req.saw_keep_alive);
    if (c->req_count + 1u >= SERVER_KEEPALIVE_MAX)
        keep = 0;

    c->head_len = hlen;
    c->headers_off = (size_t)(req.headers - c->buf);
    c->headers_len = req.headers_len;
    c->http11 = req.http11;
    c->route = r;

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

    c->keep_alive = keep;
    c->was_export = 0;
    if (*running_api < SERVER_API_WORKERS) {
        c->state = CONN_IN_API;
        (*running_api)++;
        if (queue_push(&s->api_q, c, 1) != 0) {
            (*running_api)--;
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
    reactor_start_error(s, c, 503, "server busy", !c->is_head, 1, s->timeout, active_conns);
}

static void reactor_promote_api_waiters(struct server_ctx *s, size_t *active_conns, size_t *running_api,
                                        struct api_wait_list *api_wait)
{
    while (*running_api < SERVER_API_WORKERS && api_wait->count > 0) {
        struct conn *w = api_wait_pop_front(api_wait);
        if (socket_has_error(w->fd)) {
            reactor_close_conn(w, active_conns);
            continue;
        }
        w->was_export = 0;
        w->state = CONN_IN_API;
        (*running_api)++;
        if (queue_push(&s->api_q, w, 1) != 0) {
            (*running_api)--;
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
            reactor_close_conn(w, active_conns);
            continue;
        }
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

int server_run(const char *host, unsigned port, unsigned timeout, const struct dataset *datasets, size_t count)
{
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &address.sin_addr) != 1) {
        fprintf(stderr, "gpstiles serve: bad --host (want an IPv4 address such as 127.0.0.1)\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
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
    s.timeout = (int)timeout;
    s.idle_timeout = (int)(timeout < 2u ? timeout : 2u);
    s.wake_pipe[0] = s.wake_pipe[1] = -1;

    struct conn *conns = calloc(SERVER_MAX_CONNECTIONS, sizeof *conns);
    s.www_etags = calloc(www_file_count > 0 ? www_file_count : 1u, sizeof *s.www_etags);
    if (conns == NULL || s.www_etags == NULL || pipe(s.wake_pipe) != 0 ||
        set_nonblock_cloexec(s.wake_pipe[0]) != 0 || set_nonblock_cloexec(s.wake_pipe[1]) != 0 ||
        queue_init(&s.api_q, SERVER_API_WORKERS) != 0 || queue_init(&s.export_q, SERVER_MAX_EXPORTS) != 0 ||
        queue_init(&s.ret_q, SERVER_MAX_CONNECTIONS) != 0 || log_queue_init(&s.log_q) != 0) {
        fprintf(stderr, "gpstiles serve: out of memory or pipe error\n");
        close(listener);
        if (s.wake_pipe[0] >= 0)
            close(s.wake_pipe[0]);
        if (s.wake_pipe[1] >= 0)
            close(s.wake_pipe[1]);
        queue_destroy(&s.api_q);
        queue_destroy(&s.export_q);
        queue_destroy(&s.ret_q);
        log_queue_destroy(&s.log_q);
        free(conns);
        free(s.www_etags);
        return 1;
    }
    for (size_t i = 0; i < SERVER_MAX_CONNECTIONS; i++)
        conns[i].fd = -1;
    for (size_t i = 0; i < www_file_count; i++)
        server_etag_compute(www_files[i].data, www_files[i].size, 0, 0, s.www_etags[i]);

    pthread_t api_threads[SERVER_API_WORKERS];
    pthread_t export_threads[SERVER_MAX_EXPORTS];
    pthread_t log_thread;
    size_t api_started = spawn_workers(api_threads, SERVER_API_WORKERS, api_worker_main, &s);
    size_t exp_started = api_started == SERVER_API_WORKERS
                             ? spawn_workers(export_threads, SERVER_MAX_EXPORTS, export_worker_main, &s)
                             : 0u;
    size_t log_started = (api_started == SERVER_API_WORKERS && exp_started == SERVER_MAX_EXPORTS)
                             ? spawn_workers(&log_thread, 1u, log_worker_main, &s.log_q)
                             : 0u;
    if (api_started != SERVER_API_WORKERS || exp_started != SERVER_MAX_EXPORTS || log_started != 1u) {
        fprintf(stderr, "gpstiles serve: can't start worker threads\n");
        queue_stop(&s.api_q);
        queue_stop(&s.export_q);
        log_queue_stop(&s.log_q);
        for (size_t i = 0; i < api_started; i++)
            pthread_join(api_threads[i], NULL);
        for (size_t i = 0; i < exp_started; i++)
            pthread_join(export_threads[i], NULL);
        if (log_started == 1u)
            pthread_join(log_thread, NULL);
        close(listener);
        close(s.wake_pipe[0]);
        close(s.wake_pipe[1]);
        queue_destroy(&s.api_q);
        queue_destroy(&s.export_q);
        queue_destroy(&s.ret_q);
        log_queue_destroy(&s.log_q);
        free(conns);
        free(s.www_etags);
        return 1;
    }

    socklen_t length = sizeof address;
    getsockname(listener, (struct sockaddr *)&address, &length);
    printf("gpstiles serve: http://%s:%u/\n", host, (unsigned)ntohs(address.sin_port));
    fflush(stdout);

    struct pollfd pfds[SERVER_MAX_CONNECTIONS + 2];
    int pmap[SERVER_MAX_CONNECTIONS + 2];
    size_t active_conns = 0, running_api = 0, running_exports = 0;
    struct api_wait_list api_wait;
    struct export_wait_list export_wait;
    memset(&api_wait, 0, sizeof api_wait);
    memset(&export_wait, 0, sizeof export_wait);
    int accept_paused = 0;
    struct timespec accept_retry_at = {0, 0};

    for (;;) {
        /* 1. Drain wake pipe and collect all connections returned by API / Export workers. */
        unsigned char drain[256];
        while (read(s.wake_pipe[0], drain, sizeof drain) > 0) {
        }
        struct conn *ret;
        while ((ret = queue_try_pop(&s.ret_q)) != NULL) {
            if (ret->was_export) {
                running_exports--;
                ret->was_export = 0;
                reactor_promote_export_waiters(&s, &active_conns, &running_exports, &export_wait);
            } else {
                running_api--;
                reactor_promote_api_waiters(&s, &active_conns, &running_api, &api_wait);
            }
            if (ret->outcome == OUTCOME_WRITE_RESP) {
                ret->resp_head_sent = 0;
                ret->resp_body_sent = 0;
                ret->state = CONN_WRITING_RESP;
                ret->deadline = seconds_from_now(6 * s.timeout);
            } else if (ret->outcome == OUTCOME_LINGER) {
                reactor_start_linger(ret, &active_conns);
            } else {
                reactor_close_conn(ret, &active_conns);
            }
        }

        /* 2. Build pollfd set and compute earliest monotonic deadline across active reactor sockets. */
        nfds_t nfds = 0;
        int poll_ms = -1;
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
            if (st == CONN_READING || st == CONN_IDLE || st == CONN_API_WAIT || st == CONN_WRITING_RESP ||
                st == CONN_EXPORT_WAIT || st == CONN_WRITING_ERR || st == CONN_LINGER) {
                int left = ms_left(&conns[i].deadline);
                if (poll_ms < 0 || left < poll_ms)
                    poll_ms = left;
                if (st == CONN_EXPORT_WAIT && conns[i].read_closed)
                    continue;
                if (st == CONN_API_WAIT && (conns[i].read_closed || conns[i].used >= SERVER_MAX_REQUEST))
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
                    c->linger_dropped = 0;
                    c->read_closed = 0;
                    active_conns++;
                }
                continue;
            }

            struct conn *c = &conns[(size_t)idx];
            if (c->state == CONN_READING || c->state == CONN_IDLE) {
                if (rev & (POLLERR | POLLNVAL)) {
                    reactor_close_conn(c, &active_conns);
                    continue;
                }
                ssize_t got = read(c->fd, c->buf + c->used, SERVER_MAX_REQUEST - c->used);
                if (got < 0) {
                    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                        continue;
                    reactor_close_conn(c, &active_conns);
                    continue;
                }
                if (got == 0) {
                    if (c->state == CONN_READING && c->used > 0) {
                        int send_body = !(c->used >= 5 && memcmp(c->buf, "HEAD ", 5) == 0);
                        reactor_start_error(&s, c, 400, "request cut short", send_body, 0, s.timeout, &active_conns);
                    } else {
                        reactor_close_conn(c, &active_conns);
                    }
                    continue;
                }
                if (c->state == CONN_IDLE) {
                    c->state = CONN_READING;
                    c->deadline = seconds_from_now(s.timeout);
                }
                c->used += (size_t)got;
                reactor_try_dispatch(&s, c, &active_conns, &running_api, &api_wait, &running_exports, &export_wait);
            } else if (c->state == CONN_API_WAIT) {
                /* Discard confirmed client resets before rendering; preserve half-close and pipelined bytes. */
                if ((rev & (POLLERR | POLLNVAL)) || socket_has_error(c->fd)) {
                    api_wait_remove(&api_wait, c);
                    reactor_close_conn(c, &active_conns);
                    continue;
                }
                if (c->used < SERVER_MAX_REQUEST) {
                    ssize_t got = read(c->fd, c->buf + c->used, SERVER_MAX_REQUEST - c->used);
                    if (got < 0) {
                        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                            api_wait_remove(&api_wait, c);
                            reactor_close_conn(c, &active_conns);
                        }
                    } else if (got == 0) {
                        c->read_closed = 1;
                    } else {
                        c->used += (size_t)got;
                    }
                }
            } else if (c->state == CONN_WRITING_RESP) {
                if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
                    reactor_close_conn(c, &active_conns);
                    continue;
                }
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
                        continue;
                    reactor_close_conn(c, &active_conns);
                    continue;
                }
                if (sent == 0 && iovcnt > 0) {
                    reactor_close_conn(c, &active_conns);
                    continue;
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
                    int keep = c->resp_keep_alive;
                    reactor_free_resp(c);
                    if (keep) {
                        size_t rem = c->used - c->head_len;
                        if (rem > 0)
                            memmove(c->buf, c->buf + c->head_len, rem);
                        c->used = rem;
                        c->scan_pos = 0;
                        c->head_len = 0;
                        c->skipped_leading_crlf = 0;
                        c->read_closed = 0;
                        c->req_count++;
                        if (c->used > 0) {
                            c->state = CONN_READING;
                            c->deadline = seconds_from_now(s.timeout);
                            reactor_try_dispatch(&s, c, &active_conns, &running_api, &api_wait, &running_exports,
                                                 &export_wait);
                        } else {
                            c->state = CONN_IDLE;
                            c->deadline = seconds_from_now(s.idle_timeout);
                        }
                    } else {
                        reactor_start_linger(c, &active_conns);
                    }
                }
            } else if (c->state == CONN_EXPORT_WAIT) {
                /* Poll waiting export sockets for confirmed client reset so dead waiters free slots immediately.
                 * Preserve clean half-close (SHUT_WR, read == 0) per RFC 9112 §9.6; stop polling its read side. */
                if ((rev & (POLLERR | POLLNVAL)) || socket_has_error(c->fd)) {
                    export_wait_remove(&export_wait, c);
                    reactor_close_conn(c, &active_conns);
                    continue;
                }
                unsigned char discard[256];
                ssize_t dr = read(c->fd, discard, sizeof discard);
                if (dr < 0) {
                    if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                        export_wait_remove(&export_wait, c);
                        reactor_close_conn(c, &active_conns);
                    }
                } else if (dr == 0) {
                    c->read_closed = 1;
                } else {
                    c->linger_dropped += (size_t)dr;
                    if (c->linger_dropped >= 65536u) {
                        export_wait_remove(&export_wait, c);
                        reactor_close_conn(c, &active_conns);
                    }
                }
            } else if (c->state == CONN_WRITING_ERR) {
                if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
                    reactor_close_conn(c, &active_conns);
                    continue;
                }
                ssize_t sent = write(c->fd, c->err_buf + c->err_sent, c->err_len - c->err_sent);
                if (sent < 0) {
                    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                        continue;
                    reactor_close_conn(c, &active_conns);
                    continue;
                }
                if (sent == 0) {
                    reactor_close_conn(c, &active_conns);
                    continue;
                }
                c->err_sent += (size_t)sent;
                if (c->err_sent >= c->err_len) {
                    if (c->linger_after_err)
                        reactor_start_linger(c, &active_conns);
                    else
                        reactor_close_conn(c, &active_conns);
                }
            } else if (c->state == CONN_LINGER) {
                if (rev & (POLLERR | POLLNVAL)) {
                    reactor_close_conn(c, &active_conns);
                    continue;
                }
                ssize_t got = read(c->fd, c->buf, SERVER_MAX_REQUEST);
                if (got < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                    continue;
                if (got <= 0) {
                    reactor_close_conn(c, &active_conns);
                    continue;
                }
                c->linger_dropped += (size_t)got;
                if (c->linger_dropped >= 65536u)
                    reactor_close_conn(c, &active_conns);
            }
        }

        /* 4. Expire deadlines across reactor-owned sockets. */
        for (size_t i = 0; i < SERVER_MAX_CONNECTIONS; i++) {
            struct conn *c = &conns[i];
            if (c->state == CONN_READING && ms_left(&c->deadline) == 0) {
                if (c->used > 0) {
                    int send_body = !(c->used >= 5 && memcmp(c->buf, "HEAD ", 5) == 0);
                    reactor_start_error(&s, c, 408, "request not received in time", send_body, 1, s.timeout,
                                        &active_conns);
                } else {
                    reactor_close_conn(c, &active_conns);
                }
            } else if (c->state == CONN_API_WAIT && ms_left(&c->deadline) == 0) {
                api_wait_remove(&api_wait, c);
                reactor_start_error(&s, c, 503, "server busy", !c->is_head, 1, s.timeout, &active_conns);
            } else if (c->state == CONN_EXPORT_WAIT && ms_left(&c->deadline) == 0) {
                export_wait_remove(&export_wait, c);
                reactor_start_error(&s, c, 503, "too many concurrent exports", !c->is_head, 1, s.timeout, &active_conns);
            } else if ((c->state == CONN_IDLE || c->state == CONN_WRITING_RESP || c->state == CONN_WRITING_ERR ||
                        c->state == CONN_LINGER) &&
                       ms_left(&c->deadline) == 0) {
                reactor_close_conn(c, &active_conns);
            }
        }
    }
}
