/* route.h: what a request asks for, from its method and target (DESIGN §7). Pure: no sockets, and nothing is read. The web server and the browser
 * reader (wasm/gpsw.c) both ask here, so they take the same requests and refuse the others in the same words. */
#ifndef ROUTE_H
#define ROUTE_H

#include <stddef.h>
#include <stdint.h>

#include "area.h"
#include "columns.h"
#include "tilefile.h"
#include "www.h"
#include "ztable.h"

#define SERVER_MAX_ID 32
#define SERVER_MAX_EXPORT 1000000  /* rows in one export */
#define SERVER_VTAG_LEN 32         /* 32-char lowercase hex dataset+render version token (Step 28) */
#define SERVER_POLY_BUF (AREA_POLY_MAX_TEXT + 2u) /* a decoded ?poly=, one character too many, and the end */
#define SERVER_WHERE_MOST 1000u                   /* bytes of a decoded ?where= */
#define SERVER_TEXTS (SERVER_POLY_BUF + SERVER_WHERE_MOST + 1u)

struct manifest;

struct dataset {
    char id[SERVER_MAX_ID + 1];
    struct tilefile file;
    struct manifest *manifest; /* NULL for single-file .gpt/.gpt2; non-NULL for handle-backed .gpsm */
    const char *manifest_path; /* optional .gpsm path for server-owned open + atomic hot-reload */
    const char *path;          /* where `file` is, if it has a name: beside it lie its tables of zones */
};

/* 1 if `id` is a valid dataset id: 1 to 32 of a-z 0-9 - _. */
int server_valid_id(const char *id);

enum route_kind {
    ROUTE_FILE,      /* GET / (the map page) or one of its files (www/) */
    ROUTE_DATASETS,  /* GET /api/datasets */
    ROUTE_DATASET,   /* GET /api/datasets/{id} */
    ROUTE_TILEJSON,  /* GET /api/datasets/{id}/tilejson.json (TileJSON 3.0.0, reactor-inline) */
    ROUTE_TILE,      /* GET /tiles/{id}/{z}/{x}/{y}.{png|counts}[?t0=&t1=[&t0b=&t1b=]&max=&where=&of=&v=] */
    ROUTE_COUNT,     /* GET /api/datasets/{id}/count?(bbox=w,s,e,n|poly=lon0,lat0,...)[&t0=&t1=][&where=] */
    ROUTE_HISTOGRAM, /* GET /api/datasets/{id}/histogram?(bbox=w,s,e,n|poly=lon0,lat0,...)&bins=64|128|256 */
    ROUTE_HOTSPOTS,  /* GET /api/datasets/{id}/hotspots[?bbox=w,s,e,n][&t0=&t1=][&t0b=&t1b=][&k=1..8][&v=] */
    ROUTE_ZONAL,     /* GET /api/datasets/{id}/zonal[?zones=SET[&t0=&t1=][&every=SECONDS][&zone=ID][&format=json|csv|gpzone][&zv=]] */
    ROUTE_VALUES,    /* GET /api/datasets/{id}/values?[bbox=|poly=][&of=COLUMN][&by=CATEGORY[&limit=N]|&every=SECONDS][&where=][&t0=&t1=][&format=json|csv] */
    ROUTE_EXPORT,    /* GET /api/datasets/{id}/export.csv?(bbox=...|poly=...)[&limit=N][&t0=&t1=][&where=][&include_time=1][&include_values=1], or for tracks
                      * ...?order=track[&every=SECONDS][&bbox=|poly=]... */
    ROUTE_METRICS,   /* GET /metrics (Prometheus text exposition, reactor-inline) */
    ROUTE_HEALTHZ,   /* GET /healthz (JSON readiness/health probe, reactor-inline) */
    ROUTE_NOT_FOUND,
    ROUTE_BAD_REQUEST,
    ROUTE_BAD_METHOD
};

