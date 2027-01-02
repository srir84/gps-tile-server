/* route.c: see route.h. */
#define _POSIX_C_SOURCE 200809L /* strncasecmp */

#include "route.h"

#include <string.h>
#include <strings.h>

#include "geo.h"
#include "manifest.h"
#include "measure.h"

/* ---- What the client has already ---- */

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

/* ---- Requests ---- */

const struct area_box route_world = {.x0 = 0u, .y0 = 0u, .x1 = UINT32_MAX, .y1 = UINT32_MAX, .west = -180.0, .south = -GEO_MAX_LAT, .east = 180.0, .north = GEO_MAX_LAT};

int server_valid_id(const char *id)
{
    size_t length = strlen(id);
    return length >= 1 && length <= SERVER_MAX_ID &&
           strspn(id, "abcdefghijklmnopqrstuvwxyz0123456789-_") == length;
}

/* Parses 1 to 9 digits from text up to `end`. Returns 0 if ok. */
static int parse_number(const char *text, const char *end, uint32_t *out)
{
    const size_t length = (size_t)(end - text);
    uint64_t value;
    if (length > 9u || text_to_number(text, length, UINT32_MAX, &value) != 0)
        return -1;
    *out = (uint32_t)value;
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

struct route error_route(enum route_kind kind, const char *message)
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

/* `allowed`: names, one after the other. Each ends with a \0, and the last one with two. (A list of pointers would need 32 bytes for each in the program.) */
static int known_parameters(const char *query, const char *allowed)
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
        for (const char *a = allowed; *a != '\0'; a += strlen(a) + 1u)
            known |= strlen(a) == length && memcmp(a, p, length) == 0;
        if (!known)
            return 0;
        if (p[seg_len] == '\0')
            return 1;
        p += seg_len + 1;
    }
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
    if (text_to_whole(s0, strlen(s0), &t0) != 0 || text_to_whole(s1, strlen(s1), &t1) != 0) {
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
    return s[0] != '0' ? text_to_number(s, strlen(s), UINT64_MAX, out) : -1;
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

/* ?where=, ?of= and ?by=, as far as `kind` takes them. Only their form is checked here. Returns 0, or -1 with the reason. */
static int parse_values(const char *query, struct route *r, char *texts, const char **why)
{
    int bare = 0;
    const int found = texts != NULL                                     ? query_text(query, "where", ' ', texts + SERVER_POLY_BUF, SERVER_WHERE_MOST + 1u)
                      : query_mentions_name(query, "where", &bare) != 0 ? QUERY_TOO_LONG
                                                                        : 0;
    const int of = query_value(query, "of", r->of, sizeof r->of), by = query_value(query, "by", r->by, sizeof r->by);
    *why = found == QUERY_TWICE        ? "where is given more than once"
           : found == QUERY_TOO_LONG   ? "where is too long (1000 bytes at most)"
           : found == QUERY_BAD_ESCAPE ? "where has a bad %-escape"
                                       : "of and by must each be one column's name";
    if (found > 0)
        r->where = texts + SERVER_POLY_BUF;
    return found < 0 || of < 0 || by < 0 || (of > 0 && r->of[0] == '\0') || (by > 0 && r->by[0] == '\0') ? -1 : 0;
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
    if (!known_parameters(query, "bbox\0poly\0bins\0snapshot\0"))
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
    if (!known_parameters(query, "bbox\0t0\0t1\0t0b\0t1b\0k\0v\0"))
        return error_route(ROUTE_BAD_REQUEST,
                           "unknown parameter: hotspots takes optional bbox, t0, t1, t0b, t1b, k, v");
    struct route r = {
        .kind = ROUTE_HOTSPOTS,
        .dataset = d,
        .hotspot_k = 5u,
        .box = route_world,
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

/* Returns 0 with r->every, or -1 with the reason. */
static int parse_every(const char *query, struct route *r, const char **why)
{
    char text[24];
    const int found = query_value(query, "every", text, sizeof text);
    *why = "every must be a whole number of seconds";
    return found < 0 || (found > 0 && parse_u64_pos(text, &r->every) != 0) ? -1 : 0;
}

/* 1 if the question names a box or a polygon. */
static int has_shape(const char *query)
{
    int bare = 0;
    return query_mentions_name(query, "bbox", &bare) + query_mentions_name(query, "poly", &bare) != 0;
}

static struct route zonal_route(const struct dataset *d, const char *query)
{
    static const char formats[][7] = {[ZONAL_JSON] = "json", [ZONAL_CSV] = "csv", [ZONAL_SHAPES] = "gpzone"};
    struct route r = {.kind = ROUTE_ZONAL, .dataset = d};
    char text[24] = "json";
    const char *why = NULL;
    if (!known_parameters(query, "zones\0t0\0t1\0every\0zone\0format\0snapshot\0zv\0"))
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
    if (parse_every(query, &r, &why) != 0 || parse_time_query(query, d, &r.has_time, &r.t0, &r.t1, &why) != 0 || parse_snapshot(query, &r, &why) != 0)
        return error_route(ROUTE_BAD_REQUEST, why);
    return r;
}

static struct route values_route(const struct dataset *d, const char *query, char *texts)
{
    struct route r = {.kind = ROUTE_VALUES, .dataset = d, .box = route_world};
    char text[24] = "json";
    const char *why = NULL;
    uint32_t limit = 0u;
    if (!known_parameters(query, "bbox\0poly\0of\0by\0limit\0every\0where\0t0\0t1\0format\0snapshot\0"))
        return error_route(ROUTE_BAD_REQUEST, "unknown parameter: values takes bbox or poly, of, by, limit or every, where, t0, t1, format, snapshot");
    if (parse_values(query, &r, texts, &why) != 0)
        return error_route(ROUTE_BAD_REQUEST, why);
    if (query_value(query, "format", text, sizeof text) < 0 || (strcmp(text, "json") != 0 && strcmp(text, "csv") != 0))
        return error_route(ROUTE_BAD_REQUEST, "format must be json or csv");
    r.format = text[0] == 'c' ? ZONAL_CSV : ZONAL_JSON;
    if (parse_every(query, &r, &why) != 0)
        return error_route(ROUTE_BAD_REQUEST, why);
    if (r.every != 0u && !dataset_has_time(d))
        return error_route(ROUTE_BAD_REQUEST, "dataset has no time index");
    if (r.every != 0u && r.by[0] != '\0')
        return error_route(ROUTE_BAD_REQUEST, MEASURE_ONE_KIND);
    const int found = query_value(query, "limit", text, sizeof text);
    if (found != 0 && (found < 0 || parse_number(text, text + strlen(text), &limit) != 0 || limit == 0u || limit > MEASURE_GROUPS || r.by[0] == '\0'))
        return error_route(ROUTE_BAD_REQUEST, "limit must be a whole number from 1 to 65536: so many of the names of by=");
    r.limit = limit;
    if (parse_time_query(query, d, &r.has_time, &r.t0, &r.t1, &why) != 0)
        return error_route(ROUTE_BAD_REQUEST, why);
    if ((!has_shape(query) ? parse_snapshot(query, &r, &why) : parse_shape_param(query, &r, texts, &why)) != 0)
        return (struct route){.kind = ROUTE_BAD_REQUEST, .dataset = d, .message = why};
    return r;
}

/* ?NAME=0 or 1. Returns 0 with the answer (or 0 if it isn't there), or -1 with the reason. */
static int parse_flag(const char *query, const char *name, int *out, const char why[3][40], const char **why_out)
{
    char text[8];
    const int found = query_value(query, name, text, sizeof text);
    *why_out = found == QUERY_TWICE ? why[0] : found == QUERY_BAD_ESCAPE ? why[1] : why[2];
    if (found < 0 || (found > 0 && strcmp(text, "0") != 0 && strcmp(text, "1") != 0))
        return -1;
    *out = found > 0 && text[0] == '1';
    return 0;
}

static struct route box_route(enum route_kind kind, const struct dataset *d, const char *query, char *poly_text)
{
    if (!known_parameters(query, kind == ROUTE_COUNT ? "bbox\0poly\0t0\0t1\0where\0snapshot\0"
                                                     : "bbox\0poly\0limit\0order\0every\0t0\0t1\0where\0include_time\0include_values\0snapshot\0"))
        return error_route(ROUTE_BAD_REQUEST,
                           kind == ROUTE_COUNT
                               ? "unknown parameter: count takes bbox or poly and optional t0, t1, where, snapshot"
                               : "unknown parameter: export takes bbox or poly, optional limit, order, every, t0, t1, where, include_time, "
                                 "include_values, snapshot");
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
        static const char times[][40] = {"include_time is given more than once", "include_time has a bad %-escape", "include_time must be 0 or 1"};
        static const char values[][40] = {"include_values is given more than once", "include_values has a bad %-escape", "include_values must be 0 or 1"};
        if (parse_flag(query, "include_time", &r.include_time, times, &why) != 0 || parse_flag(query, "include_values", &r.include_values, values, &why) != 0)
            return error_route(ROUTE_BAD_REQUEST, why);
        if (r.include_time && !dataset_has_time(d))
            return error_route(ROUTE_BAD_REQUEST, "dataset has no time index");
        const int order = query_value(query, "order", text, sizeof text);
        r.tracks = order > 0 && strcmp(text, "track") == 0;
        if (order != 0 && !r.tracks)
            return error_route(ROUTE_BAD_REQUEST, "order must be track");
        if (parse_every(query, &r, &why) != 0 || (r.every != 0u && !r.tracks))
            return error_route(ROUTE_BAD_REQUEST, r.every != 0u ? "every needs order=track" : why);
    }
    if (parse_values(query, &r, poly_text, &why) != 0)
        return error_route(ROUTE_BAD_REQUEST, why);
    if (r.tracks && !has_shape(query))
        r.box = route_world;
    if ((r.tracks && !has_shape(query) ? parse_snapshot(query, &r, &why) : parse_shape_param(query, &r, poly_text, &why)) != 0)
        return (struct route){.kind = ROUTE_BAD_REQUEST, .dataset = d, .message = why};
    return r;
}

struct route server_route(const char *method, const char *target, const struct dataset *datasets, size_t count, char *poly_text)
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
#ifndef GPSTILES_WASM /* there the page's files are the web server's */
    for (size_t i = 0; i < www_file_count; i++) {
        if (strlen(www_files[i].path) == length && memcmp(www_files[i].path, target, length) == 0)
            return (struct route){.kind = ROUTE_FILE, .file = &www_files[i]};
    }
#endif
    if (length == sizeof api - 1 && memcmp(target, api, length) == 0)
        return (struct route){.kind = ROUTE_DATASETS};
    if (length > sizeof api && memcmp(target, api, sizeof api - 1) == 0 && target[sizeof api - 1] == '/') {
        const char *id = target + sizeof api, *slash = memchr(id, '/', (size_t)(end - id));
        const char *id_end = slash != NULL ? slash : end;
        size_t rest = (size_t)(end - id_end);
        enum route_kind kind = rest == 0                                                 ? ROUTE_DATASET
                               : rest == 6 && memcmp(id_end, "/count", 6) == 0           ? ROUTE_COUNT
                               : rest == 6 && memcmp(id_end, "/zonal", 6) == 0           ? ROUTE_ZONAL
                               : rest == 7 && memcmp(id_end, "/values", 7) == 0          ? ROUTE_VALUES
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
        if (kind == ROUTE_VALUES)
            return values_route(d, query, poly_text);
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
            if (!known_parameters(query, "t0\0t1\0where\0of\0v\0"))
                return error_route(ROUTE_BAD_REQUEST, "counts tiles take optional t0, t1, where, of, v");
        } else {
            if (!known_parameters(query, "t0\0t1\0t0b\0t1b\0max\0where\0v\0"))
                return error_route(ROUTE_BAD_REQUEST, "unknown parameter: tile takes optional t0, t1, t0b, t1b, max, where, v");
        }
        struct route r = {.kind = ROUTE_TILE, .dataset = d, .zoom = zoom, .tile_fmt = tile_fmt, .x = x, .y = y};
        const char *why = NULL;
        if (parse_time_query(query, d, &r.has_time, &r.t0, &r.t1, &why) != 0 || parse_values(query, &r, poly_text, &why) != 0)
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

/* Scans ALL If-None-Match header lines as one combined RFC 9110 §5.2 field value before matching.
 * Rejects malformed lines, mixed wildcard+tag across lines (`"x"\r\nIf-None-Match: *`), empty+wildcard,
 * and duplicate `*`. When `strong_etag != NULL`, matches via weak comparison; when NULL, matches only `*`. */
int server_headers_match_etag(const char *headers, size_t headers_len, const char *strong_etag)
{
    if (headers == NULL || headers_len == 0u)
        return 0;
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
