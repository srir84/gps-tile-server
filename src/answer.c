/* answer.c: see answer.h. */
#include "answer.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "countswire.h"
#include "geo.h"
#include "gpt2.h"
#include "render.h"
#include "sys.h"
#include "version.h"

#ifndef GPSTILES_VERSION
#define GPSTILES_VERSION "2.3.1-dev"
#endif
#ifndef GPSTILES_RENDER_SRC_HASH
#define GPSTILES_RENDER_SRC_HASH "unknown"
#endif

/* ---- ETags ---- */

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
    uint64_t *counts = sys_calloc(RENDER_PIXELS, sizeof *counts);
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
                          int64_t t1, int has_max, uint64_t max_scale, const char *where, const char *of,
                          char out[SERVER_ETAG_SIZE], uint64_t *h1_out, uint64_t *h2_out)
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
    if (where != NULL)
        hash_tlv(&h1, &h2, 'W', where, strlen(where));
    if (of != NULL && of[0] != '\0')
        hash_tlv(&h1, &h2, 'O', of, strlen(of));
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
                         max_scale, NULL, NULL, out, h1_out, h2_out);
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

/* ---- One version of a dataset ---- */

void source_version(struct source *src)
{
    src->v[0] = '\0';
    if (src->man != NULL) {
        src->fp1 = src->man->fp1;
        src->fp2 = src->man->fp2;
    } else if (tilefile_header_fingerprint(src->file, &src->fp1, &src->fp2) != 0) {
        return;
    }
    server_dataset_vtag(src->fp1, src->fp2, src->render_fp1, src->render_fp2, src->v);
}

int source_tile_tag(const struct source *src, const struct route *r, char etag[SERVER_ETAG_SIZE], uint64_t *h1, uint64_t *h2)
{
    if (src->v[0] == '\0' || r->has_diff)
        return 0;
    server_tile_etag_fmt(src->id, src->fp1, src->fp2, src->render_fp1, src->render_fp2, r->tile_fmt, r->zoom, r->x, r->y, r->has_time, r->t0, r->t1, r->has_max, r->max_scale,
                         r->where, r->of, etag, h1, h2);
    return 1;
}

int source_moved_on(const struct source *src, const struct route *r, char *why, size_t size)
{
    if (!r->has_snapshot || strcmp(src->v, r->v_tag) == 0)
        return 0;
    snprintf(why, size, "the dataset's version is now %s", src->v);
    return 1;
}

static void add_box(struct text *t, const char *name, const uint32_t box[4])
{
    text_add(t, ",\"%s\":[%.6f,%.6f,%.6f,%.6f]", name, geo_lon(box[0]), geo_lat(box[3]), geo_lon(box[2]), geo_lat(box[1]));
}

static void add_max_pixels(struct text *t, const char *name, const struct build_header *h)
{
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++)
        text_add(t, "%s%s%s%" PRIu64, z == 0u ? ",\"" : ",", z == 0u ? name : "", z == 0u ? "\":[" : "", h->max_pixel_count[z]);
    text_add(t, "]");
}

/* `grid` is only there if the times are known to the second: then the first one isn't where its step begins. */
static void add_times_and_columns(struct text *t, const struct source *src)
{
    struct shown_times w;
    if (manifest_shown_times(src->man, src->file, &w) == 0) {
        text_add(t, ",\"time\":{\"min\":%" PRId64 ",\"max\":%" PRId64 ",\"step\":%" PRIu32 ",\"bits\":%" PRIu32, w.min, w.max, w.step, w.bits);
        if (w.seconds)
            text_add(t, ",\"grid\":%" PRId64, w.grid);
        text_add(t, "}");
    }
    measure_columns_json(measure_columns(src->file, src->man), t);
    uint64_t bytes;
    const struct column *const who = measure_tracks(src->file, src->man, &bytes);
    if (who != NULL)
        text_add(t, ",\"tracks\":\"%s\"", who->name);
}

static const struct build_header *header_of(const struct source *src)
{
    return src->man != NULL ? &src->man->header : &src->file->header;
}