struct route {
    enum route_kind kind;
    const struct dataset *dataset; /* ROUTE_DATASET, ROUTE_TILE, ROUTE_COUNT, ROUTE_HISTOGRAM, ROUTE_HOTSPOTS, ROUTE_EXPORT */
    unsigned zoom;                 /* ROUTE_TILE */
    uint8_t tile_fmt;              /* ROUTE_TILE: 0 = .png, 1 = .counts (GPSCNT1) */
    uint32_t x, y;
    const char *message;         /* why, for the error kinds */
    const struct www_file *file; /* ROUTE_FILE */
    struct area_box box;         /* ROUTE_COUNT, ROUTE_HISTOGRAM, ROUTE_HOTSPOTS, ROUTE_EXPORT */
    uint64_t limit;              /* ROUTE_EXPORT: at most this many rows; ROUTE_VALUES: names, or 0 */
    int tracks;                  /* ROUTE_EXPORT: 1 for order=track */
    uint32_t hist_bins;          /* ROUTE_HISTOGRAM: requested bins (64, 128, or 256) */
    uint32_t hotspot_k;          /* ROUTE_HOTSPOTS: requested top-K (1..8, default 5) */
    int has_time;                /* 1 when ?t0=...&t1=... is set on TILE, COUNT, HOTSPOTS, or EXPORT */
    int64_t t0, t1;              /* inclusive closed Unix-second interval [t0, t1] */
    int has_diff;                /* 1 when ?t0b=...&t1b=... is set on TILE or HOTSPOTS (requires has_time) */
    int64_t t0b, t1b;            /* second inclusive closed Unix-second interval [t0b, t1b] for B - A diff */
    int has_max;                 /* 1 when opt-in ?max=N is set on TILE */
    uint64_t max_scale;          /* positive explicit log-scale maximum (>= 1) */
    int has_v;                   /* 1 when ?v=<token> is set on TILE or HOTSPOTS */
    int has_snapshot;            /* 1 when ?snapshot=<token> is set on COUNT, HISTOGRAM or EXPORT */
    char v_tag[SERVER_VTAG_LEN + 1]; /* the token of ?v= or ?snapshot= */
    int include_time;            /* 1 when opt-in &include_time=1 is set on ROUTE_EXPORT */
    int has_poly;                /* 1 when ?poly= replaces ?bbox= on COUNT, HISTOGRAM, or EXPORT */
    const char *poly_text;       /* decoded ?poly=, in the caller's buffer; checked on workers */
    char zones[SERVER_MAX_ID + 1]; /* ROUTE_ZONAL: the name of a set of zones, or "" to list them */
    char zone[ZONES_MOST_ID + 1];  /* only this one, or "" */
    char zv[SERVER_VTAG_LEN + 1];  /* the version that the zones must have, or "" */
    uint64_t every;                /* seconds, or 0; ROUTE_ZONAL, ROUTE_VALUES and ROUTE_EXPORT */
    enum { ZONAL_JSON, ZONAL_CSV, ZONAL_SHAPES } format;
    const char *where;         /* decoded ?where=, in the caller's buffer, or NULL. Which columns and names there are, workers know */
    char of[COLUMN_NAME + 1u]; /* a column, or "" */
    char by[COLUMN_NAME + 1u]; /* a category, or "" */
    int include_values;        /* ROUTE_EXPORT */
};

/* The decoded texts of ?poly= and ?where= go to poly_text (SERVER_TEXTS bytes), which must live as long as the route. Of a polygon that is
 * too long, one character more than allowed is kept: area_parse_poly_msg() then says so. With NULL, a request with one of them gets
 * 400. */
struct route server_route(const char *method, const char *target, const struct dataset *datasets, size_t count,
                          char *poly_text);
struct route error_route(enum route_kind kind, const char *message);

/* The whole world. */
extern const struct area_box route_world;

/* RFC 9110 §13.1.2 weak comparison of an If-None-Match header value (`inm_value[0..inm_len)`) against a
 * strong quoted ETag (`strong_etag`, e.g. "\"abc\""). Handles `*`, `W/"..."`, and comma-separated lists.
 * Returns 1 if matched, 0 otherwise. */
int server_etag_matches(const char *inm_value, size_t inm_len, const char *strong_etag);
/* The same for all If-None-Match lines among the lines of a request's head, which are one list together (RFC 9110 §5.2). A list with anything wrong in it
 * matches nothing. With NULL for the ETag only * does. */
int server_headers_match_etag(const char *headers, size_t headers_len, const char *strong_etag);

#endif
