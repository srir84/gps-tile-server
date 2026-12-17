/* server.h: the read-only web server (DESIGN §7, §9.2): the map page, map tiles, counts and CSV exports for
 * up to 32 .gpt/.gpt2 files over HTTP/1.1 (GET and HEAD) with a poll() reactor, fixed tile/API worker pool,
 * isolated export pool, HTTP/1.1 keep-alive, and ETag/Cache-Control/304 conditional requests. */
#ifndef SERVER_H
#define SERVER_H

#include <stddef.h>
#include <stdint.h>

#include "area.h"
#include "tilefile.h"
#include "www.h"

#define SERVER_MAX_DATASETS 32
#define SERVER_MAX_ID 32
#define SERVER_MAX_CONNECTIONS 128 /* reactor-managed concurrent open sockets */
#define SERVER_API_WORKERS 8       /* fixed worker pool for static files, JSON, tiles and counts */
#define SERVER_MAX_EXPORTS 4       /* isolated worker pool for CSV exports */
#define SERVER_EXPORT_QUEUE 4      /* bounded waiting slots for exports (excess beyond 8 gets 503) */
#define SERVER_KEEPALIVE_MAX 100   /* max requests handled on one persistent connection */
#define SERVER_MAX_REQUEST 8192    /* request line + headers, bytes */
#define SERVER_TIMEOUT_SECONDS 10  /* default for the whole request; --timeout changes it */
#define SERVER_MAX_EXPORT 1000000  /* rows in one export */
#define SERVER_ETAG_SIZE 40        /* "\"<16hex>-<16hex>\"" (35 chars + NUL) */

struct dataset {
    char id[SERVER_MAX_ID + 1];
    struct tilefile file;
};

/* 1 if `id` is a valid dataset id: 1 to 32 of a-z 0-9 - _. */
int server_valid_id(const char *id);

/* Computes a deterministic strong quoted 128-bit ETag ("<16hex>-<16hex>") over `data[0..size)`, folding in
 * `points` when `has_points != 0` so tiles with identical PNG bytes and different X-Points stay distinct. */
void server_etag_compute(const void *data, size_t size, int has_points, uint64_t points, char out[SERVER_ETAG_SIZE]);

/* RFC 9110 §13.1.2 weak comparison of an If-None-Match header value (`inm_value[0..inm_len)`) against a
 * strong quoted ETag (`strong_etag`, e.g. "\"abc\""). Handles `*`, `W/"..."`, and comma-separated lists.
 * Returns 1 if matched, 0 otherwise. */
int server_etag_matches(const char *inm_value, size_t inm_len, const char *strong_etag);

/* What a request asks for, from its method and target (path + query). Pure: no sockets. */
enum route_kind {
    ROUTE_FILE,     /* GET / (the map page) or one of its files (www/) */
    ROUTE_DATASETS, /* GET /api/datasets */
    ROUTE_DATASET,  /* GET /api/datasets/{id} */
    ROUTE_TILE,     /* GET /tiles/{id}/{z}/{x}/{y}.png */
    ROUTE_COUNT,    /* GET /api/datasets/{id}/count?bbox=w,s,e,n */
    ROUTE_EXPORT,   /* GET /api/datasets/{id}/export.csv?bbox=w,s,e,n[&limit=N] */
    ROUTE_NOT_FOUND,
    ROUTE_BAD_REQUEST,
    ROUTE_BAD_METHOD
};

struct route {
    enum route_kind kind;
    const struct dataset *dataset; /* ROUTE_DATASET, ROUTE_TILE, ROUTE_COUNT, ROUTE_EXPORT */
    unsigned zoom;                 /* ROUTE_TILE */
    uint32_t x, y;
    const char *message;         /* why, for the error kinds */
    const struct www_file *file; /* ROUTE_FILE */
    struct area_box box;         /* ROUTE_COUNT, ROUTE_EXPORT */
    uint64_t limit;              /* ROUTE_EXPORT: at most this many rows */
    int has_time;                /* 1 when ?t0=...&t1=... is set on TILE, COUNT or EXPORT */
    int64_t t0, t1;              /* inclusive closed Unix-second interval [t0, t1] */
};

struct route server_route(const char *method, const char *target, const struct dataset *datasets, size_t count);

/* Listens on host:port (port 0: any free port) and serves until killed. A client has `timeout` seconds
 * to send its whole request, min(timeout, 2) seconds idle between keep-alive requests, and 6 × timeout to
 * read a non-export answer (an export: any time, but no pause of more than 3 × timeout). Prints
 * "gpstiles serve: http://HOST:PORT/" as the first line on stdout once listening. Returns 1 after printing
 * why if it can't listen (it never returns otherwise). */
int server_run(const char *host, unsigned port, unsigned timeout, const struct dataset *datasets, size_t count);

#endif
