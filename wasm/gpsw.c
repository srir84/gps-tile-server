/* gpsw.c: WebAssembly exported read-only query API for gpstiles (step 36).
 * Drives the exact C11 reader (gpt2, wm, for64, geo, area, render, countswire, verify) over
 * synchronous sys_pread() handles with fail-closed corruption/mutation latches. */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "area.h"
#include "build.h"
#include "cache.h"
#include "countswire.h"
#include "geo.h"
#include "gpt2.h"
#include "manifest.h"
#include "pixels.h"
#include "remote_set.h"
#include "render.h"
#include "sys.h"
#include "tilefile.h"
#include "verify.h"
#include "version.h"
#include "ztable.h"

#define GPSW_OK 0
#define GPSW_E_BAD_ARG -1
#define GPSW_E_NOMEM -2
#define GPSW_E_CORRUPT -3
#define GPSW_E_IO -4
#define GPSW_E_BAD_TILE -5
#define GPSW_E_LIMIT -6

#define GPSW_V1_MAX_BYTES (512u * 1024u * 1024u)
#define GPSW_READ_CHUNK (16u * 1024u * 1024u)
#define GPSW_CACHE_MIB 64u
#define GPSW_MAX_EXPORT 1000000u
#define GPSW_MAX_CSV_BYTES (128u * 1024u * 1024u)
#define GPSW_VTAG_LEN 32u
#define GPSW_ETAG_SIZE 40u

/* A set of zones: a table for each of the dataset's files with points. */
struct zone_set {
    struct zone_set *next; /* in the order of their names */
    char name[33];
    struct remote_set *remote; /* they lie on a server */
    uint32_t files;
    struct ztable *table[MANIFEST_MAX_SEGMENTS];
};

struct gpsw_ds {
    struct tilefile tf;
    struct manifest *man;
    unsigned char *v1_buf;
    char id[65];
    uint64_t fp1;
    uint64_t fp2;
    char v_tag[GPSW_VTAG_LEN + 1u];
    int corrupt;
    int mutated;
    struct remote_set *remote; /* the dataset lies on a server */
    struct zone_set *zones;    /* those that are open */
};

static unsigned char *g_out_buf = NULL;
static uint32_t g_out_len = 0u;
static uint64_t g_out_u64[4] = {0, 0, 0, 0};
static char g_last_err[256] = "";
static int g_render_fp_ready = 0;
static uint64_t g_render_fp1 = 0u;
static uint64_t g_render_fp2 = 0u;

static void set_err(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_last_err, sizeof g_last_err, fmt, ap);
    va_end(ap);
}

static void clear_out(void)
{
    free(g_out_buf);
    g_out_buf = NULL;
    g_out_len = 0u;
    g_out_u64[0] = 0u;
    g_out_u64[1] = 0u;
    g_out_u64[2] = 0u;
    g_out_u64[3] = 0u;
    g_last_err[0] = '\0';
}

/* ---- Hashing helpers (byte-identical to src/server.c) ---- */

