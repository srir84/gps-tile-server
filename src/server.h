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
#include "ztable.h"

#define SERVER_MAX_DATASETS 32
#define SERVER_MAX_ID 32
#define SERVER_MAX_CONNECTIONS 128 /* reactor-managed concurrent open sockets */
#define SERVER_API_WORKERS 8       /* fixed worker pool for static files, JSON, tiles and counts */
#define SERVER_MAX_COUNTS 4        /* cap /count workers so at least 4 workers stay reserved for tiles */
#define SERVER_COUNT_WAIT_CAP 16   /* cap queued /count waiters (excess gets 503 + Retry-After) */
#define SERVER_MAX_EXPORTS 4       /* isolated worker pool for CSV exports */
#define SERVER_EXPORT_QUEUE 4      /* bounded waiting slots for exports (excess beyond 8 gets 503) */
#define SERVER_EXPORT_MIN_BPS 4096u /* slow-export byte-rate floor (bytes/s) */
#define SERVER_KEEPALIVE_MAX 100   /* max requests handled on one persistent connection */
#define SERVER_MAX_REQUEST 8192    /* request line + headers, bytes */
#define SERVER_TIMEOUT_SECONDS 10  /* default for the whole request; --timeout changes it */
#define SERVER_MAX_EXPORT 1000000  /* rows in one export */
#define SERVER_ETAG_SIZE 40        /* "\"<16hex>-<16hex>\"" (35 chars + NUL) */
#define SERVER_VTAG_LEN 32         /* 32-char lowercase hex dataset+render version token (Step 28) */
#define SERVER_MAX_ALLOW_HOSTS 16  /* max --allow-host entries */
#define SERVER_MAX_CORS_ORIGIN 128 /* max --cors ORIGIN length */
#define SERVER_POLY_BUF (AREA_POLY_MAX_TEXT + 2u) /* a decoded ?poly=, one character too many, and the end */

struct blkcache;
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
                          int64_t t1, int has_max, uint64_t max_scale, char out[SERVER_ETAG_SIZE], uint64_t *h1_out,
                          uint64_t *h2_out);
void server_tile_etag_ex(const char *dataset_id, uint64_t fp1, uint64_t fp2, uint64_t render_fp1, uint64_t render_fp2,
                         unsigned zoom, uint32_t x, uint32_t y, int has_time, int64_t t0, int64_t t1, int has_max,
                         uint64_t max_scale, char out[SERVER_ETAG_SIZE], uint64_t *h1_out, uint64_t *h2_out);
void server_tile_etag(const char *dataset_id, uint64_t fp1, uint64_t fp2, uint64_t render_fp1, uint64_t render_fp2,
                      unsigned zoom, uint32_t x, uint32_t y, int has_time, int64_t t0, int64_t t1,
                      char out[SERVER_ETAG_SIZE], uint64_t *h1_out, uint64_t *h2_out);

/* Computes the 32-char lowercase hex dataset+render version tag `?v=<fp>` for .gpt2 datasets (Step 28). */
void server_dataset_vtag(uint64_t fp1, uint64_t fp2, uint64_t render_fp1, uint64_t render_fp2,
                         char out[SERVER_VTAG_LEN + 1]);

/* Pure reactor decision helper: returns 1 iff a healthy tile response originally eligible for
 * `immutable` caching must be downgraded to `private, no-cache` because a ctime-only event bumped
 * `ds_gen` while the worker was running (Step 28). */
int server_tile_should_downgrade(int v_match, int status, uint64_t dispatch_gen, uint64_t ds_gen, int corrupt,
                                 int mutated);

/* Formats downgraded `private, no-cache` HTTP/1.1 response headers for a healthy tile whose dataset
 * experienced a ctime-only event mid-render (status 304, GET 200, or HEAD 200). Returns header byte
 * length written into `out[0..cap)`, or 0 on invalid arguments or insufficient buffer capacity. */
size_t server_tile_downgrade_headers(int status, const char *date, const char *conn_hdr, uint64_t tile_points,
                                     size_t tile_size, const char *etag, char *out, size_t cap);