static const struct tilefile *file_of(const struct source *src, uint32_t i)
{
    return src->man != NULL ? &src->man->segs[i].tf : src->file;
}

void source_describe(const struct source *src, struct text *t)
{
    const struct manifest *const man = src->man;
    const struct build_header *const h = header_of(src);
    text_add(t, "{\"id\":\"%s\",\"points\":%" PRIu64, src->id, h->count);
    if (h->count == 0u) {
        text_add(t, ",\"bounds\":null,\"view\":null");
    } else {
        add_box(t, "bounds", (const uint32_t[]){h->min_x, h->min_y, h->max_x, h->max_y});
        add_box(t, "view", (const uint32_t[]){h->view_min_x, h->view_min_y, h->view_max_x, h->view_max_y});
    }
    text_add(t, ",\"max_zoom\":%d", GEO_MAX_ZOOM);
    add_max_pixels(t, "max_pixel", h);
    if (src->v[0] == '\0') {
        text_add(t, ",\"format\":1}");
        return;
    }
    text_add(t, ",\"format\":2,\"v\":\"%s\"", src->v);
    add_times_and_columns(t, src);
    uint64_t superblocks = 0u, tiles = 0u, by_time = 0u, tracks;
    for (uint32_t i = 0u; i < (man != NULL ? man->seg_count : 1u); i++) {
        superblocks += tilefile_superblocks(file_of(src, i));
        tiles += tilefile_pyramid_tiles(file_of(src, i));
        by_time += gpt2_time_order_bytes(file_of(src, i)->v2);
    }
    text_add(t, ",\"storage\":{\"bytes\":%" PRIu64 ",\"superblocks\":%" PRIu64 ",\"pyramid_tiles\":%" PRIu64, man != NULL ? man->total_bytes : src->file->size, superblocks, tiles);
    if (man != NULL) {
        uint32_t covered = 0u;
        const struct manifest_seg *const rollup = manifest_rollup(man, &covered);
        text_add(t, ",\"segments\":%" PRIu32 ",\"generation\":%" PRIu64, man->seg_count, man->generation);
        if (rollup != NULL)
            text_add(t, ",\"rollup_segments\":%" PRIu32 ",\"rollup_bytes\":%" PRIu64, covered, rollup->file_size);
    }
    if (by_time != 0u)
        text_add(t, ",\"by_time_bytes\":%" PRIu64, by_time);
    (void)measure_tracks(src->file, man, &tracks);
    if (tracks != 0u)
        text_add(t, ",\"tracks_bytes\":%" PRIu64, tracks);
    text_add(t, "}}");
}

/* The middle of the view, but not beside the points. */
static double middle(uint32_t from, uint32_t to, uint32_t least, uint32_t most)
{
    const double at = from + ((double)to - from) * 0.5;
    return at < least ? least : at > most ? most : at;
}

void source_tilejson(const struct source *src, const char *scheme, const char *host, size_t host_size, struct text *t)
{
    const struct build_header *const h = header_of(src);
    const char *const which = src->v[0] != '\0' ? "?v=" : "";
    text_add(t, "{\"tilejson\":\"3.0.0\",\"name\":\"%s\",\"scheme\":\"xyz\",\"tiles\":[\"%s://%.*s/tiles/%s/{z}/{x}/{y}.png%s%s\"],\"minzoom\":0,\"maxzoom\":%d", src->id, scheme,
        (int)host_size, host, src->id, which, src->v, GEO_MAX_ZOOM);
    if (h->count == 0u) {
        text_add(t, ",\"bounds\":[-180,-85.05112877980659,180,85.05112877980659],\"center\":[0,0,0]");
    } else {
        const uint32_t wide = h->view_max_x - h->view_min_x, high = h->view_max_y - h->view_min_y;
        const uint64_t span = wide > high ? wide : high;
        unsigned zoom = 0u;
        while (zoom < (span == 0u ? 14u : (unsigned)GEO_MAX_ZOOM) && span << (zoom + 1u) <= UINT64_C(1) << 32)
            zoom++;
        add_box(t, "bounds", (const uint32_t[]){h->min_x, h->min_y, h->max_x, h->max_y});
        text_add(t, ",\"center\":[%.6f,%.6f,%u]", geo_lon(middle(h->view_min_x, h->view_max_x, h->min_x, h->max_x)), geo_lat(middle(h->view_min_y, h->view_max_y, h->min_y, h->max_y)),
            zoom);
    }
    text_add(t, ",\"gpstiles\":{\"format\":%d", which[0] != '\0' ? 2 : 1);
    if (which[0] != '\0')
        text_add(t, ",\"v\":\"%s\"", src->v);
    text_add(t, ",\"counts\":\"%s://%.*s/tiles/%s/{z}/{x}/{y}.counts%s%s\"", scheme, (int)host_size, host, src->id, which, src->v);
    add_max_pixels(t, "max_pixel_count", h);
    add_times_and_columns(t, src);
    text_add(t, "}}\n");
}

