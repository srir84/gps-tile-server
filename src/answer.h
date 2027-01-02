/* answer.h: what the program says to a question about one dataset (DESIGN §7): its description, map tiles, counts, histograms, sums, zones, and the
 * rows of an export. The web server's workers and the browser reader (wasm/gpsw.c) both ask here, so they say the same. No sockets, no threads. */
#ifndef ANSWER_H
#define ANSWER_H

#include <stddef.h>
#include <stdint.h>

#include "area.h"
#include "csv.h"
#include "manifest.h"
#include "measure.h"
#include "route.h"
#include "tilefile.h"
#include "ztable.h"

#define SERVER_ETAG_SIZE 40 /* "\"<16hex>-<16hex>\"" (35 chars + NUL) */
#define ANSWER_WHY 320u     /* bytes for what is wrong with a question */
#define ANSWER_JSON "application/json"
#define ANSWER_CSV "text/csv; charset=utf-8"

/* ---- ETags ---- */

/* Computes a deterministic strong quoted 128-bit ETag ("<16hex>-<16hex>") over `data[0..size)`, folding in
 * `points` when `has_points != 0` so tiles with identical PNG bytes and different X-Points stay distinct. */
void server_etag_compute(const void *data, size_t size, int has_points, uint64_t points, char out[SERVER_ETAG_SIZE]);

/* Computes a startup render-ABI fingerprint by encoding fixed indexed + RGBA probe tiles through render_png()
 * and folding build version, render source hash, render_abi(), and runtime zlibVersion().
 * Returns 0 on success or -1 on OOM. */
int server_render_fingerprint(uint64_t *fp1_out, uint64_t *fp2_out);
int server_render_fingerprint_with(const char *version, const char *src_hash, uint64_t *fp1_out, uint64_t *fp2_out);

/* Computes a deterministic pre-render strong quoted 128-bit ETag for one .gpt2 tile request from the dataset
 * identity/content fingerprint, startup render fingerprint, and canonical tile/time/max parameters (Steps 27-28).
 * When has_max == 0, produces identical bytes to Step 27's server_tile_etag(). */
void server_tile_etag_fmt(const char *dataset_id, uint64_t fp1, uint64_t fp2, uint64_t render_fp1, uint64_t render_fp2,
                          unsigned tile_fmt, unsigned zoom, uint32_t x, uint32_t y, int has_time, int64_t t0,
                          int64_t t1, int has_max, uint64_t max_scale, const char *where, const char *of,
                          char out[SERVER_ETAG_SIZE], uint64_t *h1_out, uint64_t *h2_out);
void server_tile_etag_ex(const char *dataset_id, uint64_t fp1, uint64_t fp2, uint64_t render_fp1, uint64_t render_fp2,
                         unsigned zoom, uint32_t x, uint32_t y, int has_time, int64_t t0, int64_t t1, int has_max,
                         uint64_t max_scale, char out[SERVER_ETAG_SIZE], uint64_t *h1_out, uint64_t *h2_out);
void server_tile_etag(const char *dataset_id, uint64_t fp1, uint64_t fp2, uint64_t render_fp1, uint64_t render_fp2,
                      unsigned zoom, uint32_t x, uint32_t y, int has_time, int64_t t0, int64_t t1,
                      char out[SERVER_ETAG_SIZE], uint64_t *h1_out, uint64_t *h2_out);

/* Computes the 32-char lowercase hex dataset+render version tag `?v=<fp>` for .gpt2 datasets (Step 28). */
void server_dataset_vtag(uint64_t fp1, uint64_t fp2, uint64_t render_fp1, uint64_t render_fp2,
                         char out[SERVER_VTAG_LEN + 1]);

/* ---- One version of a dataset, open ---- */

struct source {
    const char *id;
    const struct tilefile *file;     /* of a .gpsm there is nothing in it */
    struct manifest *man;            /* a .gpsm, or NULL */
    uint64_t render_fp1, render_fp2; /* server_render_fingerprint() */
    uint64_t fp1, fp2;               /* the data's fingerprint, */
    char v[SERVER_VTAG_LEN + 1];     /* and the version, made of both: what is kept for ever is right for these data and this program. "" for a .gpt */
#ifdef GPSTILES_WASM
    struct remote_set *remote; /* its files lie on a server, or NULL */
#endif
};