static uint64_t mix64(uint64_t x)
{
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

static void hash_bytes(uint64_t *h1, uint64_t *h2, const unsigned char *p, size_t n)
{
    uint64_t a = *h1, b = *h2;
    for (size_t i = 0u; i < n; i++) {
        a ^= (uint64_t)p[i];
        a *= UINT64_C(1099511628211);
        b = mix64(b ^ ((uint64_t)p[i] + UINT64_C(0x9e3779b97f4a7c15) + (a >> 17)));
    }
    *h1 = a;
    *h2 = b;
}

static void hash_u32_le(uint64_t *h1, uint64_t *h2, uint32_t v)
{
    unsigned char b[4] = {(unsigned char)(v & 0xffu), (unsigned char)((v >> 8) & 0xffu),
                          (unsigned char)((v >> 16) & 0xffu), (unsigned char)((v >> 24) & 0xffu)};
    hash_bytes(h1, h2, b, sizeof b);
}

static void hash_u64_le(uint64_t *h1, uint64_t *h2, uint64_t v)
{
    unsigned char b[8];
    for (unsigned i = 0u; i < 8u; i++)
        b[i] = (unsigned char)((v >> (8u * i)) & 0xffu);
    hash_bytes(h1, h2, b, sizeof b);
}

static void hash_tlv(uint64_t *h1, uint64_t *h2, unsigned char tag, const void *data, size_t len)
{
    hash_bytes(h1, h2, &tag, 1u);
    hash_u64_le(h1, h2, (uint64_t)len);
    if (len > 0u)
        hash_bytes(h1, h2, (const unsigned char *)data, len);
}

static int ensure_render_fp(void)
{
    if (g_render_fp_ready)
        return 0;
    uint64_t *counts = calloc(RENDER_PIXELS, sizeof *counts);
    if (counts == NULL)
        return -1;
    for (size_t i = 0u; i < 16u; i++)
        counts[i * 257u] = (uint64_t)(i * 60u + 1u);
    unsigned char *png1 = NULL;
    size_t sz1 = 0u;
    if (render_png(counts, 1000u, &png1, &sz1) != 0) {
        free(counts);
        return -1;
    }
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
    const char *ver = GPSTILES_VERSION;
    const char *sh = GPSTILES_RENDER_SRC_HASH;
    const char *abi = render_abi();
    const char *zver = zlibVersion();
    hash_tlv(&h1, &h2, 'V', ver, strlen(ver));
    hash_tlv(&h1, &h2, 'S', sh, strlen(sh));
    hash_tlv(&h1, &h2, 'A', abi, strlen(abi));
    hash_tlv(&h1, &h2, 'Z', zver, strlen(zver));
    hash_tlv(&h1, &h2, '1', png1, sz1);
    hash_tlv(&h1, &h2, '2', png2, sz2);
    g_render_fp1 = mix64(h1 ^ (h2 >> 13));
    g_render_fp2 = mix64(h2 ^ (h1 << 7));
    g_render_fp_ready = 1;
    free(png2);
    free(png1);
    free(counts);
    return 0;
}

static void compute_vtag(uint64_t fp1, uint64_t fp2, char out[GPSW_VTAG_LEN + 1u])
{
    uint64_t h1 = UINT64_C(14695981039346656037);
    uint64_t h2 = UINT64_C(0x243f6a8885a308d3);
    unsigned char tag = 'v';
    hash_bytes(&h1, &h2, &tag, 1u);
    hash_u64_le(&h1, &h2, fp1);
    hash_u64_le(&h1, &h2, fp2);
    hash_u64_le(&h1, &h2, g_render_fp1);
    hash_u64_le(&h1, &h2, g_render_fp2);
    h1 = mix64(h1 ^ (h2 >> 13));
    h2 = mix64(h2 ^ (h1 << 7));
    snprintf(out, GPSW_VTAG_LEN + 1u, "%016" PRIx64 "%016" PRIx64, h1, h2);
}

static void compute_tile_etag(const struct gpsw_ds *ds, unsigned fmt, unsigned zoom, uint32_t x, uint32_t y,
                              int has_time, int64_t t0, int64_t t1, int has_max, uint64_t max_scale,
                              char out[GPSW_ETAG_SIZE])
{
    uint64_t h1 = UINT64_C(14695981039346656037);
    uint64_t h2 = UINT64_C(0x243f6a8885a308d3);
    unsigned char rtag = fmt != 0u ? 'C' : 'T';
    hash_bytes(&h1, &h2, &rtag, 1u);
    hash_tlv(&h1, &h2, 'D', ds->id, strlen(ds->id));
    hash_u64_le(&h1, &h2, ds->fp1);
    hash_u64_le(&h1, &h2, ds->fp2);
    hash_u64_le(&h1, &h2, g_render_fp1);
    hash_u64_le(&h1, &h2, g_render_fp2);
    hash_u32_le(&h1, &h2, (uint32_t)zoom);
    hash_u32_le(&h1, &h2, x);
    hash_u32_le(&h1, &h2, y);
    unsigned char tf = has_time ? 1u : 0u;
    hash_bytes(&h1, &h2, &tf, 1u);
    hash_u64_le(&h1, &h2, has_time ? (uint64_t)t0 : 0u);
    hash_u64_le(&h1, &h2, has_time ? (uint64_t)t1 : 0u);
    if (has_max && fmt == 0u) {
        unsigned char mtag = 'M';
        hash_bytes(&h1, &h2, &mtag, 1u);
        hash_u64_le(&h1, &h2, max_scale);
    }
    h1 = mix64(h1 ^ (h2 >> 13));
    h2 = mix64(h2 ^ (h1 << 7));
    snprintf(out, GPSW_ETAG_SIZE, "\"%016" PRIx64 "-%016" PRIx64 "\"", h1, h2);
}

/* ---- Dynamic text builder ---- */

static void text_add(struct text *t, const char *fmt, ...)
{
    for (int attempt = 0; attempt < 2 && !t->failed; attempt++) {
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(t->data == NULL ? NULL : t->data + t->length, t->capacity - t->length, fmt, ap);
        va_end(ap);
        if (n < 0) {
            t->failed = 1;
            return;
        }
        if ((size_t)n < t->capacity - t->length) {
            t->length += (size_t)n;
            return;
        }
        size_t need = t->length + (size_t)n + 1u;
        if (need > GPSW_MAX_CSV_BYTES || need < t->length) {
            t->failed = 1;
            return;
        }
        size_t cap = t->capacity < 256u ? 256u : t->capacity;
        while (cap < need) {
            if (cap > GPSW_MAX_CSV_BYTES / 2u) {
                cap = need;
                break;
            }
            cap *= 2u;
        }
        char *p = realloc(t->data, cap);
        if (p == NULL) {
            t->failed = 1;
            return;
        }
        t->data = p;
        t->capacity = cap;
    }
}

static int commit_text(struct text *t)
{
    if (t->failed || t->data == NULL || t->length > (size_t)UINT32_MAX) {
        free(t->data);
        t->data = NULL;
        set_err("out of memory");
        return GPSW_E_NOMEM;
    }
    g_out_buf = (unsigned char *)t->data;
    g_out_len = (uint32_t)t->length;
    t->data = NULL;
    return GPSW_OK;
}

static int valid_id(const char *s)
{
    if (s == NULL || s[0] == '\0')
        return 0;
    size_t n = strlen(s);
    if (n > 32u)
        return 0;
    for (size_t i = 0u; i < n; i++) {
        char c = s[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!ok)
            return 0;
    }
    return 1;
}

static int valid_host(const char *s)
{
    if (s == NULL || s[0] == '\0')
        return 0;
    size_t n = strlen(s);
    if (n > 139u)
        return 0;
    for (size_t i = 0u; i < n; i++) {
        char c = s[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' ||
                 c == ':' || c == '[' || c == ']';
        if (!ok)
            return 0;
    }
    return 1;
}

static int check_healthy(const struct gpsw_ds *ds)
{
    if (ds == NULL) {
        set_err("null dataset handle");
        return GPSW_E_BAD_ARG;
    }
    if (ds->corrupt) {
        set_err("corrupt dataset");
        return GPSW_E_CORRUPT;
    }
    if (ds->mutated) {
        set_err("mutated or unreadable dataset");
        return GPSW_E_IO;
    }
    return GPSW_OK;
}

void gpsw_remote_begin(void);

/* Every question starts here. A run for a dataset on a server can end anywhere, for example because the page doesn't want the
 * answer any more. What it has noted by then isn't about any other dataset. */
static void start(const struct gpsw_ds *ds)
{
    clear_out();
    if (ds == NULL || ds->remote == NULL)
        gpsw_remote_begin();
}

/* A dataset that turned out damaged stays closed. Not so on a server: its pieces can be fetched again. And while some are
 * missing, an error says nothing. */
static void latch(const struct gpsw_ds *ds, int *flag)
{
    if (ds->remote == NULL)
        *flag = 1;
    else if (remote_missing == 0u)
        remote_damaged++;
}

static int latch_tilefile_rc(struct gpsw_ds *ds, int rc)
{
    if (rc == 0)
        return GPSW_OK;
    const char *detail = tilefile_last_error();
    if (rc == -1) {
        set_err("%s", detail[0] != '\0' ? detail : "invalid query parameter");
        return GPSW_E_BAD_ARG;
    }
    if (rc == -2) {
        set_err("out of memory");
        return GPSW_E_NOMEM;
    }
    if (rc == -4) {
        latch(ds, &ds->mutated);
        set_err("%s", detail[0] != '\0' ? detail : "read error");
        return GPSW_E_IO;
    }
    latch(ds, &ds->corrupt);
    set_err("%s", detail[0] != '\0' ? detail : "corrupt dataset");
    return GPSW_E_CORRUPT;
}

static int latch_area_rc(struct gpsw_ds *ds, int arc)
{
    if (arc == AREA_OK)
        return GPSW_OK;
    const char *detail = tilefile_last_error();
    if (arc == AREA_NO_MEMORY) {
        set_err("out of memory");
        return GPSW_E_NOMEM;
    }
    if (arc == AREA_IO_ERROR) {
        latch(ds, &ds->mutated);
        set_err("%s", detail[0] != '\0' ? detail : "read error");
        return GPSW_E_IO;
    }
    latch(ds, &ds->corrupt);
    set_err("%s", detail[0] != '\0' ? detail : "corrupt dataset");
    return GPSW_E_CORRUPT;
}

static void add_box(struct text *t, const char *name, uint64_t count, uint32_t min_x, uint32_t min_y, uint32_t max_x,
                    uint32_t max_y)
{
    if (count == 0u)
        text_add(t, "\"%s\":null", name);
    else
        text_add(t, "\"%s\":[%.6f,%.6f,%.6f,%.6f]", name, geo_lon(min_x), geo_lat(max_y), geo_lon(max_x),
                 geo_lat(min_y));
}

static int read_exact_handle(int handle, unsigned char *dst, size_t len, uint64_t off)
{
    if (off > (uint64_t)INT64_MAX || (uint64_t)len > (uint64_t)INT64_MAX - off) {
        errno = EINVAL;
        return -1;
    }
    size_t done = 0u;
    while (done < len) {
        size_t chunk = len - done;
        if (chunk > GPSW_READ_CHUNK)
            chunk = GPSW_READ_CHUNK;
        ssize_t got = sys_pread(handle, dst + done, chunk, (off_t)(off + done));
        if (got < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (got == 0 || (size_t)got > chunk) {
            errno = EIO;
            return -2;
        }
        done += (size_t)got;
    }
    return 0;
}

/* ---- CSV export helpers (byte-identical to src/server.c) ---- */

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

struct csv_ctx {
    struct text *out;
    const struct area_box *box;
    int64_t t_epoch;
    uint32_t t_step;
};

static int csv_append_bytes(struct text *t, const char *s, size_t len)
{
    if (t->failed || len > GPSW_MAX_CSV_BYTES || t->length > GPSW_MAX_CSV_BYTES - len) {
        t->failed = 1;
        return 1;
    }
    size_t need = t->length + len + 1u;
    if (need > t->capacity) {
        size_t cap = t->capacity < 4096u ? 4096u : t->capacity;
        while (cap < need) {
            if (cap > GPSW_MAX_CSV_BYTES / 2u) {
                cap = need;
                break;
            }
            cap *= 2u;
        }
        char *p = realloc(t->data, cap);
        if (p == NULL) {
            t->failed = 1;
            return 1;
        }
        t->data = p;
        t->capacity = cap;
    }
    memcpy(t->data + t->length, s, len);
    t->length += len;
    t->data[t->length] = '\0';
    return 0;
}

static int csv_emit_plain(uint32_t x, uint32_t y, void *context)
{
    if (remote_missing != 0u)
        return 0; /* nobody will read these rows */
    struct csv_ctx *c = context;
    const struct area_box *b = c->box;
    char row[128];
    double west = b->west == 180.0 ? -180.0 : b->west;
    int n = put_degrees(row, sizeof row, geo_lon(x + 0.5), west, b->east, x, geo_world_x);
    if (n <= 0 || (size_t)n + 2u >= sizeof row)
        return 1;
    row[n] = ',';
    int m = put_degrees(row + n + 1, sizeof row - (size_t)n - 1u, geo_lat(y + 0.5), b->south, b->north, y, geo_world_y);
    if (m <= 0 || (size_t)(n + 1 + m + 1) >= sizeof row)
        return 1;
    n += 1 + m;
    row[n++] = '\n';
    return csv_append_bytes(c->out, row, (size_t)n);
}

static int csv_emit_ts(uint32_t x, uint32_t y, int64_t ts, void *context)
{
    if (remote_missing != 0u)
        return 0;
    struct csv_ctx *c = context;
    const struct area_box *b = c->box;
    char row[160];
    double west = b->west == 180.0 ? -180.0 : b->west;
    int n = put_degrees(row, sizeof row, geo_lon(x + 0.5), west, b->east, x, geo_world_x);
    if (n <= 0 || (size_t)n + 2u >= sizeof row)
        return 1;
    row[n] = ',';
    int m = put_degrees(row + n + 1, sizeof row - (size_t)n - 1u, geo_lat(y + 0.5), b->south, b->north, y, geo_world_y);
    if (m <= 0 || (size_t)(n + 1 + m + 2) >= sizeof row)
        return 1;
    n += 1 + m;
    row[n++] = ',';
    int tn = text_utc(ts, row + n, sizeof row - (size_t)n - 1u);
    if (tn <= 0 || (size_t)(n + tn + 1) >= sizeof row)
        return 1;
    n += tn;
    row[n++] = '\n';
    return csv_append_bytes(c->out, row, (size_t)n);
}

static int csv_emit_timed(uint32_t x, uint32_t y, uint16_t bkt, void *context)
{
    struct csv_ctx *c = context;
    int64_t ts = c->t_epoch + (int64_t)bkt * (int64_t)c->t_step;
    return csv_emit_ts(x, y, ts, context);
}

static int csv_emit_man_plain(uint32_t x, uint32_t y, int64_t ts, void *context)
{
    (void)ts;
    return csv_emit_plain(x, y, context);
}

/* ---- Exported WASM API ---- */

void *gpsw_alloc(uint32_t size)
{
    return malloc(size == 0u ? 1u : (size_t)size);
}

void gpsw_free(void *ptr)
{
    free(ptr);
}

const unsigned char *gpsw_out_ptr(void)
{
    return g_out_buf;
}

uint32_t gpsw_out_len(void)
{
    return g_out_len;
}

uint64_t gpsw_out_u64(int idx)
{
    return (idx >= 0 && idx < 4) ? g_out_u64[idx] : 0u;
}

void gpsw_out_clear(void)
{
    clear_out();
}

const char *gpsw_last_error(void)
{
    return g_last_err;
}

const char *gpsw_zlib_version(void)
{
    return zlibVersion();
}

static struct gpsw_ds *new_ds(const char *id)
{
    struct gpsw_ds *ds = calloc(1, sizeof *ds);
    if (ds == NULL)
        set_err("out of memory");
    else
        snprintf(ds->id, sizeof ds->id, "%s", id);
    return ds;
}

/* Checked pieces of all datasets, never made-up ones: a question goes through the same ones many times, and each of its runs does.
 * Without room for it, everything is only slower. */
static struct blkcache *cache;

static struct gpsw_ds *with_cache(struct gpsw_ds *ds)
{
    if (cache == NULL)
        cache = blkcache_new(GPSW_CACHE_MIB);
    if (ds->man != NULL)
        manifest_set_cache(ds->man, cache);
    else
        tilefile_set_cache(&ds->tf, cache);
    return ds;
}

static struct gpsw_ds *open_v2(int handle, uint64_t size, const char *id)
{
    struct gpsw_ds *ds = new_ds(id);
    if (ds == NULL)
        return NULL;
    if (tilefile_open_v2_fd(handle, size, NULL, &ds->tf) != TILEFILE_OK) {
        const char *det = tilefile_last_error();
        set_err("%s", det[0] != '\0' ? det : "invalid .gpt2 file");
        free(ds);
        return NULL;
    }
    (void)tilefile_header_fingerprint(&ds->tf, &ds->fp1, &ds->fp2);
    compute_vtag(ds->fp1, ds->fp2, ds->v_tag);
    return with_cache(ds);
}

struct gpsw_ds *gpsw_open(int handle, uint64_t size, const char *id, int kind)
{
    start(NULL);
    tilefile_clear_error();
    if (handle < 0 || !valid_id(id) || kind < 0 || kind > 2) {
        set_err("invalid open arguments");
        return NULL;
    }
    if (ensure_render_fp() != 0) {
        set_err("out of memory computing render fingerprint");
        return NULL;
    }
    unsigned char probe[8];
    memset(probe, 0, sizeof probe);
    size_t want_probe = size < 8u ? (size_t)size : 8u;
    if (want_probe > 0u) {
        int prc = read_exact_handle(handle, probe, want_probe, 0u);
        if (prc != 0) {
            set_err(prc == -2 ? "unexpected EOF reading magic" : "read error reading magic");
            return NULL;
        }
    }

    if (want_probe == 8u && memcmp(probe, GPT2_MAGIC, 8u) == 0) {
        if (kind == 1) {
            set_err("expected v1 .gpt, got v2 .gpt2");
            return NULL;
        }
        return open_v2(handle, size, id);
    }

    if (want_probe < 8u || memcmp(probe, BUILD_MAGIC, 8u) != 0) {
        set_err("not a .gpt or .gpt2 file");
        return NULL;
    }
    if (kind == 2) {
        set_err("expected v2 .gpt2, got v1 .gpt");
        return NULL;
    }
    if (size > GPSW_V1_MAX_BYTES) {
        set_err("v1 .gpt exceeds 512 MiB browser limit; convert to .gpt2");
        return NULL;
    }
    struct gpsw_ds *ds = new_ds(id);
    if (ds == NULL)
        return NULL;
    ds->v1_buf = malloc(size == 0u ? 1u : (size_t)size);
    if (ds->v1_buf == NULL) {
        free(ds);
        set_err("out of memory loading v1 .gpt");
        return NULL;
    }
    if (size > 0u && read_exact_handle(handle, ds->v1_buf, (size_t)size, 0u) != 0) {
        free(ds->v1_buf);
        free(ds);
        set_err("read error loading v1 .gpt");
        return NULL;
    }
    enum tilefile_status st = tilefile_check(ds->v1_buf, (size_t)size, &ds->tf);
    if (st != TILEFILE_OK) {
        free(ds->v1_buf);
        free(ds);
        set_err("invalid v1 .gpt file (status=%d)", (int)st);
        return NULL;
    }
    return ds;
}

int gpsw_manifest_filenames(const unsigned char *man_buf, uint32_t man_len)
{
    clear_out();
    struct manifest_wire w;
    char err[192];
    if (manifest_parse_buf(man_buf, (size_t)man_len, &w, err, sizeof err) != 0) {
        set_err("%s", err[0] != '\0' ? err : "invalid .gpsm manifest");
        return GPSW_E_CORRUPT;
    }
    struct text t = {0};
    text_add(&t, "[");
    for (uint32_t i = 0u; i < w.file_count; i++)
        text_add(&t, "%s\"%s\"", i > 0u ? "," : "", w.entries[i].filename);
    text_add(&t, "]");
    return commit_text(&t);
}

static struct gpsw_ds *open_manifest(const unsigned char *man_buf, uint32_t man_len, const int *handles,
                                     const uint64_t *sizes, uint32_t file_count, const char *id)
{
    tilefile_clear_error();
    if (!valid_id(id) || man_buf == NULL || handles == NULL || sizes == NULL || file_count == 0u ||
        file_count > MANIFEST_MAX_FILES) {
        set_err("invalid manifest open arguments");
        return NULL;
    }
    if (ensure_render_fp() != 0) {
        set_err("out of memory computing render fingerprint");
        return NULL;
    }
    struct manifest *man = NULL;
    char err[192] = "";
    if (manifest_open_handles(man_buf, (size_t)man_len, handles, sizes, file_count, NULL, &man, err, sizeof err) !=
        0) {
        set_err("%s", err[0] != '\0' ? err : "failed to open manifest");
        return NULL;
    }
    struct gpsw_ds *ds = new_ds(id);
    if (ds == NULL) {
        manifest_close(man);
        return NULL;
    }
    ds->man = man;
    ds->fp1 = man->fp1;
    ds->fp2 = man->fp2;
    compute_vtag(ds->fp1, ds->fp2, ds->v_tag);
    return with_cache(ds);
}

struct gpsw_ds *gpsw_open_manifest(const unsigned char *man_buf, uint32_t man_len, const int *handles,
                                   const uint64_t *sizes, uint32_t file_count, const char *id)
{
    start(NULL);
    return open_manifest(man_buf, man_len, handles, sizes, file_count, id);
}

static void close_zones(struct zone_set *z)
{
    for (uint32_t i = 0u; i < z->files; i++)
        ztable_close(z->table[i]);
    remote_set_free(z->remote);
    free(z);
}

void gpsw_close(struct gpsw_ds *ds)
{
    pixels_forget(ds);
    if (ds == NULL)
        return;
    for (struct zone_set *z = ds->zones, *next; z != NULL; z = next) {
        next = z->next;
        close_zones(z);
    }
    if (ds->man != NULL)
        manifest_close(ds->man);
    else
        tilefile_close(&ds->tf);
    remote_set_free(ds->remote);
    free(ds->v1_buf);
    free(ds);
}

/* ---- Datasets on a server (step 45). The host asks a question as often as it takes: gpsw_remote_begin(), the question, and if
 * something was missing, it fetches what gps_have() and gps_read() were asked for and does it again. ---- */

void gpsw_remote_begin(void)
{
    remote_run++;
    remote_missing = remote_damaged = 0u;
    remote_enough = 0;
}

uint32_t gpsw_remote_missing(void)
{
    return remote_missing;
}

int gpsw_remote_damaged(void)
{
    return remote_damaged != 0u;
}

/* What the start of a sidecar says (at least 512 bytes): how much of it gpsw_open_remote() needs, and where the manifest is, which
 * names the files to open. */
int gpsw_remote_info(const unsigned char *buf, uint32_t len)
{
    clear_out();
    struct remote_header h;
    char err[96] = "";
    if (buf == NULL || remote_parse_header(buf, len, &h, err, sizeof err) != 0) {
        set_err("%s", err[0] != '\0' ? err : "empty sidecar");
        return GPSW_E_CORRUPT;
    }
    struct text t = {0};
    text_add(&t, "{\"root_end\":%" PRIu64 ",\"bytes\":%" PRIu64 ",\"parent_bytes\":%" PRIu64 ",\"manifest_at\":%" PRIu64
                 ",\"manifest_bytes\":%" PRIu64 "}",
             h.page.off, h.size, h.parent_size, h.mani.off, h.mani.bytes);
    return commit_text(&t);
}

/* Opens a dataset on a server: `side` is the handle of its sidecar, whose first len bytes are in buf. head: the first bytes of
 * the .gpt2 or .gpsm itself, at least 512. handles: its files, in the manifest's order. size: of the .gpt2. Without a sidecar
 * (len 0), head has to be all of a .gpsm, and whole indexes are read: it returns NULL until they are here. */
struct gpsw_ds *gpsw_open_remote(const unsigned char *buf, uint32_t len, int side, const unsigned char *head, uint32_t head_len,
                                 const int *handles, uint32_t files, uint64_t size, const char *id)
{
    clear_out();
    tilefile_clear_error();
    if (!valid_id(id) || handles == NULL || files == 0u || files > MANIFEST_MAX_FILES || (len != 0u && buf == NULL) ||
        head == NULL || head_len < REMOTE_HEADER_BYTES) {
        set_err("invalid open arguments");
        return NULL;
    }
    if (ensure_render_fp() != 0) {
        set_err("out of memory computing render fingerprint");
        return NULL;
    }
    struct remote_header h = {0};
    char err[192] = "";
    struct remote_set *set = NULL;
    const unsigned char *man = memcmp(head, MANIFEST_MAGIC, 8) == 0 ? head : NULL;
    uint64_t man_len = man != NULL ? head_len : 0u;
    if (len == 0u) {
        set = remote_set_plain(handles, files);
    } else if (remote_parse_header(buf, len, &h, err, sizeof err) == 0) {
        set = remote_set_new(buf, len, side, head, handles, files, err, sizeof err);
        man = h.mani.bytes != 0u ? buf + h.mani.off : NULL;
        man_len = h.mani.bytes;
    }
    if (set == NULL) {
        set_err("%s", err[0] != '\0' ? err : "out of memory");
        return NULL;
    }
    struct gpsw_ds *ds = NULL;
    if (man != NULL) {
        struct manifest_wire w;
        uint64_t sizes[MANIFEST_MAX_FILES];
        if (manifest_parse_buf(man, (size_t)man_len, &w, err, sizeof err) != 0) {
            set_err("%s", err);
        } else {
            size = 0u; /* the manifest's own sum is without its rollup */
            for (uint32_t i = 0u; i < files; i++) {
                sizes[i] = w.entries[i].file_size;
                size += sizes[i];
            }
            ds = open_manifest(man, (uint32_t)man_len, handles, sizes, files, id);
        }
    } else if (files == 1u) {
        ds = open_v2(handles[0], size, id);
    } else {
        set_err("there is no manifest");
    }
    if (ds != NULL && len != 0u &&
        (ds->fp1 != h.fp1 || ds->fp2 != h.fp2 || size != h.parent_size ||
         (ds->man != NULL ? ds->man->header.count : ds->tf.header.count) != h.count)) {
        gpsw_close(ds);
        ds = NULL;
        set_err("the sidecar belongs to another file");
    }
    if (ds != NULL && remote_noted() != 0u) { /* what was read of its index is partly made up */
        gpsw_close(ds);
        ds = NULL;
        set_err("not all of its index is here yet");
    }
    if (ds == NULL)
        remote_set_free(set);
    else
        ds->remote = set;
    return ds;
}

int gpsw_is_bad(const struct gpsw_ds *ds)
{
    if (ds == NULL)
        return 1;
    if (ds->corrupt)
        return 1;
    if (ds->mutated)
        return 2;
    return 0;
}

void gpsw_latch_mutated(struct gpsw_ds *ds)
{
    if (ds != NULL)
        ds->mutated = 1;
}

int gpsw_verify_handle(int handle, uint64_t size)
{
    start(NULL);
    tilefile_clear_error();
    if (handle < 0) {
        set_err("invalid handle");
        return GPSW_E_BAD_ARG;
    }
    struct verify_result vr;
    enum verify_status st = tilefile_verify_fd(handle, size, &vr);
    if (st != VERIFY_OK) {
        set_err("%s: %s", vr.section[0] != '\0' ? vr.section : "file",
                vr.message[0] != '\0' ? vr.message : "verification failed");
        return st == VERIFY_NO_MEMORY ? GPSW_E_NOMEM : st == VERIFY_IO_ERROR ? GPSW_E_IO : GPSW_E_CORRUPT;
    }
    struct text t = {0};
    text_add(&t, "{\"status\":\"ok\",\"format\":%d,\"points\":%" PRIu64 ",\"bytes\":%" PRIu64
                 ",\"superblocks\":%" PRIu64 ",\"pyramid_tiles\":%" PRIu64 ",\"has_time\":%s}",
             vr.format, vr.count, vr.file_size, vr.superblocks, vr.pyramid_tiles, vr.has_time ? "true" : "false");
    return commit_text(&t);
}

int gpsw_verify_counts_wire(const unsigned char *buf, uint32_t len, int return_cells)
{
    clear_out();
    if (buf == NULL || len == 0u) {
        set_err("empty counts wire buffer");
        return GPSW_E_BAD_ARG;
    }
    struct countswire_header hdr;
    uint64_t *cells = NULL;
    if (return_cells) {
        cells = malloc(COUNTSWIRE_PIXELS * sizeof *cells);
        if (cells == NULL) {
            set_err("out of memory");
            return GPSW_E_NOMEM;
        }
    }
    int rc = counts_wire_decode(buf, (size_t)len, &hdr, cells);
    if (rc != 0) {
        free(cells);
        set_err(rc == -2 ? "out of memory" : "invalid GPSCNT1 wire payload");
        return rc == -2 ? GPSW_E_NOMEM : GPSW_E_CORRUPT;
    }
    g_out_u64[0] = hdr.points;
    g_out_u64[1] = hdr.max_cell;
    g_out_u64[2] = ((uint64_t)hdr.z) | ((uint64_t)hdr.codec << 8) | ((uint64_t)hdr.flags << 16) |
                   ((uint64_t)hdr.x << 32);
    g_out_u64[3] = ((uint64_t)hdr.y) | ((uint64_t)hdr.raw_len << 32);
    if (return_cells) {
        /* Return 65,536 little-endian u64 cells (wasm32 is little-endian). */
        g_out_buf = (unsigned char *)cells;
        g_out_len = COUNTSWIRE_PIXELS * (uint32_t)sizeof(uint64_t);
        return GPSW_OK;
    }
    struct text t = {0};
    text_add(&t, "{\"z\":%u,\"x\":%" PRIu32 ",\"y\":%" PRIu32 ",\"codec\":%u,\"flags\":%u,\"t0\":%" PRId64
                 ",\"t1\":%" PRId64 ",\"points\":%" PRIu64 ",\"max_cell\":%" PRIu64 ",\"raw_len\":%" PRIu32
                 ",\"body_len\":%" PRIu32 "}",
             (unsigned)hdr.z, hdr.x, hdr.y, (unsigned)hdr.codec, (unsigned)hdr.flags, hdr.t0, hdr.t1, hdr.points,
             hdr.max_cell, hdr.raw_len, hdr.body_len);
    return commit_text(&t);
}

int gpsw_info_json(const struct gpsw_ds *ds)
{
    start(ds);
    if (ds == NULL) {
        set_err("null dataset handle");
        return GPSW_E_BAD_ARG;
    }
    const struct build_header *h = ds->man != NULL ? &ds->man->header : &ds->tf.header;
    int is_v2 = (ds->man != NULL || ds->tf.format == TILEFILE_FORMAT_V2);
    struct text t = {0};
    text_add(&t, "{\"id\":\"%s\",\"points\":%" PRIu64 ",", ds->id, h->count);
    add_box(&t, "bounds", h->count, h->min_x, h->min_y, h->max_x, h->max_y);
    text_add(&t, ",");
    add_box(&t, "view", h->count, h->view_min_x, h->view_min_y, h->view_max_x, h->view_max_y);
    text_add(&t, ",\"max_zoom\":%d,\"max_pixel\":[", GEO_MAX_ZOOM);
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++)
        text_add(&t, "%" PRIu64 "%s", h->max_pixel_count[z], z < GEO_MAX_ZOOM ? "," : "]");
    text_add(&t, ",\"format\":%d", is_v2 ? 2 : 1);
    if (ds->v_tag[0] != '\0')
        text_add(&t, ",\"v\":\"%s\"", ds->v_tag);
    int64_t tmin = 0, tmax = 0;
    uint32_t tstep = 0u, tbits = 0u;
    int has_t = ds->man != NULL ? (manifest_time_info(ds->man, &tmin, &tmax, &tstep, &tbits) == 0)
                                : (tilefile_time_info(&ds->tf, &tmin, &tmax, &tstep, &tbits) == 0);
    if (has_t && ds->man == NULL) {
        struct gpt2_epoch_slot es;
        if (tilefile_epoch_slot_info(&ds->tf, &es))
            tmin = es.t_data_min_q;
    }
    if (has_t) {
        text_add(&t, ",\"time\":{\"min\":%" PRId64 ",\"max\":%" PRId64 ",\"step\":%" PRIu32 ",\"bits\":%" PRIu32 "}",
                 tmin, tmax, tstep, tbits);
    }
    uint64_t by_time = 0u;
    if (ds->man != NULL) {
        uint64_t sbs = 0u, pyrs = 0u;
        for (uint32_t i = 0u; i < ds->man->seg_count; i++) {
            sbs += tilefile_superblocks(&ds->man->segs[i].tf);
            pyrs += tilefile_pyramid_tiles(&ds->man->segs[i].tf);
            by_time += gpt2_time_order_bytes(ds->man->segs[i].tf.v2);
        }
        text_add(&t,
                 ",\"storage\":{\"bytes\":%" PRIu64 ",\"superblocks\":%" PRIu64 ",\"pyramid_tiles\":%" PRIu64
                 ",\"segments\":%" PRIu32 ",\"generation\":%" PRIu64,
                 ds->man->total_bytes, sbs, pyrs, ds->man->seg_count, ds->man->generation);
        uint32_t covered = 0u;
        const struct manifest_seg *rollup = manifest_rollup(ds->man, &covered);
        if (rollup != NULL)
            text_add(&t, ",\"rollup_segments\":%" PRIu32 ",\"rollup_bytes\":%" PRIu64, covered, rollup->file_size);
    } else if (is_v2) {
        text_add(&t, ",\"storage\":{\"bytes\":%" PRIu64 ",\"superblocks\":%" PRIu64 ",\"pyramid_tiles\":%" PRIu64,
                 ds->tf.size, tilefile_superblocks(&ds->tf), tilefile_pyramid_tiles(&ds->tf));
        by_time = gpt2_time_order_bytes(ds->tf.v2);
    }
    if (by_time != 0u)
        text_add(&t, ",\"by_time_bytes\":%" PRIu64, by_time);
    text_add(&t, is_v2 ? "}}" : "}");
    return commit_text(&t);
}

int gpsw_tilejson(const struct gpsw_ds *ds, const char *scheme, const char *host)
{
    start(ds);
    int hrc = check_healthy(ds);
    if (hrc != GPSW_OK)
        return hrc;
    if (scheme == NULL || (strcmp(scheme, "http") != 0 && strcmp(scheme, "https") != 0) || !valid_host(host)) {
        set_err("invalid scheme or host");
        return GPSW_E_BAD_ARG;
    }
    const struct build_header *h = ds->man != NULL ? &ds->man->header : &ds->tf.header;
    int is_v2 = (ds->man != NULL || ds->tf.format == TILEFILE_FORMAT_V2);
    int has_v = (ds->v_tag[0] != '\0');
    struct text t = {0};
    text_add(&t, "{\"tilejson\":\"3.0.0\",\"name\":\"%s\",\"scheme\":\"xyz\",\"tiles\":[\"%s://%s/tiles/%s/{z}/{x}/{y}.png",
             ds->id, scheme, host, ds->id);
    if (has_v)
        text_add(&t, "?v=%s", ds->v_tag);
    text_add(&t, "\"],\"minzoom\":0,\"maxzoom\":%d", GEO_MAX_ZOOM);
    if (h->count == 0u) {
        text_add(&t, ",\"bounds\":[-180,-85.05112877980659,180,85.05112877980659],\"center\":[0,0,0]");
    } else {
        text_add(&t, ",\"bounds\":[%.6f,%.6f,%.6f,%.6f]", geo_lon(h->min_x), geo_lat(h->max_y), geo_lon(h->max_x),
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
        text_add(&t, ",\"center\":[%.6f,%.6f,%u]", geo_lon(cx), geo_lat(cy), cz);
    }
    text_add(&t, ",\"gpstiles\":{\"format\":%d", is_v2 ? 2 : 1);
    if (has_v)
        text_add(&t, ",\"v\":\"%s\"", ds->v_tag);
    text_add(&t, ",\"counts\":\"%s://%s/tiles/%s/{z}/{x}/{y}.counts", scheme, host, ds->id);
    if (has_v)
        text_add(&t, "?v=%s", ds->v_tag);
    text_add(&t, "\",\"max_pixel_count\":[");
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++)
        text_add(&t, "%" PRIu64 "%s", h->max_pixel_count[z], z < GEO_MAX_ZOOM ? "," : "]");
    int64_t tmin = 0, tmax = 0;
    uint32_t tstep = 0u, tbits = 0u;
    int has_t = ds->man != NULL ? (manifest_time_info(ds->man, &tmin, &tmax, &tstep, &tbits) == 0)
                                : (tilefile_time_info(&ds->tf, &tmin, &tmax, &tstep, &tbits) == 0);
    if (has_t && ds->man == NULL) {
        struct gpt2_epoch_slot es;
        if (tilefile_epoch_slot_info(&ds->tf, &es))
            tmin = es.t_data_min_q;
    }
    if (has_t) {
        text_add(&t, ",\"time\":{\"min\":%" PRId64 ",\"max\":%" PRId64 ",\"step\":%" PRIu32 ",\"bits\":%" PRIu32 "}",
                 tmin, tmax, tstep, tbits);
    }
    text_add(&t, "}}\n");
    return commit_text(&t);
}

static int count_tile(void *owner, unsigned z, uint32_t x, uint32_t y, int has_time, int64_t t0, int64_t t1,
                      uint64_t counts[RENDER_PIXELS], uint64_t *points)
{
    const struct gpsw_ds *ds = owner;
    if (ds->man != NULL)
        return has_time ? manifest_tile_counts_time(ds->man, z, x, y, t0, t1, counts, points)
                        : manifest_tile_counts(ds->man, z, x, y, counts, points);
    if (has_time)
        return tilefile_tile_counts_time(&ds->tf, z, x, y, t0, t1, counts, points);
    if (ds->tf.format == TILEFILE_FORMAT_V2)
        return tilefile_tile_counts_v2(&ds->tf, z, x, y, counts, points);
    area_v1_tile_counts(&ds->tf, z, x, y, counts, points);
    return 0;
}

static struct pixels_source source_of(struct gpsw_ds *ds)
{
    return (struct pixels_source){.owner = ds, .tile = count_tile};
}

/* Of a dataset on a server, the last tiles are kept: their pixels also answer what else the page asks about its view. */
static int tile_points(struct gpsw_ds *ds, unsigned z, uint32_t x, uint32_t y, int has_time, int64_t t0, int64_t t1,
                       uint64_t counts[RENDER_PIXELS], uint64_t *points)
{
    const struct pixels_source from = source_of(ds);
    return ds->remote != NULL ? pixels_tile(&from, z, x, y, has_time, t0, t1, counts, points)
                              : count_tile(ds, z, x, y, has_time, t0, t1, counts, points);
}

static int area_code(int rc)
{
    return rc == 0 ? AREA_OK : rc == -2 ? AREA_NO_MEMORY : rc == -4 ? AREA_IO_ERROR : AREA_DATA_ERROR;
}

static int count_box(void *owner, const struct area_box *box, int has_time, int64_t t0, int64_t t1, uint64_t *found)
{
    struct gpsw_ds *ds = owner;
    if (ds->remote != NULL) {
        const struct pixels_source from = source_of(ds);
        int err = 0;
        const int done = pixels_count(&from, box, has_time, t0, t1, found, &err);
        if (done != 0)
            return done > 0 ? AREA_OK : area_code(err);
    }
    return ds->man != NULL ? manifest_area_count(ds->man, box, has_time, t0, t1, found)
           : has_time      ? area_count_checked_time(&ds->tf, box, t0, t1, found, NULL)
                           : area_count_checked(&ds->tf, box, found, NULL);
}

static int hotspot_tile(void *owner, unsigned z, uint32_t x, uint32_t y, int has_time, int64_t t0, int64_t t1,
                        uint64_t counts[RENDER_PIXELS])
{
    uint64_t points = 0u;
    return area_code(tile_points(owner, z, x, y, has_time, t0, t1, counts, &points));
}

int gpsw_tile_png(struct gpsw_ds *ds, unsigned z, uint32_t x, uint32_t y, int has_time, int64_t t0, int64_t t1,
                  int has_diff, int64_t t0b, int64_t t1b, uint64_t max_override)
{
    start(ds);
    tilefile_clear_error();
    tilefile_explain_reset();
    int hrc = check_healthy(ds);
    if (hrc != GPSW_OK)
        return hrc;
    if (z > GEO_MAX_ZOOM || ((uint64_t)x >> z) != 0u || ((uint64_t)y >> z) != 0u) {
        set_err("no such tile");
        return GPSW_E_BAD_TILE;
    }
    if (has_diff && !has_time) {
        set_err("t0b and t1b require t0 and t1");
        return GPSW_E_BAD_ARG;
    }
    if ((has_time || has_diff) && ds->man == NULL && !tilefile_has_time(&ds->tf)) {
        set_err("dataset has no time index");
        return GPSW_E_BAD_ARG;
    }
    if (has_time && t0 > t1) {
        set_err("t0 must be <= t1");
        return GPSW_E_BAD_ARG;
    }
    if (has_diff && t0b > t1b) {
        set_err("t0b must be <= t1b");
        return GPSW_E_BAD_ARG;
    }

    if (has_diff) {
        int owned_a = 0;
        uint64_t *counts_a = tilefile_counts_acquire(&owned_a);
        uint64_t *counts_b = malloc(RENDER_PIXELS * sizeof *counts_b);
        if (counts_a == NULL || counts_b == NULL) {
            free(counts_b);
            tilefile_counts_release(counts_a, owned_a);
            set_err("out of memory");
            return GPSW_E_NOMEM;
        }
        uint64_t pts_a = 0u, pts_b = 0u;
        int rca = tile_points(ds, z, x, y, 1, t0, t1, counts_a, &pts_a);
        int rcb = rca != 0 ? rca : tile_points(ds, z, x, y, 1, t0b, t1b, counts_b, &pts_b);
        if (rca != 0 || rcb != 0) {
            free(counts_b);
            tilefile_counts_release(counts_a, owned_a);
            return latch_tilefile_rc(ds, rca != 0 ? rca : rcb);
        }
        uint64_t scale = max_override > 0u ? max_override
                         : ds->man != NULL ? ds->man->header.max_pixel_count[z]
                                           : ds->tf.header.max_pixel_count[z];
        unsigned char *png = NULL;
        size_t sz = 0u;
        int prc = area_render_diff_png(counts_a, counts_b, scale, &png, &sz);
        free(counts_b);
        tilefile_counts_release(counts_a, owned_a);
        if (prc != 0 || png == NULL || sz > (size_t)UINT32_MAX) {
            free(png);
            set_err("out of memory");
            return GPSW_E_NOMEM;
        }
        g_out_buf = png;
        g_out_len = (uint32_t)sz;
        g_out_u64[0] = pts_b;
        g_out_u64[1] = pts_a;
        g_out_u64[2] = pts_b;
        return GPSW_OK;
    }

    unsigned char *png = NULL;
    size_t sz = 0u;
    uint64_t points = 0u;
    int rrc = RENDER_OK;
    if (ds->man != NULL || ds->remote != NULL) {
        int owned = 0;
        uint64_t *counts = tilefile_counts_acquire(&owned);
        if (counts == NULL) {
            set_err("out of memory");
            return GPSW_E_NOMEM;
        }
        int crc = tile_points(ds, z, x, y, has_time, t0, t1, counts, &points);
        if (crc != 0) {
            tilefile_counts_release(counts, owned);
            return latch_tilefile_rc(ds, crc);
        }
        uint64_t scale = max_override > 0u ? max_override
                         : ds->man != NULL ? ds->man->header.max_pixel_count[z]
                                           : ds->tf.header.max_pixel_count[z];
        if (render_png(counts, scale, &png, &sz) != 0)
            rrc = RENDER_NO_MEMORY;
        tilefile_counts_release(counts, owned);
    } else {
        rrc = has_time ? render_tile_time_max(&ds->tf, z, x, y, t0, t1, max_override, &png, &sz, &points)
                       : render_tile_max(&ds->tf, z, x, y, max_override, &png, &sz, &points);
    }
    if (rrc != RENDER_OK) {
        free(png);
        if (rrc == RENDER_BAD_TILE) {
            set_err("no such tile");
            return GPSW_E_BAD_TILE;
        }
        return latch_tilefile_rc(ds, rrc);
    }
    if (png == NULL || sz > (size_t)UINT32_MAX) {
        free(png);
        set_err("out of memory");
        return GPSW_E_NOMEM;
    }
    g_out_buf = png;
    g_out_len = (uint32_t)sz;
    g_out_u64[0] = points;
    return GPSW_OK;
}

int gpsw_tile_counts(struct gpsw_ds *ds, unsigned z, uint32_t x, uint32_t y, int has_time, int64_t t0, int64_t t1)
{
    start(ds);
    tilefile_clear_error();
    tilefile_explain_reset();
    int hrc = check_healthy(ds);
    if (hrc != GPSW_OK)
        return hrc;
    if (z > GEO_MAX_ZOOM || ((uint64_t)x >> z) != 0u || ((uint64_t)y >> z) != 0u) {
        set_err("no such tile");
        return GPSW_E_BAD_TILE;
    }
    if (has_time && ds->man == NULL && !tilefile_has_time(&ds->tf)) {
        set_err("dataset has no time index");
        return GPSW_E_BAD_ARG;
    }
    if (has_time && t0 > t1) {
        set_err("t0 must be <= t1");
        return GPSW_E_BAD_ARG;
    }
    int owned = 0;
    uint64_t *counts = tilefile_counts_acquire(&owned);
    if (counts == NULL) {
        set_err("out of memory");
        return GPSW_E_NOMEM;
    }
    uint64_t points = 0u;
    int crc = tile_points(ds, z, x, y, has_time, t0, t1, counts, &points);
    if (crc != 0) {
        tilefile_counts_release(counts, owned);
        return latch_tilefile_rc(ds, crc);
    }
    unsigned char *body = NULL;
    size_t sz = 0u;
    int erc = counts_wire_encode(counts, z, x, y, has_time, has_time ? t0 : 0, has_time ? t1 : 0, &body, &sz);
    tilefile_counts_release(counts, owned);
    if (erc != 0 || body == NULL || sz > (size_t)UINT32_MAX) {
        free(body);
        set_err(erc == -2 ? "out of memory" : "counts encode error");
        return erc == -2 ? GPSW_E_NOMEM : GPSW_E_CORRUPT;
    }
    g_out_buf = body;
    g_out_len = (uint32_t)sz;
    g_out_u64[0] = points;
    return GPSW_OK;
}

int gpsw_tile_etag(const struct gpsw_ds *ds, unsigned fmt, unsigned z, uint32_t x, uint32_t y, int has_time, int64_t t0,
                   int64_t t1, int has_max, uint64_t max_scale)
{
    start(ds);
    int hrc = check_healthy(ds);
    if (hrc != GPSW_OK)
        return hrc;
    if (ds->man == NULL && ds->tf.format != TILEFILE_FORMAT_V2)
        return GPSW_E_BAD_ARG;
    char etag[GPSW_ETAG_SIZE];
    compute_tile_etag(ds, fmt, z, x, y, has_time, t0, t1, has_max, max_scale, etag);
    struct text t = {0};
    text_add(&t, "%s", etag);
    return commit_text(&t);
}

static int count_json(const struct gpsw_ds *ds, uint64_t found)
{
    struct text t = {0};
    text_add(&t, "{\"id\":\"%s\",\"count\":%" PRIu64 "}\n", ds->id, found);
    g_out_u64[0] = found;
    return commit_text(&t);
}

int gpsw_count(struct gpsw_ds *ds, const char *bbox_str, int has_time, int64_t t0, int64_t t1)
{
    start(ds);
    tilefile_clear_error();
    tilefile_explain_reset();
    int hrc = check_healthy(ds);
    if (hrc != GPSW_OK)
        return hrc;
    if (has_time && ((ds->man == NULL && !tilefile_has_time(&ds->tf)) || t0 > t1)) {
        set_err((ds->man == NULL && !tilefile_has_time(&ds->tf)) ? "dataset has no time index" : "t0 must be <= t1");
        return GPSW_E_BAD_ARG;
    }
    struct area_box box;
    const char *why = "bad bbox";
    if (bbox_str == NULL || area_parse_bbox(bbox_str, &box, &why) != 0) {
        set_err("%s", why);
        return GPSW_E_BAD_ARG;
    }
    uint64_t found = 0u;
    int arc = count_box(ds, &box, has_time, t0, t1, &found);
    if (arc != AREA_OK)
        return latch_area_rc(ds, arc);
    return count_json(ds, found);
}

static int histogram_json(const struct gpsw_ds *ds, const struct area_histogram *hist)
{
    struct text t = {0};
    text_add(&t,
             "{\"id\":\"%s\",\"requested_bins\":%" PRIu32 ",\"bins\":%" PRIu32 ",\"active_bins\":%" PRIu32
             ",\"t_epoch\":%" PRId64 ",\"t_step\":%" PRIu32 ",\"t_max\":%" PRId64 ",\"max_bucket\":%" PRIu64
             ",\"bin_buckets\":%" PRIu64 ",\"bin_seconds\":%" PRIu64 ",\"total\":%" PRIu64 ",\"counts\":[",
             ds->id, hist->requested_bins, hist->bins, hist->active_bins, hist->t_epoch, hist->t_step, hist->t_max,
             hist->max_bucket, hist->bin_buckets, hist->bin_seconds, hist->total);
    for (uint32_t j = 0u; j < hist->bins; j++)
        text_add(&t, "%s%" PRIu64, j > 0u ? "," : "", hist->counts[j]);
    text_add(&t, "]}\n");
    g_out_u64[0] = hist->total;
    return commit_text(&t);
}

int gpsw_histogram(struct gpsw_ds *ds, const char *bbox_str, uint32_t bins)
{
    start(ds);
    tilefile_clear_error();
    tilefile_explain_reset();
    int hrc = check_healthy(ds);
    if (hrc != GPSW_OK)
        return hrc;
    if (ds->man == NULL && !tilefile_has_time(&ds->tf)) {
        set_err("dataset has no time index");
        return GPSW_E_BAD_ARG;
    }
    if (bins != 64u && bins != 128u && bins != 256u) {
        set_err("bins must be 64, 128, or 256");
        return GPSW_E_BAD_ARG;
    }
    struct area_box box;
    const char *why = "bad bbox";
    if (bbox_str == NULL || area_parse_bbox(bbox_str, &box, &why) != 0) {
        set_err("%s", why);
        return GPSW_E_BAD_ARG;
    }
    struct area_histogram hist;
    int arc;
    if (ds->remote != NULL && ds->remote->hist != NULL && box.x0 == 0u && box.y0 == 0u && box.x1 == UINT32_MAX && box.y1 == UINT32_MAX) {
        /* The whole world: to count it would take most of the time index, so the sidecar has it. */
        arc = ds->man != NULL ? manifest_histogram_bins(ds->man, bins, &hist) : area_histogram_bins(&ds->tf, bins, &hist);
        hist.total = remote_hist(ds->remote, bins, hist.counts);
    } else {
        arc = ds->man != NULL ? manifest_area_histogram(ds->man, &box, bins, &hist)
                              : area_histogram_checked(&ds->tf, &box, bins, &hist, NULL);
    }
    if (arc != AREA_OK)
        return latch_area_rc(ds, arc);
    return histogram_json(ds, &hist);
}

int gpsw_hotspots(struct gpsw_ds *ds, const char *bbox_str, int has_time, int64_t t0, int64_t t1, int has_diff,
                  int64_t t0b, int64_t t1b, uint32_t max_k)
{
    start(ds);
    tilefile_clear_error();
    tilefile_explain_reset();
    int hrc = check_healthy(ds);
    if (hrc != GPSW_OK)
        return hrc;
    if (max_k < 1u || max_k > AREA_HOTSPOTS_MAX) {
        set_err("k must be an integer from 1 to 8");
        return GPSW_E_BAD_ARG;
    }
    if (has_diff && !has_time) {
        set_err("t0b and t1b require t0 and t1");
        return GPSW_E_BAD_ARG;
    }
    if ((has_time || has_diff) && ds->man == NULL && !tilefile_has_time(&ds->tf)) {
        set_err("dataset has no time index");
        return GPSW_E_BAD_ARG;
    }
    if ((has_time && t0 > t1) || (has_diff && t0b > t1b)) {
        set_err("t0 must be <= t1");
        return GPSW_E_BAD_ARG;
    }
    struct area_box box = {.x0 = 0u,
                           .y0 = 0u,
                           .x1 = UINT32_MAX,
                           .y1 = UINT32_MAX,
                           .west = -180.0,
                           .south = -GEO_MAX_LAT,
                           .east = 180.0,
                           .north = GEO_MAX_LAT};
    if (bbox_str != NULL && bbox_str[0] != '\0') {
        const char *why = "bad bbox";
        if (area_parse_bbox(bbox_str, &box, &why) != 0) {
            set_err("%s", why);
            return GPSW_E_BAD_ARG;
        }
    }
    struct area_hotspots_result res;
    const struct area_hotspot_ops ops = {.tile_counts = hotspot_tile, .box_count = count_box, .ctx = ds};
    int arc = ds->remote != NULL
                  ? area_hotspots_with_ops(ds->man != NULL ? ds->man->header.count : ds->tf.header.count,
                                           ds->man != NULL || tilefile_has_time(&ds->tf), &box, has_time, t0, t1, has_diff, t0b,
                                           t1b, max_k, &ops, &res)
              : ds->man != NULL
                  ? manifest_area_hotspots(ds->man, &box, has_time, t0, t1, has_diff, t0b, t1b, max_k, &res)
                  : area_hotspots_checked(&ds->tf, &box, has_time, t0, t1, has_diff, t0b, t1b, max_k, &res);
    if (arc != AREA_OK)
        return latch_area_rc(ds, arc);
    struct text t = {0};
    text_add(&t, "{\"id\":\"%s\",\"mode\":\"%s\",\"eval_zoom\":%u,\"hotspots\":[", ds->id,
             has_diff ? "diff" : "hotspots", res.eval_zoom);
    uint32_t emitted = 0u;
    if (!has_diff) {
        for (uint32_t j = 0u; j < res.count; j++) {
            const struct area_hotspot *h = &res.items[j];
            text_add(&t,
                     "%s{\"lon\":%.9f,\"lat\":%.9f,\"zoom\":%u,\"zoom_suggest\":%u,\"count\":%" PRIu64
                     ",\"count_a\":%" PRIu64 ",\"count_b\":%" PRIu64 ",\"delta\":%" PRId64
                     ",\"bbox\":[%.9f,%.9f,%.9f,%.9f]}",
                     emitted++ > 0u ? "," : "", h->lon, h->lat, h->zoom, h->zoom_suggest, h->count, h->count_a,
                     h->count_b, h->delta, h->west, h->south, h->east, h->north);
        }
    }
    text_add(&t, "],\"surges\":[");
    emitted = 0u;
    for (uint32_t j = 0u; j < res.count; j++) {
        const struct area_hotspot *h = &res.items[j];
        if (h->kind != 1)
            continue;
        text_add(&t,
                 "%s{\"lon\":%.9f,\"lat\":%.9f,\"zoom\":%u,\"zoom_suggest\":%u,\"count\":%" PRIu64
                 ",\"count_a\":%" PRIu64 ",\"count_b\":%" PRIu64 ",\"delta\":%" PRId64
                 ",\"bbox\":[%.9f,%.9f,%.9f,%.9f]}",
                 emitted++ > 0u ? "," : "", h->lon, h->lat, h->zoom, h->zoom_suggest, h->count, h->count_a, h->count_b,
                 h->delta, h->west, h->south, h->east, h->north);
    }
    text_add(&t, "],\"drops\":[");
    emitted = 0u;
    for (uint32_t j = 0u; j < res.count; j++) {
        const struct area_hotspot *h = &res.items[j];
        if (h->kind != -1)
            continue;
        text_add(&t,
                 "%s{\"lon\":%.9f,\"lat\":%.9f,\"zoom\":%u,\"zoom_suggest\":%u,\"count\":%" PRIu64
                 ",\"count_a\":%" PRIu64 ",\"count_b\":%" PRIu64 ",\"delta\":%" PRId64
                 ",\"bbox\":[%.9f,%.9f,%.9f,%.9f]}",
                 emitted++ > 0u ? "," : "", h->lon, h->lat, h->zoom, h->zoom_suggest, h->count, h->count_a, h->count_b,
                 h->delta, h->west, h->south, h->east, h->north);
    }
    text_add(&t, "]}\n");
    return commit_text(&t);
}

static int bad_poly(enum area_status st, const char *why)
{
    set_err("%s", why != NULL ? why : "invalid polygon");
    return st == AREA_LIMIT ? GPSW_E_LIMIT : GPSW_E_BAD_ARG;
}

/* Checks a box without reading any points: a bad one comes before a stale snapshot. */
int gpsw_validate_bbox(const char *s)
{
    clear_out();
    const char *why = NULL;
    struct area_box box;
    if (s == NULL || area_parse_bbox(s, &box, &why) != 0) {
        set_err("%s", why != NULL ? why : "bad bbox");
        return GPSW_E_BAD_ARG;
    }
    return GPSW_OK;
}

static int poly_csv(struct gpsw_ds *ds, const struct area_poly_result *res, const struct manifest_poly_result *man,
                    int include_time, int headers_only)
{
    g_out_u64[0] = ds->man != NULL ? man->total : res->total;
    uint32_t rows = ds->man != NULL ? man->nrows : res->nrows;
    g_out_u64[1] = rows;
    if (headers_only)
        return GPSW_OK;

    /* Polygon points are not clamped to the input vertices when rounded to degrees. */
    const struct area_box world = {.west = -180, .east = 180, .south = -GEO_MAX_LAT, .north = GEO_MAX_LAT};
    struct text t = {0};
    struct csv_ctx ctx = {.out = &t, .box = &world};
    if (include_time && ds->man == NULL &&
        tilefile_time_info(&ds->tf, &ctx.t_epoch, NULL, &ctx.t_step, NULL) != 0)
        return latch_area_rc(ds, AREA_DATA_ERROR);
    text_add(&t, "%s", include_time ? "lon,lat,time_utc\n" : "lon,lat\n");
    for (uint32_t i = 0; i < rows && !t.failed; i++) {
        int rc;
        if (ds->man != NULL) {
            const struct manifest_poly_row *p = &man->rows[i];
            rc = include_time ? csv_emit_ts(p->x, p->y, p->ts_sec, &ctx) : csv_emit_plain(p->x, p->y, &ctx);
        } else {
            const struct area_poly_row *p = &res->rows[i];
            rc = include_time ? csv_emit_timed(p->x, p->y, p->bucket, &ctx) : csv_emit_plain(p->x, p->y, &ctx);
        }
        if (rc != 0)
            t.failed = 1;
    }
    return commit_text(&t);
}

/* Like area_poly_request, nonzero bins select a histogram and nonzero limit selects export. */
int gpsw_poly(struct gpsw_ds *ds, const char *s, int has_time, int64_t t0, int64_t t1, uint32_t bins,
              uint32_t limit, int include_time, int headers_only)
{
    start(ds);
    tilefile_clear_error();
    tilefile_explain_reset();
    int rc = check_healthy(ds);
    if (rc != GPSW_OK)
        return rc;
    struct area_polygon poly;
    const char *why = NULL;
    enum area_status st = area_parse_poly_msg(s, &poly, &why);
    if (st != AREA_OK)
        return bad_poly(st, why);
    struct area_poly_request req = {.has_time = has_time, .t0 = t0, .t1 = t1, .bins = bins,
                                    .export_rows = limit != 0u, .limit = limit, .include_time = include_time};
    struct area_poly_result res = {0};
    struct manifest_poly_result man = {0};
    st = ds->man != NULL ? manifest_poly_query_limits(ds->man, &poly, &req, NULL, &man, &why)
                         : area_poly_query_limits(&ds->tf, &poly, &req, NULL, &res, &why);
    if (st != AREA_OK)
        rc = st == AREA_BAD_POLY || st == AREA_LIMIT ? bad_poly(st, why) : latch_area_rc(ds, st);
    else if (limit != 0u)
        rc = poly_csv(ds, &res, &man, include_time, headers_only);
    else if (bins != 0u)
        rc = histogram_json(ds, ds->man != NULL ? &man.hist : &res.hist);
    else
        rc = count_json(ds, ds->man != NULL ? man.total : res.total);
    free(man.rows);
    free(res.rows);
    return rc;
}

int gpsw_export_csv(struct gpsw_ds *ds, const char *bbox_str, int has_time, int64_t t0, int64_t t1, uint32_t limit,
                    int include_time)
{
    start(ds);
    tilefile_clear_error();
    tilefile_explain_reset();
    int hrc = check_healthy(ds);
    if (hrc != GPSW_OK)
        return hrc;
    if (limit == 0u || limit > GPSW_MAX_EXPORT) {
        set_err("limit must be between 1 and 1000000");
        return GPSW_E_BAD_ARG;
    }
    if ((has_time || include_time) && ds->man == NULL && !tilefile_has_time(&ds->tf)) {
        set_err("dataset has no time index");
        return GPSW_E_BAD_ARG;
    }
    if (has_time && t0 > t1) {
        set_err("t0 must be <= t1");
        return GPSW_E_BAD_ARG;
    }
    struct area_box box;
    const char *why = "bad bbox";
    if (bbox_str == NULL || area_parse_bbox(bbox_str, &box, &why) != 0) {
        set_err("%s", why);
        return GPSW_E_BAD_ARG;
    }
    uint64_t total = 0u;
    int arc = ds->man != NULL ? manifest_area_count(ds->man, &box, has_time, t0, t1, &total)
              : has_time      ? area_count_checked_time(&ds->tf, &box, t0, t1, &total, NULL)
                              : area_count_checked(&ds->tf, &box, &total, NULL);
    if (arc != AREA_OK)
        return latch_area_rc(ds, arc);
    if (remote_missing != 0u)
        return GPSW_E_IO; /* how many rows to look for isn't known yet */
    uint64_t rows = total < (uint64_t)limit ? total : (uint64_t)limit;

    int64_t t_epoch = 0;
    uint32_t t_step = 0u;
    if (include_time && ds->man == NULL && tilefile_time_info(&ds->tf, &t_epoch, NULL, &t_step, NULL) != 0) {
        ds->corrupt = 1;
        set_err("missing time metadata");
        return GPSW_E_CORRUPT;
    }
    struct text t = {0};
    struct csv_ctx ctx = {.out = &t, .box = &box, .t_epoch = t_epoch, .t_step = t_step};
    enum area_points_status st;
    if (include_time) {
        if (csv_append_bytes(&t, "lon,lat,time_utc\n", 17u) != 0) {
            free(t.data);
            set_err("out of memory");
            return GPSW_E_NOMEM;
        }
        st = ds->man != NULL
                 ? manifest_area_points_export(ds->man, &box, has_time, t0, t1, 1, rows, csv_emit_ts, &ctx, NULL)
                 : area_points_checked_time_bkt(&ds->tf, &box, has_time, t0, t1, rows, csv_emit_timed, &ctx, NULL);
    } else {
        if (csv_append_bytes(&t, "lon,lat\n", 8u) != 0) {
            free(t.data);
            set_err("out of memory");
            return GPSW_E_NOMEM;
        }
        st = ds->man != NULL
                 ? manifest_area_points_export(ds->man, &box, has_time, t0, t1, 0, rows, csv_emit_man_plain, &ctx, NULL)
             : has_time ? area_points_checked_time(&ds->tf, &box, t0, t1, rows, csv_emit_plain, &ctx, NULL)
                        : area_points_checked(&ds->tf, &box, rows, csv_emit_plain, &ctx, NULL);
    }
    if (st < 0) {
        free(t.data);
        int code = st == AREA_POINTS_NO_MEMORY ? AREA_NO_MEMORY
                   : st == AREA_POINTS_IO_ERROR ? AREA_IO_ERROR
                                                : AREA_DATA_ERROR;
        return latch_area_rc(ds, code);
    }
    if (t.failed) {
        free(t.data);
        set_err("export exceeded memory limit");
        return GPSW_E_NOMEM;
    }
    g_out_u64[0] = total;
    g_out_u64[1] = rows;
    return commit_text(&t);
}

int gpsw_explain_json(void)
{
    struct tilefile_explain ex;
    tilefile_explain_get(&ex);
    struct blkcache_stats cs = {0};
    if (cache != NULL)
        blkcache_stats_snapshot(cache, &cs);
    clear_out();
    struct text t = {0};
    text_add(&t, "{\"chunk_reads\":%" PRIu64 ",\"cache_hits\":%" PRIu64 ",\"bytes_crc\":%" PRIu64
                 ",\"ranks\":%" PRIu64 ",\"intervals\":%" PRIu64 ",\"edges\":%" PRIu64 ",\"wm_extracts\":%" PRIu64
                 ",\"cache\":[%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "]}",
             ex.chunk_reads, ex.cache_hits, ex.bytes_crc, ex.ranks, ex.intervals, ex.edges, ex.wm_extracts, cs.used_bytes, cs.capacity_bytes,
             cs.hits, cs.misses);
    return commit_text(&t);
}