/* ---- Questions about points ---- */

#ifdef GPSTILES_WASM
#define IS_REMOTE(src) ((src)->remote != NULL)
#else
#define IS_REMOTE(src) 0
#define REMOTE_ASK 1
#define remote_tile(src, ask, counts, points) REMOTE_ASK
#define remote_count(src, ask, points) REMOTE_ASK
#define remote_bins(src, r, h) REMOTE_ASK
#define remote_spots(src, r, spots) REMOTE_ASK
#endif

int answer_status(int rc, const char **why)
{
    if (rc == AREA_LIMIT || rc == AREA_BAD_POLY || rc == MEASURE_WRONG)
        return rc == AREA_LIMIT ? 422 : 400;
    if (rc != AREA_OK)
        *why = rc == AREA_NO_MEMORY ? "out of memory" : rc == AREA_IO_ERROR ? "read error" : "corrupt dataset";
    return rc == AREA_OK ? 200 : 500;
}

/* What a request for an area asks of measure(). Returns AREA_OK, or what is wrong with its polygon. */
static int area_question(const struct route *r, struct area_polygon *poly, struct measure *ask, char why[ANSWER_WHY])
{
    *ask = (struct measure){.box = r->has_poly ? NULL : &r->box, .poly = r->has_poly ? poly : NULL, .has_time = r->has_time, .t0 = r->t0, .t1 = r->t1, .where = r->where,
                            .of = r->of[0] != '\0' ? r->of : NULL, .by = r->by[0] != '\0' ? r->by : NULL};
    const char *reason = NULL;
    const int rc = r->has_poly ? (int)area_parse_poly_msg(r->poly_text, poly, &reason) : AREA_OK;
    snprintf(why, ANSWER_WHY, "%s", reason != NULL ? reason : "invalid polygon");
    return rc;
}

/* A histogram of a polygon's points, or their rows. */
static int ask_polygon(const struct source *src, const struct area_polygon *poly, const struct area_poly_request *ask, struct area_poly_result *out, char why[ANSWER_WHY])
{
    const char *reason = NULL;
    const int rc = src->man != NULL ? (int)manifest_poly_query_limits(src->man, poly, ask, NULL, out, &reason) : (int)area_poly_query_limits(src->file, poly, ask, NULL, out, &reason);
    if (reason != NULL)
        snprintf(why, ANSWER_WHY, "%s", reason);
    return rc;
}

static int count_points(const struct source *src, const struct route *r, struct answer *a)
{
    struct area_polygon poly;
    struct measure ask;
    uint64_t found = 0u;
    int rc = area_question(r, &poly, &ask, a->why);
    if (rc == AREA_OK && (!IS_REMOTE(src) || (rc = remote_count(src, &ask, &found)) == REMOTE_ASK))
        rc = measure_points(src->file, src->man, &ask, &found, a->why, ANSWER_WHY);
    text_add(&a->body, "{\"id\":\"%s\",\"count\":%" PRIu64 "}\n", src->id, found);
    return rc;
}