size_t server_tile_downgrade_headers_ct(int status, const char *ctype, const char *date, const char *conn_hdr,
                                        uint64_t tile_points, size_t tile_size, const char *etag, char *out,
                                        size_t cap);

/* Pure token-bucket slow-export rate-floor helper (Step 27): deducts `elapsed_ms`, refills from `bytes_sent`
 * at `min_bps` bytes/sec (carrying fractional byte-milliseconds in `*rem_bms` when non-NULL so small partial
 * writes sustaining exactly `min_bps` lose zero credit), capped to `max_credit_ms`. Returns 0 if credit > 0, else -1. */
int server_export_rate_step(int64_t *credit_ms, uint64_t *rem_bms, int64_t max_credit_ms, int64_t elapsed_ms,
                            size_t bytes_sent, uint64_t min_bps);

/* Pure bounded API wait queue enforcing SERVER_COUNT_WAIT_CAP and oldest-admissible FIFO pop so /count
 * waiters never head-of-line block tiles when the 4-of-8 /count cap is active (Step 27). */
struct server_api_queue {
    void *items[SERVER_MAX_CONNECTIONS];
    unsigned char is_count[SERVER_MAX_CONNECTIONS];
    size_t count;
    size_t waiting_counts;
};
int server_apiq_push(struct server_api_queue *q, void *item, int is_count);
void *server_apiq_pop(struct server_api_queue *q, int allow_count);
void server_apiq_remove(struct server_api_queue *q, const void *item);

/* RFC 9110 §13.1.2 weak comparison of an If-None-Match header value (`inm_value[0..inm_len)`) against a
 * strong quoted ETag (`strong_etag`, e.g. "\"abc\""). Handles `*`, `W/"..."`, and comma-separated lists.
 * Returns 1 if matched, 0 otherwise. */
int server_etag_matches(const char *inm_value, size_t inm_len, const char *strong_etag);

/* What a request asks for, from its method and target (path + query). Pure: no sockets. */
enum route_kind {
    ROUTE_FILE,      /* GET / (the map page) or one of its files (www/) */
    ROUTE_DATASETS,  /* GET /api/datasets */
    ROUTE_DATASET,   /* GET /api/datasets/{id} */
    ROUTE_TILEJSON,  /* GET /api/datasets/{id}/tilejson.json (TileJSON 3.0.0, reactor-inline) */
    ROUTE_TILE,      /* GET /tiles/{id}/{z}/{x}/{y}.{png|counts}[?t0=&t1=[&t0b=&t1b=]&max=&v=] */
    ROUTE_COUNT,     /* GET /api/datasets/{id}/count?(bbox=w,s,e,n|poly=lon0,lat0,...)[&t0=&t1=] */
    ROUTE_HISTOGRAM, /* GET /api/datasets/{id}/histogram?(bbox=w,s,e,n|poly=lon0,lat0,...)&bins=64|128|256 */
    ROUTE_HOTSPOTS,  /* GET /api/datasets/{id}/hotspots[?bbox=w,s,e,n][&t0=&t1=][&t0b=&t1b=][&k=1..8][&v=] */
    ROUTE_ZONAL,     /* GET /api/datasets/{id}/zonal[?zones=SET[&t0=&t1=][&every=SECONDS][&zone=ID][&format=json|csv|gpzone][&zv=]] */
    ROUTE_EXPORT,    /* GET /api/datasets/{id}/export.csv?(bbox=...|poly=...)[&limit=N][&t0=&t1=][&include_time=1] */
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
    uint64_t limit;              /* ROUTE_EXPORT: at most this many rows */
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
    uint64_t every;                /* seconds, or 0 */
    enum { ZONAL_JSON, ZONAL_CSV, ZONAL_SHAPES } format;
};

/* The decoded ?poly= text goes to poly_text (SERVER_POLY_BUF bytes), which must live as long as the route. Of a text that is
 * too long, one character more than allowed is kept: area_parse_poly_msg() then says so. With NULL, a request with ?poly= gets
 * 400. */
