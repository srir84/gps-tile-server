/* server.h: the read-only web server (DESIGN §7, §9.2): the map page, map tiles, counts and CSV exports for
 * up to 32 .gpt/.gpt2 files over HTTP/1.1 (GET and HEAD) with a poll() reactor, fixed tile/API worker pool,
 * isolated export pool, HTTP/1.1 keep-alive, and ETag/Cache-Control/304 conditional requests. */
#ifndef SERVER_H
#define SERVER_H

#include <stddef.h>
#include <stdint.h>

#include "answer.h"
#include "route.h"

#define SERVER_MAX_DATASETS 32
#define SERVER_MAX_CONNECTIONS 128 /* reactor-managed concurrent open sockets */
#define SERVER_API_WORKERS 8       /* fixed worker pool for static files, JSON, tiles and counts */
#define SERVER_MAX_COUNTS 4        /* cap /count workers so at least 4 workers stay reserved for tiles */
#define SERVER_COUNT_WAIT_CAP 16   /* cap queued /count waiters (excess gets 503 + Retry-After) */
#define SERVER_TILE_WAIT_CAP 80    /* cap queued tiles of chosen points: with them, too, there is room for other connections */
#define SERVER_MAX_EXPORTS 4       /* isolated worker pool for CSV exports */
#define SERVER_EXPORT_QUEUE 4      /* bounded waiting slots for exports (excess beyond 8 gets 503) */
#define SERVER_EXPORT_MIN_BPS 4096u /* slow-export byte-rate floor (bytes/s) */
#define SERVER_KEEPALIVE_MAX 100   /* max requests handled on one persistent connection */
#define SERVER_MAX_REQUEST 8192    /* request line + headers, bytes */
#define SERVER_TIMEOUT_SECONDS 10  /* default for the whole request; --timeout changes it */
#define SERVER_MAX_ALLOW_HOSTS 16  /* max --allow-host entries */
#define SERVER_MAX_CORS_ORIGIN 128 /* max --cors ORIGIN length */

struct blkcache;

/* Pure reactor decision helper: returns 1 iff a healthy tile response originally eligible for
 * `immutable` caching must be downgraded to `private, no-cache` because a ctime-only event bumped
 * `ds_gen` while the worker was running (Step 28). */
int server_tile_should_downgrade(int v_match, int status, uint64_t dispatch_gen, uint64_t ds_gen, int corrupt,
                                 int mutated);

/* Then its head is changed in place: Cache-Control says `private, no-cache`, all the rest stays. Returns the head's new size, which
 * is never larger; a head without a longer Cache-Control stays as it is. */
size_t server_head_downgrade(char *head, size_t size);

/* Pure token-bucket slow-export rate-floor helper (Step 27): deducts `elapsed_ms`, refills from `bytes_sent`
 * at `min_bps` bytes/sec (carrying fractional byte-milliseconds in `*rem_bms` when non-NULL so small partial
 * writes sustaining exactly `min_bps` lose zero credit), capped to `max_credit_ms`. Returns 0 if credit > 0, else -1. */
int server_export_rate_step(int64_t *credit_ms, uint64_t *rem_bms, int64_t max_credit_ms, int64_t elapsed_ms,
                            size_t bytes_sent, uint64_t min_bps);

/* Pure bounded API wait queue enforcing the two WAIT_CAPs and oldest-admissible FIFO pop so /count
 * waiters never head-of-line block tiles when the 4-of-8 /count cap is active (Step 27). */
struct server_api_queue {
    void *items[SERVER_MAX_CONNECTIONS];
    unsigned char is_count[SERVER_MAX_CONNECTIONS];
    size_t count;
    size_t waiting_counts, waiting_tiles;
};
/* is_count: 1 for a question that counts, 2 for a tile of chosen points. That one takes a count's worker, too, but more of them may wait, as a map asks for many at once. */
int server_apiq_push(struct server_api_queue *q, void *item, int is_count);
void *server_apiq_pop(struct server_api_queue *q, int allow_count);
void server_apiq_remove(struct server_api_queue *q, const void *item);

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