static int measure_values(const struct source *src, const struct route *r, struct answer *a)
{
    struct area_polygon poly;
    struct measure ask;
    int rc = area_question(r, &poly, &ask, a->why);
    ask.every = r->every;
    ask.largest = (uint32_t)r->limit;
    if (rc == AREA_OK)
        rc = measure_answer(src->file, src->man, src->id, &ask, r->format == ZONAL_CSV, &a->body, a->why, ANSWER_WHY);
    a->fixed = r->has_snapshot; /* of this version */
    if (r->format == ZONAL_CSV)
        a->type = ANSWER_CSV;
    return rc;
}

static int points_over_time(const struct source *src, const struct route *r, struct answer *a)
{
    struct text *const t = &a->body;
    struct area_poly_result got = {0};
    struct area_histogram *const h = &got.hist;
    int rc;
    if (r->has_poly) {
        struct area_polygon poly;
        struct measure unused;
        rc = area_question(r, &poly, &unused, a->why);
        if (rc == AREA_OK)
            rc = ask_polygon(src, &poly, &(struct area_poly_request){.bins = r->hist_bins}, &got, a->why);
    } else if (!IS_REMOTE(src) || (rc = remote_bins(src, r, h)) == REMOTE_ASK) {
        rc = src->man != NULL ? (int)manifest_area_histogram(src->man, &r->box, r->hist_bins, h) : (int)area_histogram_checked(src->file, &r->box, r->hist_bins, h, NULL);
    }
    if (rc != AREA_OK)
        return rc;
    text_add(t,
             "{\"id\":\"%s\",\"requested_bins\":%" PRIu32 ",\"bins\":%" PRIu32 ",\"active_bins\":%" PRIu32 ",\"t_epoch\":%" PRId64 ",\"t_step\":%" PRIu32 ",\"t_max\":%" PRId64
             ",\"max_bucket\":%" PRIu64 ",\"bin_buckets\":%" PRIu64 ",\"bin_seconds\":%" PRIu64 ",\"total\":%" PRIu64 ",\"counts\":[",
             src->id, h->requested_bins, h->bins, h->active_bins, h->t_epoch, h->t_step, h->t_max, h->max_bucket, h->bin_buckets, h->bin_seconds, h->total);
    for (uint32_t i = 0u; i < h->bins; i++)
        text_add(t, "%s%" PRIu64, i > 0u ? "," : "", h->counts[i]);
    text_add(t, "]}\n");
    return AREA_OK;
}

static void add_spots(struct text *t, const char *name, const struct area_hotspots_result *spots, int kind)
{
    const char *comma = "";
    text_add(t, "\"%s\":[", name);
    for (uint32_t i = 0u; i < spots->count; i++) {
        const struct area_hotspot *const h = &spots->items[i];
        if (h->kind != kind)
            continue;
        text_add(t,
                 "%s{\"lon\":%.9f,\"lat\":%.9f,\"zoom\":%u,\"zoom_suggest\":%u,\"count\":%" PRIu64 ",\"count_a\":%" PRIu64 ",\"count_b\":%" PRIu64 ",\"delta\":%" PRId64
                 ",\"bbox\":[%.9f,%.9f,%.9f,%.9f]}",
                 comma, h->lon, h->lat, h->zoom, h->zoom_suggest, h->count, h->count_a, h->count_b, h->delta, h->west, h->south, h->east, h->north);
        comma = ",";
    }
    text_add(t, "]");
}

static int densest_places(const struct source *src, const struct route *r, struct answer *a)
{
    struct text *const t = &a->body;
    struct area_hotspots_result spots;
    const int rc = IS_REMOTE(src)     ? remote_spots(src, r, &spots)
                   : src->man != NULL ? (int)manifest_area_hotspots(src->man, &r->box, r->has_time, r->t0, r->t1, r->has_diff, r->t0b, r->t1b, r->hotspot_k, &spots)
                                      : (int)area_hotspots_checked(src->file, &r->box, r->has_time, r->t0, r->t1, r->has_diff, r->t0b, r->t1b, r->hotspot_k, &spots);
    if (rc != AREA_OK)
        return rc;
    text_add(t, "{\"id\":\"%s\",\"mode\":\"%s\",\"eval_zoom\":%u,", src->id, r->has_diff ? "diff" : "hotspots", spots.eval_zoom);
    add_spots(t, "hotspots", &spots, 0);
    text_add(t, ",");
    add_spots(t, "surges", &spots, 1);
    text_add(t, ",");
    add_spots(t, "drops", &spots, -1);
    text_add(t, "}\n");
    return AREA_OK;
}

