/* server.h: the read-only web server (DESIGN §7, §9.2): the map page, map tiles, counts and CSV exports for
 * up to 32 .gpt/.gpt2 files over HTTP/1.1 (GET and HEAD) with a poll() reactor, a pool of workers for tiles and questions,
 * isolated export pool, HTTP/1.1 keep-alive, and ETag/Cache-Control/304 conditional requests. */
#ifndef SERVER_H
#define SERVER_H

#include <stddef.h>
#include <stdint.h>

#include "answer.h"
#include "route.h"

#define SERVER_MAX_DATASETS 32
#ifndef SERVER_MAX_CONNECTIONS
#define SERVER_MAX_CONNECTIONS 1024 /* open at the same time, if the process may have so many files; */
#endif
#define SERVER_MIN_CONNECTIONS 128  /* and so many in any case */
#define SERVER_LEAST_WORKERS 8     /* server_workers() */
#define SERVER_MOST_WORKERS 64
#ifndef SERVER_LONG_NS
#define SERVER_LONG_NS 2000000     /* Whoever works for longer on an answer needs a place for that, and ends if there is none. From three threads on there are fewer places than threads, so who asks for little always finds one. */
#endif
#define SERVER_LONG(workers) ((workers) - ((workers) < 3u ? 0u : (workers) < 10u ? 1u : (workers) / 5u)) /* So many places there are (if there are only two threads, a short answer may have to wait for a tile), */
#define SERVER_LONG_COUNTS(workers) ((workers) / 2u)  /* and so many of them for those who count points: the others are for a map's tiles. */
#define SERVER_COUNTING(workers) ((workers) * 3u / 4u) /* So many may count at the same time at all: so there is always somebody for a tile, and for a short count beside the long ones, too. */
#define SERVER_COUNTS(connections) (((connections) * 3u + 3u) / 4u) /* so many questions that count may be there at once, waiting or being answered (one more gets a 503): the other connections are for
                                                                everybody else */
#ifndef SERVER_MAX_UNREAD
#define SERVER_MAX_UNREAD (UINT64_C(512) << 20) /* so many bytes of answers may wait for clients that read slowly, or not at all */
#endif
#define SERVER_MAX_FILES 10240     /* so many files the process asks the system for: enough for all connections, 32 manifests and their zones (macOS doesn't promise more) */
#define SERVER_MAX_EXPORTS 4       /* isolated worker pool for CSV exports */
#define SERVER_EXPORT_QUEUE 4      /* bounded waiting slots for exports (excess beyond 8 gets 503) */
#define SERVER_EXPORT_MIN_BPS 4096u /* slow-export byte-rate floor (bytes/s) */
#define SERVER_KEEPALIVE_MAX 100   /* max requests handled on one persistent connection */
#define SERVER_MAX_REQUEST 8192    /* request line + headers, bytes */
#define SERVER_TIMEOUT_SECONDS 10  /* default for the whole request; --timeout changes it */
#define SERVER_MAX_ALLOW_HOSTS 16  /* max --allow-host entries */
#define SERVER_MAX_CORS_ORIGIN 128 /* max --cors ORIGIN length */

struct blkcache;

/* For all answers but exports there are as many threads as processors and a quarter more, from 8 to 64. In a container that may only use some of the processors (`limited`) there is one more than
 * those: when its threads have used up its share of a tenth of a second, all of them stand still for the rest of it. */
unsigned server_workers(unsigned processors, int limited);
/* There is no room for a new answer of `size` bytes. An older one waits for its client, who has not read `left` of its `whole` bytes yet, and has `until` of `time` milliseconds left. So many bytes they would have to read in the
 * whole time if they went on as fast as they must from now on. 0: the older one keeps its place, as its client isn't behind by more than a fiftieth of the time (the first bytes take a while), or would have to read less than a tenth
 * more than `size` (else those who ask for the same again and again would get each other's places, and nobody else any). */
uint64_t server_hurry(uint64_t left, uint64_t whole, uint64_t until, uint64_t time, uint64_t size);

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

enum server_kind { SERVER_QUICK, SERVER_COUNT, SERVER_LONG_ONE, SERVER_LONG_COUNT };

/* Those who wait for a worker, the oldest one first. But while as many count points as may, whoever wants something else goes before those who want to count, too; and while all places for long answers
 * are taken, everybody else goes before those who need one. */
struct server_api_queue {
    void *items[SERVER_MAX_CONNECTIONS];
    unsigned char kind[SERVER_MAX_CONNECTIONS];
    size_t count, waiting_counts, waiting_longs;
};
/* (Each connection waits for one answer at a time, so there is always room.) */
void server_apiq_push(struct server_api_queue *q, void *item, enum server_kind kind);
/* Only those whose kind is in `kinds`: 1u << kind, or several of these. */
void *server_apiq_pop(struct server_api_queue *q, unsigned kinds);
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
    unsigned workers;               /* --workers: so many threads answer; 0: as it suits the processors (SERVER_LEAST_WORKERS to SERVER_MOST_WORKERS) */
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