/* ---- Zones (step 48). These functions return 0, or the HTTP status of the answer that gpsw_last_error() is. ---- */

/* How many tables a set of zones has: 0 if the dataset can't have any. */
uint32_t gpsw_zone_files(const struct gpsw_ds *ds)
{
    return ds == NULL ? 0u : ds->man != NULL ? ds->man->seg_count : ds->tf.format == TILEFILE_FORMAT_V2;
}

static struct zones_file file_of(const struct gpsw_ds *ds, uint32_t i)
{
    const struct manifest_seg *s = ds->man != NULL ? &ds->man->segs[i] : NULL;
    return s != NULL ? (struct zones_file){s->filename, s->fp1, s->fp2, &s->tf} : (struct zones_file){ds->id, ds->fp1, ds->fp2, &ds->tf};
}

/* Which of the dataset's files this table was made from, from 0 on. -1: none of them, or it isn't a table. */
int gpsw_zone_file(const struct gpsw_ds *ds, int handle, uint64_t size)
{
    start(NULL);
    struct ztable *t = NULL;
    if (ztable_open(handle, size, 0, &t) != ZTABLE_OK)
        return -1;
    int found = -1;
    for (uint32_t i = 0u; i < gpsw_zone_files(ds) && found < 0; i++) {
        const struct zones_file file = file_of(ds, i);
        found = ztable_unfit(t, &file, t) == NULL ? (int)i : -1;
    }
    ztable_close(t);
    return found;
}