static int measure_pixels(const struct source *src, const struct measure *ask, uint64_t *counts, uint64_t *points, struct measured *numbers, char why[ANSWER_WHY])
{
    if (IS_REMOTE(src) && ask->where == NULL && ask->of == NULL)
        return remote_tile(src, ask, counts, points);
    return measure_tile(src->file, src->man, ask, counts, points, numbers, why, ANSWER_WHY);
}

/* A map tile: as a picture, as numbers (.counts), or, as a picture, what is different in a second window of time. */
static int draw_tile(const struct source *src, const struct route *r, struct answer *a)
{
    const uint64_t scale = r->has_max ? r->max_scale : header_of(src)->max_pixel_count[r->zoom];
    struct measure ask = {.zoom = r->zoom, .x = r->x, .y = r->y, .has_time = r->has_time, .t0 = r->t0, .t1 = r->t1, .where = r->where, .of = r->of[0] != '\0' ? r->of : NULL};
    struct measured numbers = {0};
    unsigned char *body = NULL;
    size_t size = 0u;
    uint64_t points = 0u, before = 0u;
    int owned = 0;
    uint64_t *const counts = tilefile_counts_acquire(&owned), *const first = r->has_diff ? sys_malloc(RENDER_PIXELS * sizeof *first) : NULL;
    int rc = counts == NULL || (r->has_diff && first == NULL) ? AREA_NO_MEMORY : AREA_OK;
    if (rc == AREA_OK && r->has_diff) {
        rc = measure_pixels(src, &ask, first, &before, &numbers, a->why);
        measured_free(&numbers);
        ask.t0 = r->t0b;
        ask.t1 = r->t1b;
    }
    if (rc == AREA_OK)
        rc = measure_pixels(src, &ask, counts, &points, &numbers, a->why);
    if (rc == AREA_OK && !a->known) {
        if (r->tile_fmt == 1u) {
            struct countswire_sums sums = {numbers.sums.sum, 0, 0u};
            if (numbers.of != NULL) {
                sums.base = measure_base(numbers.of);
                sums.decimals = numbers.of->decimals;
            }
            rc = counts_wire_encode_sums(counts, numbers.of != NULL ? &sums : NULL, r->zoom, r->x, r->y, r->has_time, r->t0, r->t1, &body, &size);
            rc = rc == 0 ? AREA_OK : rc == -2 ? AREA_NO_MEMORY : AREA_DATA_ERROR;
        } else {
            rc = (r->has_diff ? area_render_diff_png(first, counts, scale, &body, &size) : render_png(counts, scale, &body, &size)) == 0 ? AREA_OK : AREA_NO_MEMORY;
        }
    }
    measured_free(&numbers);
    free(first);
    tilefile_counts_release(counts, owned);
    a->body = (struct text){.data = (char *)body, .length = size};
    a->type = r->tile_fmt == 1u ? "application/vnd.gpstiles.counts" : "image/png";
    if (rc != AREA_OK)
        return rc;
    char each[96] = "";
    if (r->has_diff) {
        snprintf(each, sizeof each, "X-Points-A: %" PRIu64 "\r\nX-Points-B: %" PRIu64 "\r\n", before, points);
        server_etag_compute_tile(body, size, points ^ (before * UINT64_C(0x9e3779b97f4a7c15)), 1, scale ^ UINT64_C(0xD1FF0000), a->etag);
    } else if (a->etag[0] == '\0') {
        server_etag_compute_tile(body, size, points, r->tile_fmt == 0u && r->has_max, r->max_scale, a->etag);
    }
    snprintf(a->about, sizeof a->about, "X-Points: %" PRIu64 "\r\n%s", points, each);
    return AREA_OK;
}