struct route server_route(const char *method, const char *target, const struct dataset *datasets, size_t count,
                          char *poly_text);

enum server_head_status {
    SERVER_HEAD_INCOMPLETE = 0, /* need more bytes */
    SERVER_HEAD_OK = 1,         /* parsed & routed cleanly */
    SERVER_HEAD_ERROR = 2       /* immediate HTTP error (400/403/405/414/431) */
};

struct server_head_state {
    size_t used;
    size_t scan_pos;
    int skipped_leading_crlf;
    char *poly_text; /* as for server_route() */
};

enum server_http_method {
    SERVER_METHOD_GET = 0,
    SERVER_METHOD_HEAD = 1,
    SERVER_METHOD_OTHER = 2
};

struct server_head_decision {
    enum server_head_status status;
    int error_code;        /* 400, 403, 405, 414, 431 on SERVER_HEAD_ERROR */
    const char *error_msg; /* error detail on SERVER_HEAD_ERROR */
    enum server_http_method method_kind;
    int is_head;
    int is_options;        /* 1 when OPTIONS preflight allowed via --cors */
    int http11;
    int keep_alive;        /* negotiated keep-alive before SERVER_KEEPALIVE_MAX cap */
    size_t head_len;       /* bytes consumed (preserves buf[head_len..used) pipelined suffix) */
    size_t headers_off;
    size_t headers_len;
    size_t host_off;       /* validated Host header slice inside buf (0 when absent in HTTP/1.0) */
    size_t host_len;
    struct route route;
};

/* Pure production HTTP/1.1 incremental head framing, smuggling rejection, host check, and routing
 * decision (called directly by the poll() reactor and fuzzed directly by fuzz_http, step 29). */
void server_head_decide(char *buf, struct server_head_state *st, const struct dataset *datasets, size_t count,
                        struct server_head_decision *out);
void server_head_decide_opts(char *buf, struct server_head_state *st, const struct dataset *datasets, size_t count,
                             const char *const *allow_hosts, size_t allow_host_count, int allow_cors,
                             struct server_head_decision *out);
int server_headers_match_etag(const char *headers, size_t headers_len, const char *strong_etag);

struct server_opts {
    struct blkcache *cache;         /* optional shared cache handle for /metrics gauges and manifest reloads */
    int access_log;                 /* 1 when --access-log is enabled */
    const char *cors_origin;        /* optional --cors ORIGIN (<= 128 printable ASCII, no spaces/controls) */
    const char *const *allow_hosts; /* optional extra allowed Host header hostnames (up to 16) */
    size_t allow_host_count;
    int public_cache;               /* 1 when --public-cache switches versioned (?v=) tiles to public */
    const char *frame_origin;       /* optional --allow-frame-origin ORIGIN for CSP frame-ancestors */
    const char *basemap;            /* optional --basemap URL or "none", checked by the caller */
    const char *basemap_credit;     /* optional --basemap-credit TEXT (default: the URL's host) */
};

/* 1 if `s` is a safe http(s)://host[:port] origin for CSP frame-ancestors (no path/query/whitespace/semicolons). */
int server_valid_frame_origin(const char *s);

/* Listens on host:port (port 0: any free port) and serves until killed. A client has `timeout` seconds
 * to send its whole request, min(timeout, 2) seconds idle between keep-alive requests, and 6 × timeout to
 * read a non-export answer (an export: any time, but no pause of more than 3 × timeout and at least
 * SERVER_EXPORT_MIN_BPS sustained after the initial grace window). Prints "gpstiles serve: http://HOST:PORT/"
 * as the first line on stdout once listening. Returns 1 after printing why if it can't listen. */
int server_run(const char *host, unsigned port, unsigned timeout, const struct dataset *datasets, size_t count);
int server_run_opts(const char *host, unsigned port, unsigned timeout, const struct dataset *datasets, size_t count,
                    const struct server_opts *opts);

#endif