/* What is wrong with the i-th table of the set, or NULL. */
static const char *unfit(const struct gpsw_ds *ds, const struct zone_set *z, uint32_t i)
{
    const struct ztable *t = z->table[i], *first = z->table[0] != NULL ? z->table[0] : t;
    for (uint32_t k = 0u; z->remote != NULL && k < ds->remote->zone_sets; k++) {
        const struct remote_zones said = remote_zones_of(ds->remote, k);
        if (strcmp(said.name, z->name) == 0 && (said.fp1 != t->zones.fp1 || said.fp2 != t->zones.fp2 || said.count != t->zones.zones || said.bytes != t->zones_bytes))
            return "was made from other zones than the data's sidecar says: tools/site.py makes that again";
    }
    const struct zones_file file = file_of(ds, i);
    return ztable_unfit(t, &file, first);
}

/* Opens a set of zones, in place of an older one of this name. handles, sizes: a table for each file, in the files' order. sizes NULL: they lie on
 * a server. Then the set can be asked at once, and is to be opened again after each run in which something was missing. After an error
 * gpsw_out_u64(0) says which table it is about. */
int gpsw_zone_open(struct gpsw_ds *ds, const char *name, const int *handles, const uint64_t *sizes)
{
    start(ds);
    const uint32_t files = gpsw_zone_files(ds);
    if (files == 0u || files > MANIFEST_MAX_SEGMENTS || !valid_id(name)) {
        set_err("this dataset can't have zones");
        return 404;
    }
    struct zone_set *z = calloc(1, sizeof *z);
    const char *why = "out of memory";
    int status = 500;
    if (z == NULL)
        goto failed;
    snprintf(z->name, sizeof z->name, "%s", name);
    if (sizes == NULL && (z->remote = remote_set_plain(handles, files)) == NULL)
        goto failed;
    uint32_t absent = 0u;
    for (uint32_t i = 0u; i < files; i++) {
        const enum ztable_status opened = ztable_open(handles[i], sizes != NULL ? sizes[i] : 0u, i == 0u, &z->table[i]);
        z->files = i + 1u;
        g_out_u64[0] = i;
        if (opened == ZTABLE_IO_ERROR && remote_missing != 0u) {
            absent++; /* it will come together with the starts of the others */
            continue;
        }
        why = opened == ZTABLE_OK          ? unfit(ds, z, i)
              : opened == ZTABLE_NOT_ONE   ? "isn't a table that this program can read"
              : opened == ZTABLE_NO_MEMORY ? "out of memory"
                                           : "can't be read";
        status = opened == ZTABLE_OK || opened == ZTABLE_NOT_ONE ? 404 : 500;
        if (why != NULL)
            goto failed;
    }
    why = "isn't here yet";
    if (absent != 0u)
        goto failed;
    struct zone_set **at = &ds->zones;
    while (*at != NULL && strcmp((*at)->name, name) < 0)
        at = &(*at)->next;
    z->next = *at;
    if (*at != NULL && strcmp((*at)->name, name) == 0) {
        z->next = (*at)->next;
        close_zones(*at);
    }
    *at = z;
    return 0;
failed:
    set_err("%s", why);
    if (z != NULL)
        close_zones(z);
    return status;
}