void answer_end(struct answer *a, int status, const char *why)
{
    if (status == 200 && a->body.failed) {
        status = 500;
        why = "out of memory";
    }
    a->status = status;
    if (status != 200) {
        free(a->body.data);
        a->body = (struct text){0};
        if (why != a->why)
            snprintf(a->why, sizeof a->why, "%s", why);
    } else if (a->etag[0] == '\0') {
        server_etag_compute(a->body.data, a->body.length, 0, 0u, a->etag);
    }
}

void answer_question(const struct source *src, const struct route *r, struct answer *a)
{
    const char *why = a->why;
    a->type = ANSWER_JSON;
    a->fixed = r->has_v && strcmp(r->v_tag, src->v) == 0;
    a->rc = r->kind == ROUTE_TILE        ? draw_tile(src, r, a)
            : r->kind == ROUTE_COUNT     ? count_points(src, r, a)
            : r->kind == ROUTE_HISTOGRAM ? points_over_time(src, r, a)
            : r->kind == ROUTE_HOTSPOTS  ? densest_places(src, r, a)
                                         : measure_values(src, r, a);
    const int status = answer_status(a->rc, &why);
    answer_end(a, status, why);
}

/* ---- Zones ---- */

void answer_add_set(struct text *t, const char *name, uint64_t fp1, uint64_t fp2, uint32_t zones, uint32_t bytes)
{
    text_add(t, "%s{\"name\":\"%s\",\"zv\":\"%016" PRIx64 "%016" PRIx64 "\",\"count\":%" PRIu32 ",\"bytes\":%" PRIu32 "}",
             t->length > 0u && t->data[t->length - 1u] == '[' ? "" : ",", name, fp1, fp2, zones, bytes);
}

void answer_zones(const struct source *src, const struct route *r, const struct ztable *const *table, size_t n, struct answer *a)
{
    char zv[SERVER_VTAG_LEN + 1];
    snprintf(zv, sizeof zv, "%016" PRIx64 "%016" PRIx64, table[0]->zones.fp1, table[0]->zones.fp2);
    if (r->zv[0] != '\0' && strcmp(r->zv, zv) != 0) {
        snprintf(a->why, sizeof a->why, "the zones' version is now %s", zv);
        answer_end(a, 409, a->why);
        return;
    }
    struct shown_times times;
    (void)manifest_shown_times(src->man, src->file, &times);
    const struct zonal_ask ask = {r->has_time, r->t0, r->t1, r->every, r->zone[0] != '\0' ? r->zone : NULL, r->format == ZONAL_CSV, times.seconds, times.min, times.max};
    const enum zonal_status said = r->format == ZONAL_SHAPES ? ztable_zones(table[0], &a->body) : zonal_answer(table, n, src->id, r->zones, &ask, &a->body);
    int status = 200;
    const char *const why = zonal_reason(said, &status);
    a->type = r->format == ZONAL_CSV ? ANSWER_CSV : r->format == ZONAL_SHAPES ? "application/octet-stream" : ANSWER_JSON;
    a->fixed = r->has_snapshot && r->zv[0] != '\0'; /* both versions are the ones asked for */
    answer_end(a, status, why);
}

/* ---- The rows of an export ---- */

/* Rows with values, or of chosen points, go out while they are read. If a polygon has too many of them, or takes too much work to be gone through by place, it is refused before the
 * answer's head, as without them. */
static int check_polygon(const struct source *src, const struct route *r, const struct answer_rows *x, char why[ANSWER_WHY])
{
    const struct measure_list none = {.values = r->include_values};
    struct area_poly_limits lim;
    uint64_t rows = 0u;
    area_poly_default_limits(&lim);
    if (x->total <= lim.max_export_rows || r->limit <= lim.max_export_rows)
        return measure_rows(src->file, src->man, &x->ask, &none, &rows, why, ANSWER_WHY);
    snprintf(why, ANSWER_WHY, "%s", AREA_POLY_ROWS_WHY);
    return AREA_LIMIT;
}

static int miscounted(uint64_t rows)
{
    tilefile_record_error("area", "other points than counted", rows, 1, 0);
    return AREA_DATA_ERROR;
}