/* Fills in fp1, fp2 and v. */
void source_version(struct source *src);
/* 1 with a tile's ETag, if that can be told before the tile is drawn. h1, h2: the same as numbers, or NULL. */
int source_tile_tag(const struct source *src, const struct route *r, char etag[SERVER_ETAG_SIZE], uint64_t *h1, uint64_t *h2);
/* 1 if the request names a version, and the data have another one now; that is said in `why`. */
int source_moved_on(const struct source *src, const struct route *r, char *why, size_t size);
/* Add the dataset's description, without a line's end, and its TileJSON for a client that knows the program by this address. */
void source_describe(const struct source *src, struct text *t);
void source_tilejson(const struct source *src, const char *scheme, const char *host, size_t host_size, struct text *t);

/* ---- Answers ---- */

struct answer {
    int known;                   /* from the caller: the client has this tile already. Then nothing is drawn, but the data under it are looked at. */
    char etag[SERVER_ETAG_SIZE]; /* a tile's from the caller, if source_tile_tag() told it */
    int status;                  /* 200, or the HTTP status of what is wrong, which `why` says */
    int rc;                      /* what became of the points: AREA_OK, or AREA_DATA_ERROR, ... */
    const char *type;
    struct text body; /* the caller frees it */
    char about[128];  /* lines of the head about the body */
    int fixed;        /* it stays right for ever: the request names the version of all that is in it */
    char why[ANSWER_WHY];
};

/* From a tile to the points' values: all kinds but zones and exports. */
void answer_question(const struct source *src, const struct route *r, struct answer *a);
/* The points in the zones of ?zones=, or their shapes. table[n]: that set's, one for each file with points. */
void answer_zones(const struct source *src, const struct route *r, const struct ztable *const *table, size_t n, struct answer *a);
/* One more set of zones in the list of all, whose text begins with a [. */
void answer_add_set(struct text *t, const char *name, uint64_t fp1, uint64_t fp2, uint32_t zones, uint32_t bytes);
/* The HTTP status for an rc as above. Unless it is about the question, *why says then what is wrong. */
int answer_status(int rc, const char **why);
/* Ends an answer that the functions above didn't: with 200 it gets its ETag, else it has no body, and `why` is what is wrong. */
void answer_end(struct answer *a, int status, const char *why);

/* ---- The rows of an export ---- */

struct answer_rows {
    struct measure ask;
    struct area_polygon poly;
    struct area_poly_result found; /* a polygon's rows, unless they are listed one by one */
    struct csv_form form;
    int tracks;           /* name by name, */
    uint64_t every;       /* and one in so many seconds */
    uint64_t total, rows; /* the points that are meant, and how many of them are given away */
};

/* Counts them first. Returns AREA_OK, and then answer_rows_end() is to be called, or what is wrong. The route must stay as it is until then. */
int answer_rows_begin(const struct source *src, const struct route *r, struct answer_rows *x, char why[ANSWER_WHY]);
/* Writes the lines of the answer's head that tell about them, like snprintf(). */
int answer_rows_head(const struct source *src, const struct answer_rows *x, char *out, size_t size);
/* row() gets NULL for the names of the columns, and then each point. Anything but 0 from it is the end, which is no error. */
int answer_rows_give(const struct source *src, const struct answer_rows *x, int (*row)(const struct area_row *row, void *ctx), void *ctx);
void answer_rows_end(struct answer_rows *x);

#ifdef GPSTILES_WASM
/* What can be told about files on a server without the points' own pieces (wasm/gpsw.c). Return what the usual functions do, or REMOTE_ASK: only the files
 * themselves can tell. */
#define REMOTE_ASK 1
int remote_tile(const struct source *src, const struct measure *ask, uint64_t *counts, uint64_t *points);
int remote_count(const struct source *src, const struct measure *ask, uint64_t *points);
int remote_bins(const struct source *src, const struct route *r, struct area_histogram *h);
int remote_spots(const struct source *src, const struct route *r, struct area_hotspots_result *spots);
#endif

#endif