/* All sets of zones: on a server those that the sidecar names, open or not. */
int gpsw_zone_sets(const struct gpsw_ds *ds)
{
    start(ds);
    static const char one[] = "%s{\"name\":\"%s\",\"zv\":\"%016" PRIx64 "%016" PRIx64 "\",\"count\":%" PRIu32 ",\"bytes\":%" PRIu32 "}";
    struct text t = {0};
    const char *comma = "";
    text_add(&t, "{\"id\":\"%s\",\"zones\":[", ds->id);
    for (uint32_t i = 0u; ds->remote != NULL && i < ds->remote->zone_sets; i++, comma = ",") {
        const struct remote_zones z = remote_zones_of(ds->remote, i);
        text_add(&t, one, comma, z.name, z.fp1, z.fp2, z.count, z.bytes);
    }
    for (const struct zone_set *z = ds->remote == NULL ? ds->zones : NULL; z != NULL; z = z->next, comma = ",") {
        const struct ztable *first = z->table[0];
        text_add(&t, one, comma, z->name, first->zones.fp1, first->zones.fp2, first->zones.zones, first->zones_bytes);
    }
    text_add(&t, "]}\n");
    return commit_text(&t) == GPSW_OK ? 0 : 500;
}

/* What a set of zones says. zone: only the one with this id, or NULL. every: see struct zonal_ask. format: 0 JSON, 1 CSV, 2 the .gpzone. */
int gpsw_zonal(struct gpsw_ds *ds, const char *name, const char *zone, int has_time, int64_t t0, int64_t t1, uint64_t every, int format)
{
    start(ds);
    const struct zone_set *z = ds->zones;
    while (z != NULL && strcmp(z->name, name) != 0)
        z = z->next;
    if (z == NULL) {
        set_err("no such zones");
        return 404;
    }
    struct text t = {0};
    const struct zonal_ask ask = {has_time, t0, t1, every, zone, format == 1};
    const enum zonal_status said = format == 2 ? ztable_zones(z->table[0], &t)
                                               : zonal_answer((const struct ztable *const *)z->table, z->files, ds->id, name, &ask, &t);
    int status = 200;
    const char *why = zonal_reason(said, &status);
    if (said == ZONAL_OK)
        return commit_text(&t) == GPSW_OK ? 0 : 500;
    free(t.data);
    set_err("%s", why);
    return status;
}