int answer_rows_begin(const struct source *src, const struct route *r, struct answer_rows *x, char why[ANSWER_WHY])
{
    *x = (struct answer_rows){.form = {.box = r->has_poly ? &route_world : &r->box, .times = r->include_time, .values = r->include_values ? measure_columns(src->file, src->man) : NULL},
                              .tracks = r->tracks, .every = r->every};
    int rc = area_question(r, &x->poly, &x->ask, why);
    if (rc == AREA_OK && r->include_values && x->form.values == NULL) {
        rc = MEASURE_WRONG;
        snprintf(why, ANSWER_WHY, "%s", MEASURE_NO_VALUES);
    } else if (rc == AREA_OK && r->tracks) { /* gone through once before the answer's head: it tells how many rows there are, and what is too much is refused */
        const struct measure_list none = {.tracks = 1, .every = r->every, .limit = r->limit};
        rc = measure_rows(src->file, src->man, &x->ask, &none, &x->rows, why, ANSWER_WHY);
        if (rc == AREA_OK)
            rc = measure_points(src->file, src->man, &x->ask, &x->total, why, ANSWER_WHY);
        x->ask.most = UINT64_MAX; /* it isn't too much: the second time nobody asks */
        const uint64_t most = x->total < r->limit ? x->total : r->limit;
        return rc == AREA_OK && (r->every == 0u ? x->rows != most : x->rows > most) ? miscounted(x->rows) : rc; /* the tracks have other points than there are by place */
    } else if (rc == AREA_OK && r->has_poly && r->where == NULL && !r->include_values) {
        const struct area_poly_request rows = {.has_time = r->has_time, .export_rows = 1, .include_time = r->include_time, .t0 = r->t0, .t1 = r->t1,
                                               .limit = r->limit > UINT32_MAX ? UINT32_MAX : (uint32_t)r->limit};
        rc = ask_polygon(src, &x->poly, &rows, &x->found, why);
        x->total = x->found.total;
    } else if (rc == AREA_OK) {
        rc = measure_points(src->file, src->man, &x->ask, &x->total, why, ANSWER_WHY);
        if (rc == AREA_OK && r->has_poly) {
            rc = check_polygon(src, r, x, why);
            x->ask.effort = 1000u; /* it isn't too much work, but what the cache has forgotten by the second time could make it seem so */
        }
    }
    x->rows = x->found.rows != NULL ? x->found.nrows : x->total < r->limit ? x->total : r->limit;
    return rc;
}

int answer_rows_head(const struct source *src, const struct answer_rows *x, char *out, size_t size)
{
    return snprintf(out, size,
                    "Content-Disposition: attachment; filename=\"%s-export.csv\"\r\nCache-Control: no-store\r\nX-Total-Points: %" PRIu64 "\r\nX-Rows: %" PRIu64 "\r\n", src->id,
                    x->total, x->rows);
}

struct giving {
    int (*row)(const struct area_row *row, void *ctx);
    void *ctx;
    int over;
};

static int give(const struct area_row *row, void *ctx)
{
    struct giving *const g = ctx;
    g->over = g->row(row, g->ctx);
    return g->over;
}

int answer_rows_give(const struct source *src, const struct answer_rows *x, int (*row)(const struct area_row *row, void *ctx), void *ctx)
{
    struct giving to = {row, ctx, 0};
    const struct measure_list list = {.times = x->form.times, .values = x->form.values != NULL, .tracks = x->tracks, .every = x->every, .limit = x->rows, .row = give, .ctx = &to};
    char why[ANSWER_WHY];
    uint64_t given = 0u;
    if (give(NULL, &to) != 0)
        return AREA_OK;
    if (x->found.rows != NULL) {
        while (given < x->rows && give(&x->found.rows[given], &to) == 0)
            given++;
        return AREA_OK;
    }
    const int rc = measure_rows(src->file, src->man, &x->ask, &list, &given, why, sizeof why);
    if (rc != AREA_OK || to.over || given == x->rows)
        return rc;
    return miscounted(given);
}

void answer_rows_end(struct answer_rows *x)
{
    free(x->found.rows);
    x->found.rows = NULL;
}
