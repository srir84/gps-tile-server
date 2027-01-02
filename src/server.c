/* server.c: the web server declared in server.h (DESIGN §7, §9.2). */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE /* sockets, pthreads, strncasecmp, gmtime_r, fstatat, O_DIRECTORY, AT_SYMLINK_NOFOLLOW */
#else
#define _POSIX_C_SOURCE 200809L /* sockets, pthreads, strncasecmp, gmtime_r, fstatat, O_DIRECTORY with -std=c11 */
#endif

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
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#ifdef __APPLE__
#include <mach/mach.h>
#else
#include <sys/ioctl.h>
#endif

#include "cache.h"
#include "cli.h"
#include "manifest.h"
#include "radix.h"
#include "render.h"
#include "sys.h"
#include "threadctx.h"
#include "unpack.h"
#include "version.h"
#include "zones.h"

#ifndef GPSTILES_VERSION
#define GPSTILES_VERSION "2.3.1-dev"
#endif
#ifndef GPSTILES_RENDER_SRC_HASH
#define GPSTILES_RENDER_SRC_HASH "unknown"
#endif

/* ---- Small parts that tests try by themselves ---- */

static int valid_port_str(const char *p, size_t len)
{
    if (len == 0u || len > 5u || p[0] == '0')
        return 0;
    unsigned long pv = 0u;
    for (size_t i = 0u; i < len; i++) {
        if (p[i] < '0' || p[i] > '9')
            return 0;
        pv = pv * 10u + (unsigned long)(p[i] - '0');
    }
    return pv >= 1u && pv <= 65535u;
}

int server_valid_frame_origin(const char *s)
{
    if (s == NULL)
        return 0;
    size_t len = strlen(s);
    if (len == 0u || len > SERVER_MAX_CORS_ORIGIN)
        return 0;
    const char *p = NULL;
    if (len > 7u && memcmp(s, "http://", 7u) == 0)
        p = s + 7u;
    else if (len > 8u && memcmp(s, "https://", 8u) == 0)
        p = s + 8u;
    else
        return 0;
    const char *end = s + len;
    const char *port = memchr(p, ':', (size_t)(end - p));
    const char *hend = port != NULL ? port : end;
    if (hend == p || *p == '.' || *p == '-' || hend[-1] == '.' || hend[-1] == '-')
        return 0;
    for (const char *q = p; q < hend; q++) {
        char c = *q;
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
        if (!ok || (c == '.' && q > p && q[-1] == '.'))
            return 0;
    }
    if (port == NULL)
        return 1;
    return valid_port_str(port + 1, (size_t)(end - (port + 1)));
}

int server_export_rate_step(int64_t *credit_ms, uint64_t *rem_bms, int64_t max_credit_ms, int64_t elapsed_ms,
                            size_t bytes_sent, uint64_t min_bps)
{
    if (credit_ms == NULL || max_credit_ms <= 0 || min_bps == 0u)
        return -1;
    if (elapsed_ms > 0) {
        if (*credit_ms < INT64_MIN + elapsed_ms)
            *credit_ms = INT64_MIN;
        else
            *credit_ms -= elapsed_ms;
    }
    if (bytes_sent > 0u) {
        uint64_t b = (uint64_t)bytes_sent;
        uint64_t rem = rem_bms != NULL ? (*rem_bms % min_bps) : 0u;
        uint64_t refill = 0u;
        if (b > (UINT64_MAX - rem) / 1000u) {
            refill = (uint64_t)max_credit_ms;
            rem = 0u;
        } else {
            uint64_t num = rem + b * 1000u;
            refill = num / min_bps;
            rem = num % min_bps;
        }
        if (refill >= (uint64_t)max_credit_ms || *credit_ms > max_credit_ms - (int64_t)refill) {
            *credit_ms = max_credit_ms;
            rem = 0u;
        } else {
            *credit_ms += (int64_t)refill;
        }
        if (rem_bms != NULL)
            *rem_bms = rem;
    }
    return *credit_ms > 0 ? 0 : -1;
}

uint64_t server_hurry(uint64_t left, uint64_t whole, uint64_t until, uint64_t time, uint64_t size)
{
    const uint64_t hurry = left * time / (until + 1u);
    return left * time > whole * (until + time / 50u) && hurry > size + size / 10u ? hurry : 0u;
}

unsigned server_workers(unsigned processors, int limited)
{
    const unsigned more = processors * 5u / 4u, n = limited ? processors + 1u : more < SERVER_LEAST_WORKERS ? SERVER_LEAST_WORKERS : more;
    return n < SERVER_MOST_WORKERS ? n : SERVER_MOST_WORKERS;
}

void server_apiq_push(struct server_api_queue *q, void *item, enum server_kind kind)
{
    q->items[q->count] = item;
    q->kind[q->count++] = (unsigned char)kind;
    q->waiting_counts += kind % 2u;
    q->waiting_longs += kind / 2u;
}

static void *take_out(struct server_api_queue *q, size_t i)
{
    void *const item = q->items[i];
    q->waiting_counts -= q->kind[i] % 2u;
    q->waiting_longs -= q->kind[i] / 2u;
    q->count--;
    memmove(q->items + i, q->items + i + 1u, (q->count - i) * sizeof *q->items);
    memmove(q->kind + i, q->kind + i + 1u, q->count - i);
    return item;
}

void *server_apiq_pop(struct server_api_queue *q, unsigned kinds)
{
    for (size_t i = 0u; q != NULL && i < q->count; i++) {
        if ((kinds >> q->kind[i] & 1u) != 0u)
            return take_out(q, i);
    }
    return NULL;
}

void server_apiq_remove(struct server_api_queue *q, const void *item)
{
    for (size_t i = 0u; q != NULL && item != NULL && i < q->count; i++) {
        if (q->items[i] == item) {
            (void)take_out(q, i);
            return;
        }
    }
}

/* ---- Time and sockets ---- */

#define SECOND INT64_C(1000000000)

static int64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * SECOND + t.tv_nsec;
}

/* 0 exactly when the time has come. */
static int ms_left(int64_t deadline)
{
    const int64_t left = deadline - now_ns();
    return left <= 0 ? 0 : left >= 3600 * SECOND ? 3600000 : (int)((left + 999999) / 1000000);
}

/* 1: ready, or broken, which the next read or write tells; 0: not in time. */
static int wait_for(int fd, short events, int ms)
{
    const int64_t end = now_ns() + (int64_t)ms * 1000000;
    for (;;) {
        struct pollfd p = {fd, events, 0};
        const int ready = poll(&p, 1, ms_left(end));
        if (ready >= 0 || errno != EINTR)
            return ready;
    }
}

/* Who reads an export. One who takes fewer than SERVER_EXPORT_MIN_BPS for long is cut off. */
struct client {
    int fd;
    int idle; /* seconds, once the rows go out: each write moves the deadline that far away */
    int64_t deadline;
    int64_t credit_ms, most_ms; /* how much longer it may be too slow, and at most; most_ms 0: there is no limit yet */
    int64_t rest_ns;            /* less than a millisecond, for the next time */
    uint64_t rest_bms;          /* the same of the bytes: server_export_rate_step() */
    uint64_t sent;
    int too_slow;
};

static int send_all(struct client *c, const void *data, size_t size, int rows)
{
    const char *p = data;
    while (size > 0u) {
        const int64_t begin = now_ns();
        int wait = ms_left(c->deadline);
        if (c->most_ms > 0 && c->credit_ms < wait)
            wait = (int)c->credit_ms;
        const int ready = wait_for(c->fd, POLLOUT, wait);
        const ssize_t sent = ready == 1 ? write(c->fd, p, size) : 0;
        const int again = sent < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK);
        if (sent > 0)
            c->sent += (uint64_t)sent;
        if (c->most_ms > 0) {
            const int64_t ns = now_ns() - begin + c->rest_ns;
            c->rest_ns = ns % 1000000;
            if (server_export_rate_step(&c->credit_ms, &c->rest_bms, c->most_ms, ns / 1000000, rows && sent > 0 ? (size_t)sent : 0u, SERVER_EXPORT_MIN_BPS) != 0 ||
                ready == 0) {
                c->too_slow = 1;
                return -1;
            }
        }
        if (again)
            continue;
        if (sent <= 0)
            return -1;
        p += sent;
        size -= (size_t)sent;
        if (c->idle > 0)
            c->deadline = now_ns() + c->idle * SECOND;
    }
    return 0;
}

/* ---- Names of requests and answers, for both logs and /metrics ---- */

/* In the order of enum route_kind; .counts tiles are counted apart from pictures, and everything that is refused before it is known to ask
 * for something is an error. */
enum { M_COUNTS = ROUTE_TILE + 1, M_OPTIONS = ROUTE_HEALTHZ + 2, M_ERROR, M_KINDS };

static const char KINDS[][12] = {"file",  "datasets", "dataset", "tilejson", "tile",    "counts_tile", "count",   "histogram", "hotspots",    "zonal",
                                 "values", "export",   "metrics", "healthz",  "options", "error",       "not_found", "bad_request", "bad_method"};

static unsigned metric_of(const struct route *r)
{
    return r->kind > ROUTE_HEALTHZ ? M_ERROR : (unsigned)r->kind + (r->kind > ROUTE_TILE || (r->kind == ROUTE_TILE && r->tile_fmt == 1u) ? 1u : 0u);
}

/* In the order of /metrics. */
static const char STATUS[][36] = {"200 OK", "204 No Content", "304 Not Modified", "400 Bad Request", "403 Forbidden", "404 Not Found", "405 Method Not Allowed",
                                  "408 Request Timeout", "409 Conflict", "414 URI Too Long", "422 Unprocessable Content", "431 Request Header Fields Too Large",
                                  "500 Internal Server Error", "503 Service Unavailable"};
#define STATUSES (sizeof STATUS / sizeof STATUS[0])

static size_t status_index(int status)
{
    size_t i = 0u;
    while (i + 1u < STATUSES && atoi(STATUS[i]) != status)
        i++;
    return i;
}

/* ---- Threads ---- */

/* A lock, the signal that wakes whoever waits under it, and whether they are to end. */
struct gate {
    pthread_mutex_t lock;
    pthread_cond_t wake;
    int ready, stop;
};

static int gate_open(struct gate *g)
{
    if (pthread_mutex_init(&g->lock, NULL) != 0)
        return -1;
    if (pthread_cond_init(&g->wake, NULL) != 0) {
        pthread_mutex_destroy(&g->lock);
        return -1;
    }
    g->ready = 1;
    return 0;
}

static void gate_stop(struct gate *g)
{
    pthread_mutex_lock(&g->lock);
    g->stop = 1;
    pthread_cond_broadcast(&g->wake);
    pthread_mutex_unlock(&g->lock);
}

static void gate_close(struct gate *g)
{
    if (g->ready) {
        pthread_cond_destroy(&g->wake);
        pthread_mutex_destroy(&g->lock);
    }
}

/* ---- Lines on stderr ---- */

/* A thread of its own writes them, so that nobody who answers requests waits for a slow reader. Errors go through a short list under a
 * lock, and always first; --access-log's lines through a longer ring without a lock, which only the reactor fills. */
#define LOG_ERRORS 64u
#define LOG_ERROR_SIZE 640u
#define LOG_LINES 1024u
#define LOG_LINE_SIZE 256u
#define LOG_AT_ONCE 64u

struct log {
    struct gate gate;
    char errors[LOG_ERRORS][LOG_ERROR_SIZE]; /* each line ends with its '\n', and has no other one */
    size_t first, count;
    uint64_t lost; /* since the last one that found room */
    _Atomic uint64_t errors_lost, lines_lost; /* in all */
    char (*lines)[LOG_LINE_SIZE]; /* NULL without --access-log */
    _Atomic size_t taken, added;  /* numbers of lines: the first one is the logger's, the second one the reactor's */
    _Atomic int asleep;
};

static void log_write(struct log *q, const char *p, size_t size)
{
    while (size > 0u) {
        const ssize_t written = write(STDERR_FILENO, p, size);
        if (written > 0) {
            p += written;
            size -= (size_t)written;
        } else if (written == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
            return;
        } else if (errno != EINTR) {
            struct pollfd full = {STDERR_FILENO, POLLOUT, 0};
            pthread_mutex_lock(&q->gate.lock);
            const int stop = q->gate.stop;
            pthread_mutex_unlock(&q->gate.lock);
            if (stop || (poll(&full, 1, 100) > 0 && (full.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0))
                return;
        }
    }
}

static size_t line_size(const char *line, size_t room)
{
    return (size_t)((const char *)memchr(line, '\n', room) - line) + 1u;
}

static void *log_main(void *arg)
{
    struct log *const q = arg;
    char text[LOG_AT_ONCE * LOG_LINE_SIZE];
    for (;;) {
        size_t size = 0u;
        pthread_mutex_lock(&q->gate.lock);
        const int stop = q->gate.stop;
        if (q->count > 0u) {
            size = line_size(q->errors[q->first], LOG_ERROR_SIZE);
            memcpy(text, q->errors[q->first], size);
            q->first = (q->first + 1u) % LOG_ERRORS;
            q->count--;
        }
        pthread_mutex_unlock(&q->gate.lock);
        size_t line = atomic_load_explicit(&q->taken, memory_order_relaxed);
        if (size == 0u) {
            const size_t added = atomic_load_explicit(&q->added, memory_order_acquire);
            for (unsigned n = 0u; n < LOG_AT_ONCE && line != added; n++, line++) {
                const char *const from = q->lines[line % LOG_LINES];
                const size_t length = line_size(from, LOG_LINE_SIZE);
                memcpy(text + size, from, length);
                size += length;
            }
            atomic_store_explicit(&q->taken, line, memory_order_release);
        }
        if (size > 0u) {
            log_write(q, text, size);
            continue;
        }
        if (stop)
            return NULL;
        pthread_mutex_lock(&q->gate.lock);
        atomic_store(&q->asleep, 1);
        if (q->count == 0u && !q->gate.stop && atomic_load(&q->added) == line) {
            struct timespec soon; /* the reactor never waits for the lock, so it may have to let the signal be */
            clock_gettime(CLOCK_REALTIME, &soon);
            soon.tv_nsec += 20000000L;
            if (soon.tv_nsec >= 1000000000L) {
                soon.tv_sec++;
                soon.tv_nsec -= 1000000000L;
            }
            if (q->lines != NULL)
                (void)pthread_cond_timedwait(&q->gate.wake, &q->gate.lock, &soon);
            else
                pthread_cond_wait(&q->gate.wake, &q->gate.lock);
        }
        atomic_store(&q->asleep, 0);
        pthread_mutex_unlock(&q->gate.lock);
    }
}

/* In a line there is only printable ASCII, and no '"' but the ones around a value. */
static void log_text(char *out, size_t room, const char *text)
{
    size_t n = 0u;
    for (; text != NULL && text[n] != '\0' && n + 1u < room; n++)
        out[n] = text[n] < ' ' || text[n] > '~' || text[n] == '"' ? ' ' : text[n];
    out[n] = '\0';
}

static void log_time(char out[24])
{
    (void)text_utc((int64_t)time(NULL), out, 24u);
}

/* Ends a line that snprintf() wrote, also one that it had to cut. */
static void log_end(char *line, size_t room, int n)
{
    const size_t end = n < 0 ? 0u : (size_t)n < room - 1u ? (size_t)n : room - 2u;
    memcpy(line + end, "\n", 2u);
}

/* Never waits. What finds no room is counted, and the next line that does tells how many. */
static void log_event(struct log *q, int status, const struct route *r, const char *reason, const char *detail)
{
    char when[24], why[96], more[192], tile[64] = "", lost[40] = "";
    log_time(when);
    log_text(why, sizeof why, reason);
    log_text(more, sizeof more, detail);
    if (r->kind == ROUTE_TILE)
        snprintf(tile, sizeof tile, " z=%u x=%" PRIu32 " y=%" PRIu32, r->zoom, r->x, r->y);
    pthread_mutex_lock(&q->gate.lock);
    if (q->count == LOG_ERRORS) {
        q->lost++;
        atomic_fetch_add(&q->errors_lost, 1u);
    } else {
        char *const line = q->errors[(q->first + q->count++) % LOG_ERRORS];
        if (q->lost > 0u)
            snprintf(lost, sizeof lost, " dropped=%" PRIu64, q->lost);
        q->lost = 0u;
        log_end(line, LOG_ERROR_SIZE,
                snprintf(line, LOG_ERROR_SIZE, "gpstiles serve: ts=%s status=%d route=%s dataset=%s%s reason=\"%s\"%s%s%s%s", when, status,
                         KINDS[r->kind > ROUTE_HEALTHZ ? r->kind + 3u : r->kind > ROUTE_TILE ? r->kind + 1u : (unsigned)r->kind], r->dataset != NULL ? r->dataset->id : "-", tile, why,
                         more[0] != '\0' ? " detail=\"" : "", more, more[0] != '\0' ? "\"" : "", lost));
        pthread_cond_signal(&q->gate.wake);
    }
    pthread_mutex_unlock(&q->gate.lock);
}

/* Only the reactor's thread adds these, and it never waits either. */
static void log_request(struct log *q, enum server_http_method method, unsigned kind, const struct dataset *d, int status, uint64_t bytes, uint64_t us, int is_inline)
{
    if (q->lines == NULL)
        return;
    const size_t added = atomic_load_explicit(&q->added, memory_order_relaxed);
    if (added - atomic_load_explicit(&q->taken, memory_order_acquire) == LOG_LINES) {
        atomic_fetch_add(&q->lines_lost, 1u);
        return;
    }
    char when[24];
    log_time(when);
    char *const line = q->lines[added % LOG_LINES];
    log_end(line, LOG_LINE_SIZE,
            snprintf(line, LOG_LINE_SIZE, "gpstiles access: ts=%s method=%s route=%s dataset=%s status=%d bytes=%" PRIu64 " dur_us=%" PRIu64 " inline=%d", when,
                     method == SERVER_METHOD_HEAD ? "HEAD" : method == SERVER_METHOD_GET ? "GET" : "OTHER", KINDS[kind], d != NULL ? d->id : "-", status, bytes, us, is_inline));
    atomic_store(&q->added, added + 1u);
    if (atomic_load(&q->asleep) != 0 && pthread_mutex_trylock(&q->gate.lock) == 0) {
        pthread_cond_signal(&q->gate.wake);
        pthread_mutex_unlock(&q->gate.lock);
    }
}

/* ---- What is served ---- */

/* One version of a dataset: its open files, and what is known of them. A .gpt or .gpt2 has one for good, a .gpsm gets a new one whenever
 * its manifest is replaced. The reactor counts who uses it; the last one to let go hands it to the reload worker, which closes the files. */
struct view {
    uint32_t users;
    struct source src;
    int owned;    /* whether src.man is closed with it */
    uint32_t fds; /* what it takes of the server's budget of open files */
    char *json;   /* /api/datasets/{id} */
    size_t json_size;
    char json_etag[SERVER_ETAG_SIZE];
    _Atomic int corrupt, mutated;               /* for good: every question gets a 500 */
    _Atomic uint64_t heads_asked, heads_right;  /* somebody touched a file (only its ctime is new): the next question reads the heads again */
    uint64_t gen, touched;                      /* the reactor's: a new number after each event, and the one of the last touch */
    struct tilefile_stat_snap seen[1 + MANIFEST_MAX_FILES]; /* the reactor's: first the .gpt2 or the manifest, then the segments */
    struct view *next;
};

struct ds_state {
    int dir_fd;       /* of the folder that its file was opened in, or -1 */
    const char *base; /* its name there */
    struct view *view;
    int reloading, again;              /* a .gpsm is being opened anew; and it was replaced once more meanwhile */
    int64_t retry_at;                  /* not before this time */
    struct tilefile_stat_snap refused; /* a manifest that couldn't be opened isn't tried again until it changes */

    /* From the reactor to the reload worker and back. `reload` changes under the gate's lock and says whose the others are. */
    enum { RELOAD_NONE, RELOAD_ASKED, RELOAD_DONE } reload;
    struct view *fresh; /* the new one; without it: why not */
    struct tilefile_stat_snap tried;
    int error; /* 0: the manifest itself is wrong; else it may be right the next time */
    char why[192];
};

/* ---- Connections ---- */

enum conn_state {
    CONN_FREE = 0,
    CONN_READING,     /* a request is coming in, for `timeout` seconds at most */
    CONN_IDLE,        /* between two requests */
    CONN_RELOAD_WAIT, /* for a .gpsm that is being opened anew */
    CONN_API_WAIT,    /* for a free worker */
    CONN_EXPORT_WAIT,
    CONN_IN_API, /* a worker's, which never touches the socket */
    CONN_IN_EXPORT, /* a worker's, which writes the rows itself */
    CONN_WRITING,
    CONN_LINGER /* our side is shut; what still comes is thrown away, for a second and 64 KiB */
};

struct conn { /* (What is used most stands first and the long texts last: with short ways to the others the program is smaller.) */
    int fd;
    enum conn_state state;
    int64_t deadline;
    size_t used, scanned, thrown_away;
    unsigned answered; /* requests before this one */
    int read_closed;   /* nothing more will come, but the client still waits for its answer */
    int more;          /* the next request may lie in `buf` already */
    int skipped_crlf;

    /* From here to `buf` everything is zero when a request begins. */
    int status; /* of the answer; 0: there is none yet */
    int keep_alive;
    size_t head_size, body_size, sent;
    char *owned;       /* the answer's body, if it is freed when it is out */
    struct view *view; /* of the dataset that it asks about, or NULL */
    enum server_http_method method;
    int found_damage;
    int takes_long, later; /* it has a place for a long answer; and it has to wait for one */
    int is_inline;         /* the reactor's own answer */
    int fixed;             /* it names the data's version, so its answer stays right for ever */
    int options, http11;
    int has_tag, tag_right; /* `etag` is known before the tile is drawn; and it was found right */
    const char *body;
    int64_t started, work_started; /* when its head was here; and when somebody began to answer it */
    size_t size;                   /* of its head */
    size_t headers_off, headers_size, host_off, host_size;
    size_t di;         /* the dataset's number */
    uint64_t gen;      /* the view's at the beginning */
    uint64_t ticket;   /* of those who wait, the lowest one goes first */
    uint64_t streamed; /* bytes of an export */
    enum { EXPORT_COMPLETE, EXPORT_BROKEN, EXPORT_SLOW } export;
    uint64_t hurry;    /* only for may_wait() */
    uint64_t h1, h2;
    char etag[SERVER_ETAG_SIZE];
    struct route route;
    struct tilefile_explain told;

    char buf[SERVER_MAX_REQUEST + 1];
    char texts[SERVER_TEXTS];   /* what the route's poly_text and where point to */
    char head[2048], text[160]; /* of the answer; `text`: an error's body */
};

/* Connections on their way to workers or back. Each one is in one queue at most, so there is always room. */
struct queue {
    struct gate gate;
    struct conn *items[SERVER_MAX_CONNECTIONS];
    size_t first, count;
};

static void queue_push(struct queue *q, struct conn *c)
{
    pthread_mutex_lock(&q->gate.lock);
    q->items[(q->first + q->count++) % SERVER_MAX_CONNECTIONS] = c;
    pthread_cond_signal(&q->gate.wake);
    pthread_mutex_unlock(&q->gate.lock);
}

/* NULL: there is none, or with `wait` that there won't be any more. */
static struct conn *queue_pop(struct queue *q, int wait)
{
    struct conn *c = NULL;
    pthread_mutex_lock(&q->gate.lock);
    while (wait && q->count == 0u && !q->gate.stop)
        pthread_cond_wait(&q->gate.wake, &q->gate.lock);
    if (q->count > 0u) {
        c = q->items[q->first];
        q->first = (q->first + 1u) % SERVER_MAX_CONNECTIONS;
        q->count--;
    }
    pthread_mutex_unlock(&q->gate.lock);
    return c;
}

/* ---- The server ---- */

#define FORGET_MOST 256u /* files whose blocks the cache throws out one by one; more at once: all blocks */
#define ETAG_SETS 8192u
#define THREADS (SERVER_MOST_WORKERS + SERVER_MAX_EXPORTS + 2u) /* the last two open manifests and write the log */

/* The ETag of a tile that was found right while its data had the number `gen`. */
struct etag_slot {
    uint64_t gen, h1, h2;
};

static const uint32_t STEP_US[] = {100u, 250u, 500u, 1000u, 2000u, 5000u, 10000u, 50000u, 250000u, 1000000u};
#define STEPS (sizeof STEP_US / sizeof STEP_US[0])

/* Why a tile that the client has already was looked at all the same, in the order of /metrics. */
enum { WILDCARD, UNVERIFIED, CORRUPT, MUTATED, TOUCHED, REASONS };

struct metrics {
    uint64_t requests[M_KINDS][STATUSES], within[M_KINDS][STEPS + 1u], ns[M_KINDS]; /* `within`: the last one is for all that took longer */
    uint64_t known, drawn[REASONS], exports[3];
};

struct server_ctx { /* (The small ones stand first, as in struct conn.) */
    /* Fixed once it runs. */
    const struct dataset *datasets;
    size_t count;
    struct blkcache *cache;
    int timeout, idle_timeout, public_cache, cors;
    size_t workers, room; /* so many threads answer, and so many connections may be open; see room_now() */
    int listener;
    int wake[2]; /* a byte in this pipe wakes the reactor */

    /* The reactor's own. (A dataset's `reload` belongs to both.) */
    unsigned crowd; /* somebody waits for a connection, and none is left: counts the requests since then, from 1 on */
    size_t open, top, answering, counting, exporting; /* connections; all of them are below `top`; and busy workers; `counting` are some of `answering` */
    size_t full;
    int64_t full_until;               /* the system has no files for more than `full` connections; then it's asked again */
    uint64_t gens, tickets, reloads; /* the last number given to a view, and to someone who waits; manifests that are being opened */

    /* Shared with the other threads. */
    atomic_uint longs[2]; /* so many places for long answers are taken, and so many of these by those who count */
    _Atomic int forget;
    uint32_t forgotten_n; /* under `forgotten`, as `forgotten_id` */
    _Atomic uint64_t open_files;
    struct view *unused; /* under `reload` */
    char *www[2];        /* the page alone, and with all its files; under `unpacking` */
    struct gate unpacking, forgotten, reload;
    uint64_t forgotten_id[FORGET_MOST];

    /* The large ones, in the same order. */
    const char *const *allow_hosts;
    size_t allow_host_count;
    uint64_t render_fp1, render_fp2, png_before, reads_before, most_files; /* so many files of manifests may be open */
    char cors_lines[384], www_csp[640], basemap_json[1024], default_host[64];
    size_t started;
    pthread_t threads[THREADS];
    struct ds_state ds[SERVER_MAX_DATASETS];
    struct metrics metrics;
    struct etag_slot etags[ETAG_SETS][2];
    struct server_api_queue waiting;
    struct queue to_answer, to_export, done;
    struct log log;
    struct conn connections[SERVER_MAX_CONNECTIONS];
};

static void wake_reactor(const struct server_ctx *s)
{
    const ssize_t unused = write(s->wake[1], "", 1u); /* a full pipe wakes it, too */
    (void)unused;
}

/* ---- Answers ---- */

/* The head of an answer, 0 if it doesn't fit. A type NULL: it has no body; a size UINT64_MAX: nobody knows it yet. `left`: requests that may still
 * come on this connection, or 0 if it ends. `more` are further lines. */
static size_t write_head(const struct server_ctx *s, char *out, size_t room, int status, const char *type, uint64_t size, unsigned left, const char *more)
{
    char date[32] = "Thu, 01 Jan 1970 00:00:00 GMT", length[48] = "", next[64] = "close";
    const time_t now = time(NULL);
    struct tm utc;
    if (gmtime_r(&now, &utc) != NULL)
        (void)strftime(date, sizeof date, "%a, %d %b %Y %H:%M:%S GMT", &utc); /* (nobody sets a locale) */
    if (type != NULL && size != UINT64_MAX)
        snprintf(length, sizeof length, "Content-Length: %" PRIu64 "\r\n", size);
    if (left != 0u)
        snprintf(next, sizeof next, "keep-alive\r\nKeep-Alive: timeout=%d, max=%u", s->idle_timeout, left);
    const int n = snprintf(out, room, "HTTP/1.1 %s\r\nDate: %s\r\n%s%s%s%sX-Content-Type-Options: nosniff\r\nConnection: %s\r\n%s%s\r\n", STATUS[status_index(status)], date,
                           type != NULL ? "Content-Type: " : "", type != NULL ? type : "", type != NULL ? "\r\n" : "", length, next, more, s->cors_lines);
    return n > 0 && (size_t)n < room ? (size_t)n : 0u;
}

/* Whether the client says that it has this already; with NULL, whether it asks to be told so in any case (If-None-Match: *). */
static int client_has(const struct conn *c, const char *etag)
{
    return server_headers_match_etag(c->buf + c->headers_off, c->headers_size, etag);
}

/* `owned` is freed when the answer is out, or at once if its body isn't needed. */
static void set_answer(const struct server_ctx *s, struct conn *c, int status, const char *type, const char *more, const char *body, char *owned, uint64_t size)
{
    const int none = status == 304 || status == 204;
    c->status = status;
    c->head_size = write_head(s, c->head, sizeof c->head, status, none ? NULL : type, size, c->keep_alive ? SERVER_KEEPALIVE_MAX - c->answered - 1u : 0u, more);
    if (none || body == NULL || c->method == SERVER_METHOD_HEAD || c->head_size == 0u) {
        free(owned);
        body = owned = NULL;
        size = 0u;
    }
    c->body = body;
    c->owned = owned;
    c->body_size = (size_t)size;
}

static void set_error_told(struct server_ctx *s, struct conn *c, int status, const char *message, const char *detail)
{
    char more[80];
    if (status >= 500)
        log_event(&s->log, status, &c->route, message, detail);
    if (status != 404)
        c->keep_alive = 0;
    snprintf(more, sizeof more, "%s%sCache-Control: no-store\r\n", status == 405 ? "Allow: GET, HEAD" : status == 503 ? "Retry-After: 1" : "",
             status == 405 && s->cors ? ", OPTIONS\r\n" : status == 405 || status == 503 ? "\r\n" : "");
    const int n = snprintf(c->text, sizeof c->text, "%d %s\n", status, message);
    set_answer(s, c, status, "text/plain; charset=utf-8", more, c->text, NULL, n < (int)sizeof c->text ? (uint64_t)n : sizeof c->text - 1u);
}

static void set_error(struct server_ctx *s, struct conn *c, int status, const char *message)
{
    set_error_told(s, c, status, message, tilefile_last_error());
}

/* An answer that the client may have already: then a 304 says so. `about` are lines of the head about the body, `told` ones that a 304 has, too. */
static void answer(const struct server_ctx *s, struct conn *c, const char *etag, const char *kept, const char *about, const char *told, const char *type, const char *body, char *owned,
                   size_t size)
{
    char more[1024];
    const int known = client_has(c, etag);
    snprintf(more, sizeof more, "%sETag: %s\r\nCache-Control: %s\r\n%s", known ? "" : about, etag, kept, told);
    set_answer(s, c, known ? 304 : 200, type, more, body, owned, size);
}

static const char ASK_AGAIN[] = "private, no-cache";

/* How long a browser may keep an answer without asking again: for ever, if the request names the version of the data. */
static APART const char *kept_for(const struct server_ctx *s, const struct conn *c)
{
    return !c->fixed ? ASK_AGAIN : s->public_cache ? "public, max-age=31536000, immutable" : "private, max-age=31536000, immutable";
}

int server_tile_should_downgrade(int v_match, int status, uint64_t dispatch_gen, uint64_t ds_gen, int corrupt, int mutated)
{
    return v_match != 0 && (status == 200 || status == 304) && !corrupt && !mutated && dispatch_gen != ds_gen;
}

size_t server_head_downgrade(char *head, size_t size)
{
    static const char name[] = "\r\nCache-Control: ";
    for (size_t i = 0u; i + sizeof name + sizeof ASK_AGAIN <= size; i++) {
        if (memcmp(head + i, name, sizeof name - 1u) != 0)
            continue;
        char *const at = head + i + sizeof name - 1u, *const end = head + size, *const stop = memchr(at, '\r', (size_t)(end - at));
        if (stop == NULL || (size_t)(stop - at) < sizeof ASK_AGAIN - 1u)
            break;
        memcpy(at, ASK_AGAIN, sizeof ASK_AGAIN - 1u);
        memmove(at + sizeof ASK_AGAIN - 1u, stop, (size_t)(end - stop));
        return size - (size_t)(stop - at) + sizeof ASK_AGAIN - 1u;
    }
    return size;
}

/* What an answer about points says of itself: how long it took, and as X-Snapshot the version of the data, so that whoever puts several answers
 * together sees whether they fit. */
#define TOLD 224u
static void tell(const struct conn *c, char out[TOLD])
{
    const struct tilefile_explain *const x = &c->told;
    char ranks[40] = "", version[SERVER_VTAG_LEN + 16] = "";
    if (!c->is_inline)
        snprintf(ranks, sizeof ranks, ", ranks;desc=\"%" PRIu64 "\"", x->ranks);
    if (c->view->src.v[0] != '\0')
        snprintf(version, sizeof version, "X-Snapshot: %s\r\n", c->view->src.v);
    snprintf(out, TOLD, "Server-Timing: %s;dur=%.3f, reads;desc=\"%" PRIu64 "\", hits;desc=\"%" PRIu64 "\"%s\r\n%s", c->is_inline ? "inline" : "q",
             (double)(now_ns() - c->work_started) / 1e6, x->chunk_reads, x->cache_hits, ranks, version);
}

/* JSON of the reactor's own. Takes over the text. */
static void answer_text(struct server_ctx *s, struct conn *c, struct text *t)
{
    if (t->failed) {
        free(t->data);
        set_error_told(s, c, 500, "out of memory", NULL);
        return;
    }
    server_etag_compute(t->data, t->length, 0, 0u, c->etag);
    answer(s, c, c->etag, kept_for(s, c), "", "", ANSWER_JSON, t->data, t->data, t->length);
}

/* ---- The state of the open files ---- */

/* Blocks of a file that was touched or is damaged: no question asks for them again, and workers throw them out of the cache. */
static void forget(struct server_ctx *s, uint64_t cache_id)
{
    if (cache_id == 0u)
        return; /* a .gpt has none in the cache */
    pthread_mutex_lock(&s->forgotten.lock);
    if (s->forgotten_n < FORGET_MOST)
        s->forgotten_id[s->forgotten_n] = cache_id;
    s->forgotten_n++;
    atomic_store(&s->forget, 1);
    pthread_mutex_unlock(&s->forgotten.lock);
}

static void throw_out(struct server_ctx *s)
{
    uint64_t id[FORGET_MOST];
    if (atomic_load(&s->forget) == 0)
        return;
    pthread_mutex_lock(&s->forgotten.lock);
    const uint32_t n = s->forgotten_n;
    memcpy(id, s->forgotten_id, (n < FORGET_MOST ? n : FORGET_MOST) * sizeof id[0]);
    s->forgotten_n = 0u;
    atomic_store(&s->forget, 0);
    pthread_mutex_unlock(&s->forgotten.lock);
    if (s->cache != NULL && n > FORGET_MOST)
        blkcache_clear(s->cache);
    for (uint32_t i = 0u; s->cache != NULL && n <= FORGET_MOST && i < n; i++)
        blkcache_purge(s->cache, id[i]);
}

static const struct tilefile *file_of(const struct view *v, uint32_t i)
{
    return v->src.man != NULL ? &v->src.man->segs[i].tf : v->src.file;
}

/* What every question about this data is told, or NULL. */
static APART const char *given_up(const struct view *v)
{
    return atomic_load(&v->corrupt) != 0 ? "corrupt dataset" : atomic_load(&v->mutated) != 0 ? "mutated dataset" : NULL;
}

static int heads_right(const struct view *v)
{
    return (v->src.man != NULL ? manifest_verify_open_headers(v->src.man) : tilefile_verify_open_header(v->src.file)) == 0;
}

/* After a touch, the first question makes sure that the files' heads are still the ones that were read when they were opened. */
static int still_right(struct view *v)
{
    const uint64_t asked = atomic_load(&v->heads_asked);
    uint64_t right = atomic_load(&v->heads_right);
    if (asked <= right)
        return 1;
    if (!heads_right(v))
        return 0;
    while (right < asked && !atomic_compare_exchange_weak(&v->heads_right, &right, asked)) {
    }
    return 1;
}

/* Looks at the files themselves, as only an export's worker does: the reactor sees to it for everybody else. */
static const char *wrong_now(struct view *v, int *found_damage)
{
    const char *const bad = given_up(v);
    if (bad != NULL)
        return bad;
    if (still_right(v)) {
        enum tilefile_stat_cmp now;
        if (v->src.man != NULL) {
            struct tilefile_stat_snap seen = v->src.man->manifest_stat;
            now = manifest_check_stat_all(v->src.man, &seen, NULL);
        } else {
            now = tilefile_check_stat(v->src.file);
        }
        if (now == TILEFILE_STAT_MUTATED)
            return "mutated dataset";
        if (now != TILEFILE_STAT_CTIME_ONLY || heads_right(v))
            return NULL;
    }
    *found_damage = 1;
    return "corrupt dataset";
}

/* ---- Workers ---- */

/* The page's files, unpacked (www.h) up to the end of this one; NULL: no memory. The first one who asks for a script waits for all of them, about 0.1 s.
 * The page itself lies in front: a health check, or a deploy that only looks whether the server answers, waits for a tenth of that. */
static const char *www_text(struct server_ctx *s, const struct www_file *file)
{
    /* tools/deploy.sh finds this in a program that has a page. `volatile` keeps it there in one piece. */
    static const char *const volatile script = "src=\"/app.js\"";
    char **www = &s->www[file != www_files];
    pthread_mutex_lock(&s->unpacking.lock);
    if (*www == NULL && (*www = unpack(www_packed, www_packed_size, file != www_files ? www_size : file->at + file->size)) != NULL && strstr(*www, script) == NULL) {
        free(*www);
        *www = NULL;
    }
    const char *const text = *www;
    pthread_mutex_unlock(&s->unpacking.lock);
    return text;
}

static void answer_file(struct server_ctx *s, struct conn *c)
{
    const struct www_file *const f = c->route.file;
    const char *const text = client_has(c, f->etag) ? "" : www_text(s, f);
    if (text == NULL)
        set_error(s, c, 500, "out of memory");
    else
        answer(s, c, f->etag, ASK_AGAIN, "", s->www_csp, f->type, text[0] != '\0' ? text + f->at : text, NULL, f->size);
}

/* The points in each zone of ?zones=, or those zones' shapes, or without it a list of what there is. A table is opened for each request, so a new
 * one is there as soon as gpstiles zones has written it. */
static void ask_zones(const struct server_ctx *s, const struct conn *c, struct answer *a)
{
    const struct route *const r = &c->route;
    const struct source *const src = &c->view->src;
    const struct ds_state *const ds = &s->ds[c->di];
    const int all = r->zones[0] == '\0', can = src->v[0] != '\0' && ds->dir_fd >= 0;
    struct zones_file files[MANIFEST_MAX_SEGMENTS];
    size_t n = 1u;
    if (src->man != NULL)
        n = manifest_zones_files(src->man, files);
    else
        files[0] = (struct zones_file){ds->base, src->fp1, src->fp2, src->file};
    struct text sets = {NULL, 0u, 0u, 0};
    a->type = ANSWER_JSON;
    a->status = 404;
    snprintf(a->why, sizeof a->why, "this dataset can't have zones");
    if (all && can && zones_sets(ds->dir_fd, files[0].name, &sets) != 0) {
        a->status = 500;
        snprintf(a->why, sizeof a->why, "the dataset's folder can't be read");
    }
    if (all)
        text_add(&a->body, "{\"id\":\"%s\",\"zones\":[", src->id);
    for (size_t i = 0u; can && a->status == 404 && i < (all ? sets.length : 1u); i += ZONES_MOST_SET + 1u) {
        const char *const set = all ? sets.data + i : r->zones;
        struct zones_set *const z = zones_open_set(ds->dir_fd, set, !all, files, n, &a->status, a->why, sizeof a->why);
        if (z == NULL)
            continue; /* in the list, 404 is a set that isn't complete */
        if (all) {
            a->status = 404;
            answer_add_set(&a->body, set, z->table[0]->zones.fp1, z->table[0]->zones.fp2, z->table[0]->zones.zones, z->table[0]->zones_bytes);
        } else {
            answer_zones(src, r, (const struct ztable *const *)z->table, n, a);
        }
        zones_close_set(z);
    }
    free(sets.data);
    if (all) {
        text_add(&a->body, "]}\n");
        answer_end(a, a->status == 404 ? 200 : a->status, a->why);
    }
}

/* So many connections may be open now: for a while after the system had no file for one more, only as many as there were then. */
static size_t room_now(const struct server_ctx *s)
{
    return s->full_until != 0 && now_ns() < s->full_until ? s->full : s->room;
}

/* Whether points are counted for the answer. Not all workers do that at the same time, so that some are left for the map. */
static int is_count(const struct conn *c)
{
    const struct route *const r = &c->route;
    return (r->kind >= ROUTE_COUNT && r->kind <= ROUTE_VALUES) || (r->kind == ROUTE_TILE && (r->where != NULL || r->of[0] != '\0'));
}

static void leave_place(struct server_ctx *s, int count)
{
    atomic_fetch_sub(&s->longs[0], 1u);
    atomic_fetch_sub(&s->longs[1], (unsigned)count);
}

static int one_more(atomic_uint *n, size_t most)
{
    unsigned now = atomic_load(n);
    while (now < most && !atomic_compare_exchange_weak(n, &now, now + 1u)) {
    }
    return now < most;
}

/* For an answer that takes long. 1 if there was one more. (Those who count look for one of their own first: who finds none hasn't taken one away from somebody else in the meantime.) */
static int take_place(struct server_ctx *s, int count)
{
    if (count && !one_more(&s->longs[1], SERVER_LONG_COUNTS(s->workers)))
        return 0;
    if (one_more(&s->longs[0], SERVER_LONG(s->workers)))
        return 1;
    atomic_fetch_sub(&s->longs[1], (unsigned)count);
    return 0;
}

static void give_place(struct server_ctx *s, struct conn *c)
{
    if (c->takes_long)
        leave_place(s, is_count(c));
    c->takes_long = 0;
}

struct asked {
    struct server_ctx *s;
    struct conn *c;
};

static int may_go_on(void *ctx)
{
    const struct asked *const a = ctx;
    a->c->takes_long = take_place(a->s, is_count(a->c));
    a->c->later = !a->c->takes_long;
    return a->c->takes_long;
}

/* Everything but exports, without the socket. */
static void answer_request(struct server_ctx *s, struct conn *c)
{
    const struct route *const r = &c->route;
    struct view *const v = c->view;
    struct asked asked = {s, c};
    struct answer a = {.known = c->has_tag && client_has(c, c->etag)};
    char told[TOLD];
    if (r->kind == ROUTE_FILE) {
        answer_file(s, c);
        return;
    }
    memcpy(a.etag, c->etag, sizeof a.etag);
    threadctx_ask_later(SERVER_LONG_NS, c->takes_long ? NULL : may_go_on, &asked);
    if (!still_right(v)) {
        a.rc = AREA_DATA_ERROR;
        answer_end(&a, 500, "corrupt dataset");
    } else if ((r->has_poly || v->src.v[0] == '\0' || r->kind == ROUTE_VALUES || r->kind == ROUTE_ZONAL || r->where != NULL || r->of[0] != '\0') && given_up(v) != NULL) {
        /* (A v1 file is mapped memory: reading one that was cut would end the program. The other questions are quick, and asked all the same: what the
         * log then tells about the damage is worth it.) */
        answer_end(&a, 500, given_up(v));
    } else if (source_moved_on(&v->src, r, a.why, sizeof a.why)) {
        answer_end(&a, 409, a.why);
    } else if (r->kind == ROUTE_ZONAL) {
        ask_zones(s, c, &a);
    } else {
        answer_question(&v->src, r, &a);
    }
    threadctx_ask_later(0, NULL, NULL);
    if (c->later) { /* whatever it is, it isn't the answer */
        free(a.body.data);
        return;
    }
    c->found_damage = a.rc == AREA_DATA_ERROR;
    if (a.status != 200) {
        set_error(s, c, a.status, a.why);
        return;
    }
    c->tag_right = c->has_tag;
    c->fixed |= a.fixed;
    memcpy(c->etag, a.etag, sizeof c->etag);
    tilefile_explain_get(&c->told);
    tell(c, told);
    answer(s, c, c->etag, kept_for(s, c), a.about, told, a.type, a.body.data, a.body.data, a.body.length);
}

/* An export's lines on their way out. */
struct csv {
    struct client *client;
    const struct view *view;
    const char *known; /* what was wrong with the data before the first line, or NULL */
    struct answer_rows rows;
    int chunked, failed;
    uint64_t lines;
    size_t used;
    char data[65536];
};

static int flush_csv(struct csv *out)
{
    char size[24];
    const int n = snprintf(size, sizeof size, "%zx\r\n", out->used);
    if (out->used > 0u && ((out->chunked && send_all(out->client, size, (size_t)n, 0) != 0) || send_all(out->client, out->data, out->used, 1) != 0 ||
                           (out->chunked && send_all(out->client, "\r\n", 2u, 0) != 0)))
        out->failed = 1;
    out->used = 0u;
    return out->failed;
}

/* Adds a point's line, or without one the first line. */
static int add_row(const struct area_row *row, void *context)
{
    struct csv *const out = context;
    size_t n;
    if (++out->lines % 1024u == 0u && given_up(out->view) != out->known)
        return 1; /* somebody has found it out meanwhile: rows that are here already don't show it */
    while ((n = csv_line(&out->rows.form, row, out->data + out->used, sizeof out->data - out->used)) == 0u) {
        if (flush_csv(out) != 0)
            return 1;
    }
    out->used += n;
    return 0;
}

/* Sends the head that is ready, and then the rows. If anything goes wrong on the way, the answer has no end, by which the client sees it. */
static APART void send_rows(struct server_ctx *s, struct conn *c, struct csv *out)
{
    static const char DAMAGED[] = "dataset marked corrupt or mutated";
    struct view *const v = c->view;
    const int idle = 3 * s->timeout;
    struct client to = {.fd = c->fd, .idle = idle, .deadline = now_ns() + idle * SECOND};
    const char *stopped = NULL;
    char why[80];
    out->client = &to;
    out->failed = send_all(&to, c->head, c->head_size, 0) != 0;
    c->head_size = 0u; /* the reactor has nothing to send any more */
    c->export = EXPORT_BROKEN;
    to.credit_ms = to.most_ms = idle < 3 ? 3000 : idle > 30 ? 30000 : idle * 1000;
    if (!out->failed) {
        const int rc = answer_rows_give(&v->src, &out->rows, add_row, out);
        if (rc != AREA_OK) {
            c->found_damage |= rc == AREA_DATA_ERROR;
            stopped = tilefile_last_error();
        } else if (given_up(v) != NULL || (!out->failed && flush_csv(out) == 0 && wrong_now(v, &c->found_damage) != NULL)) {
            stopped = DAMAGED;
        } else if (!out->failed && (!out->chunked || send_all(&to, "0\r\n\r\n", 5u, 0) == 0)) {
            c->export = EXPORT_COMPLETE;
        }
    }
    c->streamed = to.sent;
    if (stopped != NULL) {
        log_event(&s->log, 200, &c->route, "stream_aborted", stopped);
    } else if (to.too_slow) {
        c->export = EXPORT_SLOW;
        snprintf(why, sizeof why, "export rate below %u B/s floor", SERVER_EXPORT_MIN_BPS);
        log_event(&s->log, 200, &c->route, "slow_client", why);
    }
}

/* What is refused, a 304 and a HEAD are ordinary answers, which the reactor sends. */
static void export_csv(struct server_ctx *s, struct conn *c)
{
    const struct route *const r = &c->route;
    struct view *const v = c->view;
    const int strict = r->has_poly || r->where != NULL || r->include_values || r->tracks, any = client_has(c, NULL);
    char why[ANSWER_WHY], more[320];
    c->keep_alive = 0;
    const int moved = source_moved_on(&v->src, r, why, sizeof why);
    const char *bad = moved ? wrong_now(v, &c->found_damage) : given_up(v); /* a damaged dataset is that, whatever version was asked for */
    if (!still_right(v)) {
        c->found_damage = 1;
        bad = "corrupt dataset";
    }
    /* (A v1 file is mapped memory: reading one that was cut would end the program.) */
    if (moved || (bad != NULL && (c->found_damage || strict || v->src.v[0] == '\0'))) {
        set_error(s, c, bad != NULL ? 500 : 409, bad != NULL ? bad : why);
        return;
    }
    struct csv *const out = calloc(1u, sizeof *out);
    const int rc = out == NULL ? AREA_NO_MEMORY : answer_rows_begin(&v->src, r, &out->rows, why);
    /* Look at the open files once more before any answer. (If only a box of one file is asked for, the answer begins all the same and breaks off:
     * tests of steps 20 and 24.) */
    bad = rc == AREA_DATA_ERROR ? NULL : wrong_now(v, &c->found_damage);
    if (bad != NULL && (strict || v->src.man != NULL || any || c->method == SERVER_METHOD_HEAD || rc != AREA_OK || out->rows.total == 0u)) {
        set_error(s, c, 500, bad);
    } else if (rc != AREA_OK) {
        const char *said = why;
        const int status = answer_status(rc, &said);
        c->found_damage |= rc == AREA_DATA_ERROR;
        set_error(s, c, status, said);
    } else if (any) { /* RFC 9110 §13.1.2: "If-None-Match: *" is met by anything that exists, also without an ETag */
        set_answer(s, c, 304, NULL, "Cache-Control: no-store\r\n", NULL, NULL, 0u);
    } else {
        const int n = answer_rows_head(&v->src, &out->rows, more, sizeof more);
        if (c->http11)
            snprintf(more + n, sizeof more - (size_t)n, "Transfer-Encoding: chunked\r\n");
        set_answer(s, c, 200, ANSWER_CSV, more, NULL, NULL, UINT64_MAX);
        out->view = v;
        out->known = given_up(v); /* then the log is to say what exactly is wrong, which only the damaged piece shows */
        out->chunked = c->http11;
        if (c->method != SERVER_METHOD_HEAD && c->head_size != 0u)
            send_rows(s, c, out);
    }
    if (rc == AREA_OK)
        answer_rows_end(&out->rows);
    free(out);
}

/* ---- The workers' loops ---- */

static void worker(struct server_ctx *s, struct queue *from, void (*work)(struct server_ctx *s, struct conn *c))
{
    struct conn *c;
    while ((c = queue_pop(from, 1)) != NULL) {
        c->work_started = now_ns();
        tilefile_clear_error();
        tilefile_explain_reset();
        throw_out(s);
        work(s, c);
        tilefile_explain_get(&c->told);
        queue_push(&s->done, c);
        wake_reactor(s);
    }
}

static void *api_main(void *arg)
{
    struct server_ctx *const s = arg;
    worker(s, &s->to_answer, answer_request);
    return NULL;
}

static void *export_main(void *arg)
{
    struct server_ctx *const s = arg;
    worker(s, &s->to_export, export_csv);
    return NULL;
}

/* The files of a dataset as they are now, or NULL without memory. */
static struct view *view_new(const struct server_ctx *s, size_t di, struct manifest *man, int owned)
{
    const struct dataset *const d = &s->datasets[di];
    struct view *const v = calloc(1u, sizeof *v);
    struct text t = {NULL, 0u, 0u, 0};
    if (v == NULL)
        return NULL;
    v->users = 1u;
    v->src = (struct source){.id = d->id, .file = &d->file, .man = man, .render_fp1 = s->render_fp1, .render_fp2 = s->render_fp2};
    source_version(&v->src);
    v->owned = owned;
    if (man != NULL) {
        v->fds = owned ? 1u + man->file_count : 0u;
        v->seen[0] = man->manifest_stat;
        for (uint32_t i = 0u; i < man->file_count; i++)
            v->seen[1u + i] = man->segs[i].tf.open_stat;
    } else {
        v->seen[0] = d->file.open_stat;
    }
    source_describe(&v->src, &t);
    text_add(&t, "\n");
    if (t.failed) {
        free(t.data);
        free(v);
        return NULL;
    }
    v->json = t.data;
    v->json_size = t.length;
    server_etag_compute(v->json, v->json_size, 0, 0u, v->json_etag);
    return v;
}

static void view_free(struct server_ctx *s, struct view *v)
{
    if (v == NULL)
        return;
    if (v->owned)
        manifest_close(v->src.man);
    atomic_fetch_sub(&s->open_files, v->fds);
    free(v->json);
    free(v);
}

static void let_go(struct server_ctx *s, struct view *v)
{
    if (v == NULL || --v->users > 0u)
        return;
    pthread_mutex_lock(&s->reload.lock);
    v->next = s->unused;
    s->unused = v;
    pthread_cond_signal(&s->reload.wake);
    pthread_mutex_unlock(&s->reload.lock);
}

/* Opens replaced manifests and closes what nobody uses any more: the reactor must wait for neither. */
static void *reload_main(void *arg)
{
    struct server_ctx *const s = arg;
    for (;;) {
        size_t di = s->count;
        pthread_mutex_lock(&s->reload.lock);
        while (!s->reload.stop && s->unused == NULL) {
            for (di = 0u; di < s->count && s->ds[di].reload != RELOAD_ASKED; di++) {
            }
            if (di < s->count)
                break;
            pthread_cond_wait(&s->reload.wake, &s->reload.lock);
        }
        const int stop = s->reload.stop;
        struct view *const old = s->unused;
        if (!stop && old != NULL)
            s->unused = old->next;
        else if (!stop)
            s->ds[di].reload = RELOAD_NONE;
        pthread_mutex_unlock(&s->reload.lock);
        if (stop)
            return NULL;
        if (old != NULL) {
            view_free(s, old);
            continue;
        }
        struct ds_state *const ds = &s->ds[di];
        struct manifest *man = NULL;
        ds->fresh = NULL;
        if (manifest_open_at_stat(ds->dir_fd, ds->base, s->cache, &man, &ds->tried, &ds->error, ds->why, sizeof ds->why) == 0) {
            ds->fresh = view_new(s, di, man, 1);
            if (ds->fresh != NULL) {
                atomic_fetch_add(&s->open_files, ds->fresh->fds);
            } else {
                manifest_close(man);
                ds->error = ENOMEM;
                snprintf(ds->why, sizeof ds->why, "out of memory");
            }
        }
        pthread_mutex_lock(&s->reload.lock);
        ds->reload = RELOAD_DONE;
        pthread_mutex_unlock(&s->reload.lock);
        wake_reactor(s);
    }
}

/* ---- Request head parsing (RFC 9112, smuggling-safe, pipelining-safe) ---- */

static int host_is_allowed_name(const char *host, size_t host_len, const char *const *allow_hosts, size_t allow_count)
{
    if (host == NULL || host_len == 0u || allow_hosts == NULL || allow_count == 0u)
        return 0;
    const char *colon = host[0] == '[' ? NULL : memchr(host, ':', host_len);
    size_t nlen = colon != NULL ? (size_t)(colon - host) : host_len;
    for (size_t i = 0u; i < allow_count; i++) {
        if (allow_hosts[i] != NULL && strlen(allow_hosts[i]) == nlen && strncasecmp(host, allow_hosts[i], nlen) == 0)
            return 1;
    }
    return 0;
}

static int headers_is_https_proto(const char *headers, size_t headers_len)
{
    const char *p = headers, *end = headers + headers_len;
    int seen = 0, is_https = 0;
    while (p < end) {
        const char *cr = memchr(p, '\r', (size_t)(end - p));
        if (cr == NULL || cr + 1 >= end || cr[1] != '\n')
            break;
        size_t len = (size_t)(cr - p);
        const char *colon = memchr(p, ':', len);
        if (colon != NULL && (size_t)(colon - p) == 17u && strncasecmp(p, "X-Forwarded-Proto", 17u) == 0) {
            seen++;
            const char *v = colon + 1;
            size_t vlen = (size_t)(cr - v);
            while (vlen > 0u && (*v == ' ' || *v == '\t')) {
                v++;
                vlen--;
            }
            while (vlen > 0u && (v[vlen - 1u] == ' ' || v[vlen - 1u] == '\t'))
                vlen--;
            if (vlen == 5u && strncasecmp(v, "https", 5u) == 0)
                is_https = 1;
        }
        p = cr + 2;
    }
    return seen == 1 && is_https;
}

static int safe_host_ex(const char *value, size_t length, const char *const *allow_hosts, size_t allow_host_count)
{
    char name[140];
    if (length == 0 || length >= sizeof name)
        return 0;
    memcpy(name, value, length);
    name[length] = '\0';
    char *port = name[0] == '[' ? strchr(name, ']') : strchr(name, ':');
    if (port != NULL && name[0] == '[')
        port++;
    if (port != NULL && *port != '\0') {
        if (*port != ':' || !valid_port_str(port + 1, strlen(port + 1)))
            return 0;
        *port = '\0';
    }
    struct in_addr address;
    if (strcasecmp(name, "localhost") == 0 || strcmp(name, "[::1]") == 0 || inet_pton(AF_INET, name, &address) == 1)
        return 1;
    for (size_t i = 0u; i < allow_host_count; i++) {
        if (allow_hosts[i] != NULL && strcasecmp(name, allow_hosts[i]) == 0)
            return 1;
    }
    return 0;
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

static APART int valid_target(const char *text, size_t length)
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

static APART void parse_connection_tokens(const char *val, size_t len, int *saw_close, int *saw_keep_alive)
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

static enum server_http_method classify_method_prefix(const char *buf, size_t len)
{
    if (len >= 4u && memcmp(buf, "GET ", 4u) == 0)
        return SERVER_METHOD_GET;
    if (len >= 5u && memcmp(buf, "HEAD ", 5u) == 0)
        return SERVER_METHOD_HEAD;
    return SERVER_METHOD_OTHER;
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

NOINLINE void server_head_decide_opts(char *buf, struct server_head_state *st, const struct dataset *datasets,
                                             size_t count, const char *const *allow_hosts, size_t allow_host_count,
                                             int allow_cors, struct server_head_decision *out)
{
    memset(out, 0, sizeof *out);
    if (buf == NULL || st == NULL) {
        out->status = SERVER_HEAD_ERROR;
        out->error_code = 400;
        out->error_msg = "bad request";
        out->route = error_route(ROUTE_BAD_REQUEST, "bad request");
        return;
    }
    /* RFC 9112 §2.2: ignore at most one leading CRLF before the request line, even if split across reads. */
    if (!st->skipped_leading_crlf && st->used >= 2u) {
        st->skipped_leading_crlf = 1;
        if (buf[0] == '\r' && buf[1] == '\n') {
            st->used -= 2u;
            if (st->used > 0u)
                memmove(buf, buf + 2, st->used);
            st->scan_pos = st->scan_pos >= 2u ? st->scan_pos - 2u : 0u;
        }
    }

    size_t search_from = st->scan_pos >= 3u ? st->scan_pos - 3u : 0u;
    size_t hlen = find_head_end_from(buf, search_from, st->used);
    if (hlen == 0u) {
        if (st->used > st->scan_pos && memchr(buf + st->scan_pos, '\0', st->used - st->scan_pos) != NULL) {
            enum server_http_method rm = classify_method_prefix(buf, st->used);
            out->status = SERVER_HEAD_ERROR;
            out->error_code = 400;
            out->error_msg = "bad request";
            out->method_kind = rm;
            out->is_head = (rm == SERVER_METHOD_HEAD);
            out->route = error_route(ROUTE_BAD_REQUEST, "bad request");
            return;
        }
        st->scan_pos = st->used;
        if (st->used >= SERVER_MAX_REQUEST) {
            enum server_http_method rm = classify_method_prefix(buf, st->used);
            int has_line = has_crlf(buf, st->used);
            out->status = SERVER_HEAD_ERROR;
            out->error_code = has_line ? 431 : 414;
            out->error_msg = has_line ? "request headers too large" : "request line too long";
            out->method_kind = rm;
            out->is_head = (rm == SERVER_METHOD_HEAD);
            out->route = error_route(ROUTE_BAD_REQUEST, "too large");
            return;
        }
        out->status = SERVER_HEAD_INCOMPLETE;
        return;
    }

    enum server_http_method rm = classify_method_prefix(buf, hlen);
    out->method_kind = rm;
    out->is_head = (rm == SERVER_METHOD_HEAD);
    out->route = error_route(ROUTE_BAD_REQUEST, "bad request");
    if (hlen > st->scan_pos && memchr(buf + st->scan_pos, '\0', hlen - st->scan_pos) != NULL) {
        out->status = SERVER_HEAD_ERROR;
        out->error_code = 400;
        out->error_msg = "bad request";
        return;
    }

    struct request req;
    const char *bad = parse_head(buf, hlen, &req);
    if (bad != NULL) {
        out->status = SERVER_HEAD_ERROR;
        out->error_code = 400;
        out->error_msg = bad;
        return;
    }
    rm = strcmp(req.method, "GET") == 0    ? SERVER_METHOD_GET
         : strcmp(req.method, "HEAD") == 0 ? SERVER_METHOD_HEAD
                                           : SERVER_METHOD_OTHER;
    out->method_kind = rm;
    out->is_head = (rm == SERVER_METHOD_HEAD);
    if (req.host != NULL && !safe_host_ex(req.host, req.host_length, allow_hosts, allow_host_count)) {
        out->status = SERVER_HEAD_ERROR;
        out->error_code = 403;
        out->error_msg = "this server only answers requests for localhost, an IP address, or an allowed host";
        return;
    }
    if (allow_cors && strcmp(req.method, "OPTIONS") == 0) {
        if (req.has_body) {
            out->status = SERVER_HEAD_ERROR;
            out->error_code = 400;
            out->error_msg = "request body not supported";
            out->route = error_route(ROUTE_BAD_REQUEST, "request body not supported");
            return;
        }
        out->route = server_route("GET", req.target, datasets, count, st->poly_text);
        out->is_options = 1;
        out->status = SERVER_HEAD_OK;
        out->head_len = hlen;
        out->headers_off = (size_t)(req.headers - buf);
        out->headers_len = req.headers_len;
        out->http11 = req.http11;
        out->keep_alive = req.saw_close ? 0 : (req.http11 ? 1 : req.saw_keep_alive);
        return;
    }

    struct route r = server_route(req.method, req.target, datasets, count, st->poly_text);
    out->route = r;
    if (r.kind == ROUTE_BAD_METHOD) {
        out->status = SERVER_HEAD_ERROR;
        out->error_code = 405;
        out->error_msg = r.message;
        return;
    }
    if (req.has_body) {
        out->status = SERVER_HEAD_ERROR;
        out->error_code = 400;
        out->error_msg = "request body not supported";
        out->route = error_route(ROUTE_BAD_REQUEST, "request body not supported");
        return;
    }
    if (r.kind == ROUTE_BAD_REQUEST) {
        out->status = SERVER_HEAD_ERROR;
        out->error_code = 400;
        out->error_msg = r.message;
        return;
    }

    out->status = SERVER_HEAD_OK;
    out->head_len = hlen;
    out->headers_off = (size_t)(req.headers - buf);
    out->headers_len = req.headers_len;
    out->host_off = req.host != NULL ? (size_t)(req.host - buf) : 0u;
    out->host_len = req.host != NULL ? req.host_length : 0u;
    out->http11 = req.http11;
    out->keep_alive = req.saw_close ? 0 : (req.http11 ? 1 : req.saw_keep_alive);
}

void server_head_decide(char *buf, struct server_head_state *st, const struct dataset *datasets, size_t count,
                        struct server_head_decision *out)
{
    server_head_decide_opts(buf, st, datasets, count, NULL, 0u, 0, out);
}

/* ---- /metrics and the access log ---- */

/* Counts an answer as soon as it is out, or is given up. */
static void record(struct server_ctx *s, struct conn *c)
{
    if (c->status == 0)
        return;
    const unsigned kind = c->options ? M_OPTIONS : metric_of(&c->route);
    const uint64_t ns = (uint64_t)(now_ns() - c->started);
    size_t step = 0u;
    while (step < STEPS && ns > STEP_US[step] * UINT64_C(1000))
        step++;
    s->metrics.requests[kind][status_index(c->status)]++;
    s->metrics.within[kind][step]++;
    s->metrics.ns[kind] += ns;
    log_request(&s->log, c->method, kind, c->route.dataset, c->status, c->sent + c->streamed, ns / 1000u, c->is_inline);
    c->status = 0;
}

/* The memory that this process holds now, in bytes. */
static APART uint64_t memory_held(void)
{
#ifdef __APPLE__
    struct mach_task_basic_info info;
    mach_msg_type_number_t size = MACH_TASK_BASIC_INFO_COUNT;
    return task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &size) == KERN_SUCCESS ? info.resident_size : 0u;
#elif defined(__linux__)
    char text[128] = ""; /* pages: in all, and held */
    const int fd = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    const ssize_t n = fd >= 0 ? read(fd, text, sizeof text - 1u) : 0;
    if (fd >= 0)
        close(fd);
    const char *const held = n > 0 ? strchr(text, ' ') : NULL;
    return held != NULL ? strtoull(held, NULL, 10) * (uint64_t)sysconf(_SC_PAGESIZE) : 0u;
#else
    return 0u;
#endif
}

/* What it tells stands in src/help.txt: `gpstiles help metrics` shows all of them. (They are unpacked for the first one who asks, in about 20 ms.) */
static void metric_head(struct text *t, const char *name, const char *type)
{
    char its[64];
    snprintf(its, sizeof its, "\ngpstiles_%s ", name);
    const char *const help = help_for("metrics"), *const line = help != NULL ? strstr(help, its) : NULL;
    if (line != NULL)
        text_add(t, "# HELP %.*s\n", (int)strcspn(line + 1, "\n"), line + 1);
    text_add(t, "# TYPE gpstiles_%s %s\n", name, type);
}

/* One number, or with a label one for each of `names`, which are parted by spaces. */
static void metric(struct text *t, const char *name, const char *label, const char *names, const uint64_t *values)
{
    metric_head(t, name, strstr(name, "_total") != NULL ? "counter" : "gauge");
    if (label == NULL)
        text_add(t, "gpstiles_%s %" PRIu64 "\n", name, *values);
    for (; label != NULL && *names != '\0'; values++) {
        const size_t n = strcspn(names, " ");
        text_add(t, "gpstiles_%s{%s=\"%.*s\"} %" PRIu64 "\n", name, label, (int)n, names, *values);
        names += names[n] == ' ' ? n + 1u : n;
    }
}

static size_t how_many(const struct server_ctx *s, enum conn_state state)
{
    size_t n = 0u;
    for (size_t i = 0u; i < s->top; i++)
        n += s->connections[i].state == state ? 1u : 0u;
    return n;
}

static void add_metrics(struct server_ctx *s, struct text *t)
{
    const struct metrics *const m = &s->metrics;
    metric_head(t, "http_requests_total", "counter");
    for (unsigned kind = 0u; kind < M_KINDS; kind++) {
        for (size_t i = 0u; i < STATUSES; i++) {
            const int always = (i == 0u && kind != M_OPTIONS && kind != M_ERROR) || (i == 2u && (kind == ROUTE_TILE || kind == M_COUNTS));
            if (m->requests[kind][i] > 0u || always)
                text_add(t, "gpstiles_http_requests_total{route=\"%s\",code=\"%.3s\"} %" PRIu64 "\n", KINDS[kind], STATUS[i], m->requests[kind][i]);
        }
    }
    metric_head(t, "http_request_duration_seconds", "histogram");
    for (unsigned kind = 0u; kind < M_KINDS; kind++) {
        uint64_t n = 0u;
        for (size_t i = 0u; i <= STEPS; i++) {
            char most[16] = "+Inf";
            if (i < STEPS)
                snprintf(most, sizeof most, "%g", STEP_US[i] / 1e6);
            n += m->within[kind][i];
            text_add(t, "gpstiles_http_request_duration_seconds_bucket{route=\"%s\",le=\"%s\"} %" PRIu64 "\n", KINDS[kind], most, n);
        }
        text_add(t, "gpstiles_http_request_duration_seconds_sum{route=\"%s\"} %.6f\ngpstiles_http_request_duration_seconds_count{route=\"%s\"} %" PRIu64 "\n", KINDS[kind],
            (double)m->ns[kind] / 1e9, KINDS[kind], n);
    }
    metric(t, "tile_304_inline_total", NULL, NULL, &m->known);
    metric(t, "tile_304_bypass_total", "reason", "wildcard unverified corrupt mutated ctime_changed", m->drawn);
    metric(t, "png_encodes_total", NULL, NULL, (const uint64_t[]){tilefile_total_png_encodes() - s->png_before});
    metric(t, "chunk_reads_total", NULL, NULL, (const uint64_t[]){tilefile_total_chunk_reads() - s->reads_before});
    metric(t, "connections_active", NULL, NULL, (const uint64_t[]){s->open});
    metric(t, "connections_limit", NULL, NULL, (const uint64_t[]){room_now(s)});
    metric(t, "workers", NULL, NULL, (const uint64_t[]){s->workers});
    metric(t, "workers_busy", "pool", "api count export",
           (const uint64_t[]){s->answering - s->counting, s->counting, s->exporting});
    const uint64_t counts = s->waiting.waiting_counts;
    metric(t, "queue_depth", "queue", "api count export",
           (const uint64_t[]){s->waiting.count - counts, counts, how_many(s, CONN_EXPORT_WAIT)});

    char ids[SERVER_MAX_DATASETS * (SERVER_MAX_ID + 1) + 1] = "";
    uint64_t corrupt[SERVER_MAX_DATASETS], mutated[SERVER_MAX_DATASETS];
    for (size_t i = 0u, at = 0u; i < s->count; i++) {
        at += (size_t)snprintf(ids + at, sizeof ids - at, "%s%s", i > 0u ? " " : "", s->datasets[i].id);
        corrupt[i] = atomic_load(&s->ds[i].view->corrupt) != 0 ? 1u : 0u;
        mutated[i] = atomic_load(&s->ds[i].view->mutated) != 0 ? 1u : 0u;
    }
    metric(t, "dataset_corrupt", "dataset", ids, corrupt);
    metric(t, "dataset_mutated", "dataset", ids, mutated);
    metric(t, "export_aborts_total", "reason", "slow_client error", (const uint64_t[]){m->exports[EXPORT_SLOW], m->exports[EXPORT_BROKEN]});

    struct blkcache_stats cs;
    blkcache_stats_snapshot(s->cache, &cs);
    metric(t, "cache_used_bytes", NULL, NULL, (const uint64_t[]){cs.used_bytes});
    metric(t, "cache_capacity_bytes", NULL, NULL, (const uint64_t[]){cs.capacity_bytes});
    metric(t, "cache_entries", NULL, NULL, (const uint64_t[]){cs.entries});
    metric(t, "cache_hits_total", NULL, NULL, (const uint64_t[]){cs.hits});
    metric(t, "cache_misses_total", NULL, NULL, (const uint64_t[]){cs.misses});
    metric(t, "log_dropped_total", "stream", "error access",
           (const uint64_t[]){atomic_load(&s->log.errors_lost), atomic_load(&s->log.lines_lost)});
    metric(t, "process_resident_bytes", NULL, NULL, (const uint64_t[]){memory_held()});

    char version[65];
    log_text(version, sizeof version, GPSTILES_VERSION);
    for (char *p = version; (p = strchr(p, '\\')) != NULL;)
        *p = '/';
    metric_head(t, "build_info", "gauge");
    text_add(t, "gpstiles_build_info{version=\"%s\"} 1\n", version);
}

/* ---- The reactor: what it knows of the data ---- */

/* Whether this tile's ETag was found right since anything happened to its data. With `note` it is from now on; of two that meet in a set, the older
 * one goes. */
static int drawn(struct server_ctx *s, const struct conn *c, int note)
{
    struct etag_slot *const at = s->etags[(c->h1 ^ c->h1 >> 32) % ETAG_SETS];
    const struct etag_slot tag = {c->view->gen, c->h1, c->h2};
    const int known = memcmp(&at[0], &tag, sizeof tag) == 0 || memcmp(&at[1], &tag, sizeof tag) == 0;
    if (note && !known) {
        at[1] = at[0];
        at[0] = tag;
    }
    return known;
}

/* From now on every question about these data gets a 500. */
static void give_up(struct server_ctx *s, struct view *v, _Atomic int *why)
{
    if (atomic_exchange(why, 1) != 0)
        return;
    v->gen = ++s->gens;
    for (uint32_t i = 0u; i < (v->src.man != NULL ? v->src.man->file_count : 1u); i++) {
        tilefile_set_bypass_cache(file_of(v, i), 1);
        forget(s, tilefile_dataset_id(file_of(v, i)));
    }
}

/* Asks the system, without reading anything, whether somebody changed the open files. If only the time of the last change of their status is new
 * (chmod, or somebody who wrote and then set the clock back), all that is cached of them is read again, and first their heads. */
static void look_at_files(struct server_ctx *s, struct view *v)
{
    struct tilefile_stat_snap now;
    const enum tilefile_stat_cmp how = v->src.man != NULL ? manifest_check_stat_all(v->src.man, &v->seen[0], &v->seen[1]) : tilefile_check_stat_against(v->src.file, &v->seen[0], &now);
    if (how == TILEFILE_STAT_MUTATED) {
        give_up(s, v, &v->mutated);
    } else if (how == TILEFILE_STAT_CTIME_ONLY) {
        if (v->src.man == NULL)
            v->seen[0] = now;
        v->gen = v->touched = ++s->gens;
        for (uint32_t i = 0u; i < (v->src.man != NULL ? v->src.man->file_count : 1u); i++)
            forget(s, tilefile_rotate_cache_epoch(file_of(v, i)));
        atomic_store(&v->heads_asked, v->gen);
    }
}

/* If there is another file by the manifest's name now, the reload worker opens it. */
static void look_for_new(struct server_ctx *s, size_t di)
{
    struct ds_state *const ds = &s->ds[di];
    const struct manifest *const man = ds->view->src.man;
    struct stat st;
    struct tilefile_stat_snap now;
    if (man == NULL || ds->dir_fd < 0 || (ds->retry_at != 0 && now_ns() < ds->retry_at) || fstatat(ds->dir_fd, ds->base, &st, AT_SYMLINK_NOFOLLOW) != 0)
        return;
    tilefile_stat_take(&st, &now);
    if ((now.dev == man->manifest_stat.dev && now.ino == man->manifest_stat.ino) || tilefile_stat_compare(&now, &ds->refused) == TILEFILE_STAT_UNCHANGED)
        return;
    if (ds->reloading) {
        ds->again = 1;
        return;
    }
    if (atomic_load(&s->open_files) + (s->reloads + 1u) * (1u + MANIFEST_MAX_FILES) > s->most_files)
        return;
    ds->reloading = 1;
    ds->again = 0;
    ds->retry_at = 0;
    s->reloads++;
    pthread_mutex_lock(&s->reload.lock);
    ds->reload = RELOAD_ASKED;
    pthread_cond_signal(&s->reload.wake);
    pthread_mutex_unlock(&s->reload.lock);
}

/* What the reload worker found. */
static void take_reload(struct server_ctx *s, size_t di)
{
    struct ds_state *const ds = &s->ds[di];
    ds->reloading = 0;
    s->reloads--;
    if (ds->fresh != NULL) {
        struct view *const old = ds->view;
        ds->fresh->gen = ++s->gens;
        ds->view = ds->fresh;
        ds->fresh = NULL;
        ds->refused.valid = 0;
        let_go(s, old);
    } else {
        const struct route which = {.kind = ROUTE_DATASET, .dataset = &s->datasets[di]};
        if (ds->error != 0)
            ds->retry_at = now_ns() + SECOND / 4;
        else if (ds->tried.valid)
            ds->refused = ds->tried;
        log_event(&s->log, 500, &which, "manifest_reload_rejected", ds->why[0] != '\0' ? ds->why : "invalid manifest");
    }
    if (ds->again) {
        ds->again = 0;
        ds->retry_at = 0;
        look_for_new(s, di);
    }
}

/* ---- The reactor: one request ---- */

/* 0 also if the client has only shut its side. */
static int socket_has_error(int fd)
{
    int error = 0;
    socklen_t size = sizeof error;
    return getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0 || error != 0;
}

static void set_deadline(struct conn *c, enum conn_state state, int seconds)
{
    c->state = state;
    c->deadline = now_ns() + seconds * SECOND;
}

static void drop_answer(struct server_ctx *s, struct conn *c)
{
    free(c->owned);
    c->owned = NULL;
    let_go(s, c->view);
    c->view = NULL;
}

static void close_conn(struct server_ctx *s, struct conn *c)
{
    record(s, c);
    server_apiq_remove(&s->waiting, c);
    give_place(s, c);
    drop_answer(s, c);
    close(c->fd);
    c->state = CONN_FREE;
    s->open--;
    while (s->top > 0u && s->connections[s->top - 1u].state == CONN_FREE)
        s->top--;
}

/* Our side is done. Closing at once could take the answer away from a client that is still sending (RFC 9112 §9.6). */
static void linger(struct server_ctx *s, struct conn *c)
{
    record(s, c);
    drop_answer(s, c);
    c->thrown_away = 0u;
    set_deadline(c, CONN_LINGER, 1);
    if (shutdown(c->fd, SHUT_WR) != 0)
        close_conn(s, c);
}

/* Sends as much as the socket takes. After the whole answer the connection waits for the next request, which may be here already. */
static void write_on(struct server_ctx *s, struct conn *c)
{
    const size_t head = c->sent < c->head_size ? c->head_size - c->sent : 0u, body = c->head_size + c->body_size - c->sent - head;
    struct iovec part[2] = {{c->head + (c->head_size - head), head}, {NULL, 0u}};
    if (body > 0u)
        part[1] = (struct iovec){(void *)(uintptr_t)(c->body + (c->body_size - body)), body};
    const ssize_t n = writev(c->fd, part, body > 0u ? 2 : 1);
    if (n <= 0) {
        if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK))
            close_conn(s, c);
        return;
    }
    c->sent += (size_t)n;
    if ((size_t)n < head + body)
        return;
    if (!c->keep_alive) {
        linger(s, c);
        return;
    }
    record(s, c);
    drop_answer(s, c);
    c->used -= c->size;
    memmove(c->buf, c->buf + c->size, c->used);
    c->scanned = 0u;
    c->skipped_crlf = 0;
    c->answered++;
    c->more = c->used > 0u;
    if (c->more)
        set_deadline(c, CONN_READING, s->timeout);
    else if (c->read_closed)
        close_conn(s, c);
    else
        set_deadline(c, CONN_IDLE, s->idle_timeout);
}

static void send_answer(struct server_ctx *s, struct conn *c, int seconds)
{
    set_deadline(c, CONN_WRITING, seconds);
    if (c->head_size == 0u)
        close_conn(s, c);
    else
        write_on(s, c);
}

static void begin(struct conn *c, int64_t now)
{
    memset((char *)c + offsetof(struct conn, status), 0, offsetof(struct conn, buf) - offsetof(struct conn, status));
    c->started = c->work_started = now;
    c->is_inline = 1;
}

/* The reactor's own refusals end the connection, and a slow client doesn't hold it for long. */
static void start_error(struct server_ctx *s, struct conn *c, int status, const char *message)
{
    server_apiq_remove(&s->waiting, c);
    c->is_inline = 1;
    c->keep_alive = 0;
    set_error_told(s, c, status, message, NULL);
    c->keep_alive = 0;
    send_answer(s, c, s->timeout < 2 ? s->timeout : 2);
}

/* A request that never became whole. */
static void cut_short(struct server_ctx *s, struct conn *c, int status, const char *message)
{
    begin(c, now_ns());
    c->method = classify_method_prefix(c->buf, c->used);
    c->route = error_route(ROUTE_BAD_REQUEST, message);
    start_error(s, c, status, message);
}

/* Of those in this state, the one with the lowest ticket above `after`, or NULL. */
static struct conn *next_waiting(struct server_ctx *s, enum conn_state state, uint64_t after)
{
    struct conn *next = NULL;
    for (size_t i = 0u; i < s->top; i++) {
        struct conn *const c = &s->connections[i];
        if (c->state == state && c->ticket > after && (next == NULL || c->ticket < next->ticket))
            next = c;
    }
    return next;
}

static void run(struct server_ctx *s, struct conn *c)
{
    const int export = c->route.kind == ROUTE_EXPORT;
    c->is_inline = 0;
    c->state = export ? CONN_IN_EXPORT : CONN_IN_API;
    s->exporting += export ? 1u : 0u;
    s->answering += export ? 0u : 1u;
    s->counting += is_count(c) ? 1u : 0u;
    queue_push(export ? &s->to_export : &s->to_answer, c);
}

/* To a worker, or to those who wait for one. */
static void let_wait(struct server_ctx *s, struct conn *c)
{
    const int export = c->route.kind == ROUTE_EXPORT;
    c->ticket = ++s->tickets;
    c->thrown_away = 0u;
    set_deadline(c, export ? CONN_EXPORT_WAIT : CONN_API_WAIT, export ? s->timeout : 6 * s->timeout);
}

static void hand_over(struct server_ctx *s, struct conn *c)
{
    const int export = c->route.kind == ROUTE_EXPORT, count = is_count(c);
    if (count && s->counting + s->waiting.waiting_counts >= SERVER_COUNTS(room_now(s))) {
        start_error(s, c, 503, "too many questions at once");
    } else if (export ? s->exporting < SERVER_MAX_EXPORTS : s->answering < s->workers && (!count || s->counting < SERVER_COUNTING(s->workers))) {
        run(s, c);
    } else if (export && how_many(s, CONN_EXPORT_WAIT) >= SERVER_EXPORT_QUEUE) {
        start_error(s, c, 503, "too many concurrent exports");
    } else {
        if (!export)
            server_apiq_push(&s->waiting, c, count ? SERVER_COUNT : SERVER_QUICK);
        let_wait(s, c);
    }
}

static struct conn *next_question(struct server_ctx *s)
{
    if (s->answering >= s->workers)
        return NULL;
    /* Whoever has to wait for a place gets it before it is taken out of the queue, as others take places, too. */
    const unsigned count = s->counting < SERVER_COUNTING(s->workers), for_count = s->waiting.waiting_longs != 0u && count != 0u && take_place(s, 1),
                   for_others = for_count || (s->waiting.waiting_longs != 0u && take_place(s, 0));
    struct conn *const c = server_apiq_pop(&s->waiting, 1u << SERVER_QUICK | count << SERVER_COUNT | for_others << SERVER_LONG_ONE | for_count << SERVER_LONG_COUNT);
    if (c != NULL && c->later) {
        atomic_fetch_sub(&s->longs[1], for_count && !is_count(c) ? 1u : 0u);
        c->takes_long = 1;
        c->later = 0;
    } else if (for_others) {
        leave_place(s, (int)for_count);
    }
    return c;
}

static void run_waiting(struct server_ctx *s)
{
    struct conn *c = NULL;
    while ((s->exporting < SERVER_MAX_EXPORTS && (c = next_waiting(s, CONN_EXPORT_WAIT, 0u)) != NULL) ||
           (c = next_question(s)) != NULL) {
        if (socket_has_error(c->fd)) {
            close_conn(s, c);
            continue;
        }
        if (c->view != NULL)
            look_at_files(s, c->view);
        run(s, c);
    }
}

/* Whether the client has this tile, and it is known to be right: then nobody needs to look at the data. */
static int has_tile(struct server_ctx *s, struct conn *c)
{
    struct view *const v = c->view;
    char told[TOLD];
    if (!source_tile_tag(&v->src, &c->route, c->etag, &c->h1, &c->h2))
        return 0;
    c->has_tag = 1;
    if (!client_has(c, c->etag))
        return 0;
    /* (RFC 9110: "*" is met by whatever exists. Whether the data are whole is something that only a worker can tell.) */
    const int why = client_has(c, NULL)             ? WILDCARD
                    : atomic_load(&v->corrupt) != 0 ? CORRUPT
                    : atomic_load(&v->mutated) != 0 ? MUTATED
                    : drawn(s, c, 0)                ? REASONS
                    : v->touched == v->gen          ? TOUCHED
                                                    : UNVERIFIED;
    if (why != REASONS) {
        s->metrics.drawn[why]++;
        return 0;
    }
    s->metrics.known++;
    tell(c, told);
    answer(s, c, c->etag, kept_for(s, c), "", told, NULL, NULL, NULL, 0u);
    return 1;
}

/* What the reactor answers itself, because it needs no points: 1 if it did. */
static int answer_here(struct server_ctx *s, struct conn *c)
{
    static const char TO_CHECK[] = "Cache-Control: no-store\r\n";
    const struct route *const r = &c->route;
    const struct view *const v = c->view;
    struct text t = {NULL, 0u, 0u, 0};
    if (c->options) {
        set_answer(s, c, 204, NULL,
                   "Access-Control-Allow-Methods: GET, HEAD, OPTIONS\r\nAccess-Control-Allow-Headers: If-None-Match\r\nAccess-Control-Max-Age: 86400\r\n", NULL, NULL, 0u);
    } else if (r->kind == ROUTE_TILE) {
        return has_tile(s, c);
    } else if (r->kind == ROUTE_FILE) {
        if (!client_has(c, r->file->etag))
            return 0;
        answer_file(s, c);
    } else if (r->kind == ROUTE_NOT_FOUND) {
        set_error_told(s, c, 404, r->message, NULL);
    } else if (r->kind == ROUTE_DATASET) {
        answer(s, c, v->json_etag, ASK_AGAIN, "", "", ANSWER_JSON, v->json, NULL, v->json_size);
    } else if (r->kind == ROUTE_DATASETS) {
        text_add(&t, "{\"datasets\":[");
        for (size_t i = 0u; i < s->count; i++)
            text_add(&t, "%s%.*s", i > 0u ? "," : "", (int)(s->ds[i].view->json_size - 1u), s->ds[i].view->json); /* without its line's end */
        text_add(&t, "]%s}\n", s->basemap_json);
        answer_text(s, c, &t);
    } else if (r->kind == ROUTE_TILEJSON) {
        const char *const bad = given_up(v), *const host = c->host_size > 0u ? c->buf + c->host_off : s->default_host;
        const size_t size = c->host_size > 0u ? c->host_size : strlen(host);
        const int https = host_is_allowed_name(host, size, s->allow_hosts, s->allow_host_count) && headers_is_https_proto(c->buf + c->headers_off, c->headers_size);
        if (bad == NULL) {
            source_tilejson(&v->src, https ? "https" : "http", host, size, &t);
            answer_text(s, c, &t);
        } else {
            set_error_told(s, c, 500, bad, NULL);
        }
    } else if (r->kind == ROUTE_HEALTHZ || r->kind == ROUTE_METRICS) {
        size_t bad = 0u;
        if (r->kind == ROUTE_METRICS) {
            if (client_has(c, NULL)) {
                set_answer(s, c, 304, NULL, TO_CHECK, NULL, NULL, 0u);
                return 1;
            }
            add_metrics(s, &t);
        } else {
            for (size_t i = 0u; i < s->count; i++)
                bad += given_up(s->ds[i].view) != NULL ? 1u : 0u;
            text_add(&t, "{\"status\":\"%s\",\"datasets\":%zu", bad > 0u ? "degraded" : "ok", s->count);
            if (bad > 0u)
                text_add(&t, ",\"unhealthy\":%zu", bad);
            text_add(&t, "}\n");
        }
        if (t.failed) {
            free(t.data);
            set_error_told(s, c, 500, "out of memory", NULL);
        } else {
            set_answer(s, c, bad > 0u ? 503 : 200, r->kind == ROUTE_METRICS ? "text/plain; version=0.0.4; charset=utf-8" : ANSWER_JSON, TO_CHECK, t.data, t.data, t.length);
        }
    } else {
        return 0;
    }
    return 1;
}

/* A request that is whole and right, or that waited for a manifest. */
static void dispatch(struct server_ctx *s, struct conn *c)
{
    const struct route *const r = &c->route;
    const int all = r->kind == ROUTE_DATASETS || r->kind == ROUTE_HEALTHZ;
    int wait = 0;
    for (size_t i = 0u; i < s->count; i++) {
        if (c->options || (!all && r->dataset != &s->datasets[i]))
            continue;
        look_for_new(s, i);
        look_at_files(s, s->ds[i].view);
        wait |= s->ds[i].reloading;
    }
    if (wait && r->kind != ROUTE_HEALTHZ) {
        if (c->state != CONN_RELOAD_WAIT) {
            c->ticket = ++s->tickets;
            set_deadline(c, CONN_RELOAD_WAIT, s->timeout);
        }
        return;
    }
    if (r->dataset != NULL && !c->options) {
        c->di = (size_t)(r->dataset - s->datasets);
        c->view = s->ds[c->di].view;
        c->view->users++;
        c->gen = c->view->gen;
        c->fixed = r->has_v && given_up(c->view) == NULL && strcmp(r->v_tag, c->view->src.v) == 0;
    }
    if (answer_here(s, c))
        send_answer(s, c, 6 * s->timeout);
    else
        hand_over(s, c);
}

/* Looks whether there is a whole request in the buffer. */
static APART void take_request(struct server_ctx *s, struct conn *c)
{
    const int64_t now = now_ns();
    struct server_head_state head = {c->used, c->scanned, c->skipped_crlf, c->texts};
    struct server_head_decision said;
    server_head_decide_opts(c->buf, &head, s->datasets, s->count, s->allow_hosts, s->allow_host_count, s->cors, &said);
    c->used = head.used;
    c->scanned = head.scan_pos;
    c->skipped_crlf = head.skipped_leading_crlf;
    c->more = 0;
    if (said.status == SERVER_HEAD_INCOMPLETE) {
        if (c->read_closed)
            cut_short(s, c, 400, "request cut short");
        return;
    }
    begin(c, now);
    c->method = said.method_kind;
    c->route = said.route;
    if (said.status == SERVER_HEAD_ERROR) {
        start_error(s, c, said.error_code, said.error_msg);
        return;
    }
    c->options = said.is_options;
    c->http11 = said.http11;
    const int makes_room = s->crowd != 0u && s->crowd++ % 8u == 1u; /* Who waits soon gets the place of somebody who has an answer, and not too many lose theirs. */
    c->keep_alive = said.keep_alive && c->answered + 1u < SERVER_KEEPALIVE_MAX && !makes_room;
    c->size = said.head_len;
    c->headers_off = said.headers_off;
    c->headers_size = said.headers_len;
    c->host_off = said.host_off;
    c->host_size = said.host_len;
    dispatch(s, c);
}

static const char UNREAD[] = "too many unread answers";

/* So many bytes of it the system has, but not its client yet: up to a few megabytes. */
static size_t on_its_way(const struct conn *c)
{
    int n = 0;
#ifdef SO_NWRITE
    socklen_t size = sizeof n;
    const int rc = getsockopt(c->fd, SOL_SOCKET, SO_NWRITE, &n, &size);
#else
    const int rc = ioctl(c->fd, TIOCOUTQ, &n);
#endif
    return rc == 0 && n > 0 && (size_t)n <= c->sent ? (size_t)n : 0u;
}

/* How much memory an answer takes that waits for its client. */
static size_t waits_with(const struct conn *c)
{
    return c->state == CONN_WRITING && c->owned != NULL ? c->head_size + c->body_size : 0u;
}

/* Whether one more answer of so many bytes may wait for its client. Some ask for much, and then don't read it: so if all answers together are too large, some are given up, and first the one whose client
 * would have to hurry most (server_hurry() says whose may go at all). But if giving up all of these isn't enough, there is no room for the new one, and nobody loses anything. So nobody who reads
 * steadily loses an answer, nor one who asks for little because of those who ask for much (docs/steps/step-52.md has what other rules do). */
static APART int may_wait(struct server_ctx *s, size_t size)
{
    const int64_t now = now_ns();
    const uint64_t time = (uint64_t)s->timeout * 6000u;
    uint64_t all = size, behind = 0u;
    for (size_t i = 0u; i < s->top; i++) {
        struct conn *const c = &s->connections[i];
        const uint64_t whole = waits_with(c), until = c->deadline > now ? (uint64_t)(c->deadline - now) / 1000000u : 0u; /* (both in ms) */
        c->hurry = whole != 0u ? server_hurry(whole - c->sent + on_its_way(c), whole, until, time, size) : 0u;
        all += whole;
        behind += c->hurry != 0u ? whole : 0u;
    }
    if (all > SERVER_MAX_UNREAD + behind)
        return 0;
    while (all > SERVER_MAX_UNREAD) {
        struct conn *slow = s->connections;
        for (size_t i = 1u; i < s->top; i++)
            slow = s->connections[i].hurry > slow->hurry ? &s->connections[i] : slow;
        all -= waits_with(slow);
        slow->hurry = 0u;
        log_event(&s->log, slow->status, &slow->route, "answer_given_up", UNREAD);
        close_conn(s, slow);
    }
    return 1;
}

/* Back from a worker. */
static void take_answer(struct server_ctx *s, struct conn *c)
{
    const int export = c->state == CONN_IN_EXPORT;
    struct view *const v = c->view;
    s->exporting -= export ? 1u : 0u;
    s->answering -= export ? 0u : 1u;
    s->counting -= is_count(c) ? 1u : 0u;
    give_place(s, c);
    if (c->later) { /* others get the worker meanwhile */
        server_apiq_push(&s->waiting, c, is_count(c) ? SERVER_LONG_COUNT : SERVER_LONG_ONE);
        let_wait(s, c);
        c->deadline = c->started + 6 * s->timeout * SECOND; /* (it may have waited before) */
        run_waiting(s);
        return;
    }
    if (export)
        s->metrics.exports[c->export]++;
    if (c->found_damage)
        give_up(s, v, &v->corrupt);
    if (!export && v != NULL) {
        /* An answer that is kept for ever must be about the data as they are now: look once more. */
        if (c->status < 500 && (c->fixed || c->route.has_poly))
            look_at_files(s, v);
        const char *const bad = given_up(v);
        const uint64_t gen = s->ds[c->di].view->gen;
        if (bad != NULL && c->status < 500) {
            free(c->owned);
            set_error_told(s, c, 500, bad, NULL);
        } else if (server_tile_should_downgrade(c->fixed, c->status, c->gen, gen, 0, 0)) {
            c->head_size = server_head_downgrade(c->head, c->head_size);
        }
        if (c->tag_right && bad == NULL && c->gen == gen)
            (void)drawn(s, c, 1);
    }
    run_waiting(s);
    if (c->owned != NULL && c->body_size > 65536u && !may_wait(s, c->head_size + c->body_size)) { /* (what is smaller doesn't matter, even if all have one) */
        free(c->owned);
        c->owned = NULL;
        set_error_told(s, c, 503, UNREAD, NULL);
    }
    if (c->head_size != 0u)
        send_answer(s, c, 6 * s->timeout);
    else if (export && c->export == EXPORT_COMPLETE)
        linger(s, c);
    else
        close_conn(s, c);
}

/* ---- The reactor: all connections ---- */

static void take_reloads(struct server_ctx *s)
{
    int any = 0;
    for (size_t i = 0u; i < s->count && s->reloads > 0u; i++) {
        pthread_mutex_lock(&s->reload.lock);
        const int done = s->ds[i].reload == RELOAD_DONE;
        if (done)
            s->ds[i].reload = RELOAD_NONE;
        pthread_mutex_unlock(&s->reload.lock);
        if (done)
            take_reload(s, i);
        any |= done;
    }
    uint64_t ticket = 0u;
    for (struct conn *c; any && (c = next_waiting(s, CONN_RELOAD_WAIT, ticket)) != NULL;) {
        ticket = c->ticket;
        if (socket_has_error(c->fd))
            close_conn(s, c);
        else
            dispatch(s, c);
    }
}

static int prepare_fd(int fd)
{
    const int flags = fcntl(fd, F_GETFL), more = fcntl(fd, F_GETFD);
    return flags < 0 || more < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0 || fcntl(fd, F_SETFD, more | FD_CLOEXEC) != 0 ? -1 : 0;
}

static void take_connections(struct server_ctx *s, size_t room)
{
    for (size_t i = 0u; i < s->room && s->open < room; i++) {
        struct conn *const c = &s->connections[i];
        if (c->state != CONN_FREE)
            continue;
        int fd;
        do {
            fd = sys_accept(s->listener);
        } while (fd < 0 && (errno == EINTR || errno == ECONNABORTED));
        if (fd < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                /* No file or no memory for one more: some of the others have to go first. (macOS turns somebody away each time.) Linux also tells in this way that somebody has gone again. */
                const int none = errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM;
                s->full = s->open;
                s->full_until = now_ns() + (none && s->open != 0u ? 2 * SECOND : SECOND / 20);
            }
            return;
        }
        const int one = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        if (prepare_fd(fd) != 0) {
            close(fd);
            continue;
        }
        memset(c, 0, offsetof(struct conn, buf));
        begin(c, 0);
        c->fd = fd;
        set_deadline(c, CONN_READING, s->timeout);
        s->open++;
        s->top = i < s->top ? s->top : i + 1u;
    }
}

/* Something came, or the socket takes more. */
static void on_ready(struct server_ctx *s, struct conn *c, int events)
{
    char unused[4096];
    const int waits = c->state == CONN_RELOAD_WAIT || c->state == CONN_API_WAIT || c->state == CONN_EXPORT_WAIT;
    const int thrown = c->state == CONN_EXPORT_WAIT || c->state == CONN_LINGER;
    if ((events & (POLLERR | POLLNVAL)) != 0 || (c->state == CONN_WRITING && (events & POLLHUP) != 0) || (waits && socket_has_error(c->fd))) {
        close_conn(s, c);
        return;
    }
    if (c->state == CONN_WRITING) {
        write_on(s, c);
        return;
    }
    const ssize_t got = thrown ? read(c->fd, unused, sizeof unused) : read(c->fd, c->buf + c->used, SERVER_MAX_REQUEST - c->used);
    if (got < 0) {
        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
            close_conn(s, c);
    } else if (got == 0) {
        if (!waits && (c->state != CONN_READING || c->used == 0u)) {
            close_conn(s, c);
            return;
        }
        c->read_closed = 1; /* a client may shut its side and still wait for the answer (RFC 9112 §9.6) */
        c->more = 1;
    } else if (thrown) {
        c->thrown_away += (size_t)got;
        if (c->thrown_away >= 65536u)
            close_conn(s, c);
    } else {
        c->used += (size_t)got;
        c->more = 1;
        if (c->state == CONN_IDLE)
            set_deadline(c, CONN_READING, s->timeout);
    }
}

static void expire(struct server_ctx *s, struct conn *c)
{
    if (c->state == CONN_READING && c->used > 0u)
        cut_short(s, c, 408, "request not received in time");
    else if (c->state == CONN_EXPORT_WAIT)
        start_error(s, c, 503, "too many concurrent exports");
    else if (c->state == CONN_RELOAD_WAIT || c->state == CONN_API_WAIT)
        start_error(s, c, 503, "server busy");
    else
        close_conn(s, c);
}

/* A worker has it, or nobody. */
static int is_away(const struct conn *c)
{
    return c->state == CONN_FREE || c->state == CONN_IN_API || c->state == CONN_IN_EXPORT;
}

/* Waits until anything happens, and does what is to be done then. */
static void turn(struct server_ctx *s)
{
    struct pollfd set[SERVER_MAX_CONNECTIONS + 2];
    struct pollfd *const of = set + 2;
    const size_t top = s->top;
    const size_t room = room_now(s);
    int64_t first = room != s->room ? s->full_until : INT64_MAX;
    int at_once = 0;
    s->crowd = s->open < room ? 0u : s->crowd;
    set[0] = (struct pollfd){s->wake[0], POLLIN, 0};
    set[1] = (struct pollfd){s->crowd == 0u ? s->listener : -1, POLLIN, 0}; /* (poll() leaves out what is below 0) */
    for (size_t i = 0u; i < top; i++) {
        const struct conn *const c = &s->connections[i];
        const int out = c->state == CONN_WRITING;
        of[i] = (struct pollfd){-1, out ? POLLOUT : POLLIN, 0};
        if (is_away(c))
            continue;
        if (c->deadline < first)
            first = c->deadline;
        at_once |= c->state == CONN_READING && c->more;
        if (out || c->state == CONN_LINGER || (!c->read_closed && (c->state == CONN_EXPORT_WAIT || c->used < SERVER_MAX_REQUEST)))
            of[i].fd = c->fd;
    }
    if (poll(set, (nfds_t)top + 2u, at_once ? 0 : first == INT64_MAX ? -1 : ms_left(first)) < 0) {
        if (errno != EINTR)
            nanosleep(&(struct timespec){0, 50000000}, NULL);
        return;
    }
    for (size_t i = 0u; i < top; i++) {
        if (of[i].revents != 0)
            on_ready(s, &s->connections[i], of[i].revents);
    }
    if (set[1].revents != 0 && s->open < room)
        take_connections(s, room);
    else if (set[1].revents != 0)
        s->crowd = 1u;
    const int64_t now = now_ns();
    for (size_t i = 0u; i < s->top; i++) {
        struct conn *const c = &s->connections[i];
        for (int n = 0; n < 8 && c->state == CONN_READING && c->more; n++) /* then it is somebody else's turn */
            take_request(s, c);
        if (!is_away(c) && !(c->state == CONN_READING && c->more) && c->deadline <= now)
            expire(s, c);
    }
}

/* ---- Start and end ---- */

int server_run(const char *host, unsigned port, unsigned timeout, const struct dataset *datasets, size_t count)
{
    return server_run_opts(host, port, timeout, datasets, count, NULL);
}

static void on_pid1_stop(int sig)
{
    _exit(128 + sig);
}

static void install_pid1_signal_handlers(void)
{
    if (getpid() != 1)
        return;
    static const int sigs[] = {SIGINT, SIGTERM};
    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++) {
        struct sigaction old_sa;
        if (sigaction(sigs[i], NULL, &old_sa) == 0 && old_sa.sa_handler == SIG_DFL) {
            struct sigaction sa;
            memset(&sa, 0, sizeof sa);
            sa.sa_handler = on_pid1_stop;
            sigemptyset(&sa.sa_mask);
            (void)sigaction(sigs[i], &sa, NULL);
        }
    }
}

/* Writes the "basemap" member of /api/datasets for --basemap URL|none (checked by the caller) into
 * out[1024] and returns the length of the URL's origin, which the page's CSP names (0 for none). */
static int basemap_member(const char *bm, const char *cr, char *out)
{
    strcpy(out, ",\"basemap\":null");
    if (bm[0] == 'n') /* none; a URL starts with http */
        return 0;
    const char *host = strstr(bm, "://") + 3;
    int n = snprintf(out, 1024, ",\"basemap\":{\"url\":\"%s\",\"credit\":\"", bm);
    /* The credit, or by default the URL's host, which ends at its port or path. */
    for (const char *p = cr != NULL ? cr : host; *p != '\0' && (cr != NULL || (*p != ':' && *p != '/')) && n < 1020;
         p++) {
        if (*p == '"' || *p == '\\')
            out[n++] = '\\';
        out[n++] = *p;
    }
    memcpy(out + n, "\"}", 3u);
    return (int)(strchr(host, '/') - bm);
}

/* Each step of the start returns 0, or the exit status after telling what is wrong. */
static int read_options(struct server_ctx *s, const struct server_opts *o)
{
    const char *const cors = o->cors_origin != NULL ? o->cors_origin : "", *const frame = o->frame_origin != NULL ? o->frame_origin : "";
    const char *map = "https://tile.openstreetmap.org";
    int map_size = (int)strlen(map);
    s->cache = o->cache;
    s->public_cache = o->public_cache != 0;
    s->allow_hosts = o->allow_hosts;
    s->allow_host_count = o->allow_hosts == NULL ? 0u : o->allow_host_count < SERVER_MAX_ALLOW_HOSTS ? o->allow_host_count : SERVER_MAX_ALLOW_HOSTS;
    s->cors = cors[0] != '\0';
    if (s->cors && (size_t)snprintf(s->cors_lines, sizeof s->cors_lines,
                                    "Access-Control-Allow-Origin: %s\r\n%sAccess-Control-Expose-Headers: X-Points, X-Points-A, X-Points-B, X-Rows, X-Total-Points, "
                                    "X-Snapshot, ETag, Server-Timing\r\n",
                                    cors, strcmp(cors, "*") != 0 ? "Vary: Origin\r\n" : "") >= sizeof s->cors_lines)
        return say(2, "--cors origin too long");
    if (frame[0] != '\0' && !server_valid_frame_origin(frame))
        return say(2, "invalid --allow-frame-origin");
    /* The page's base map comes from this origin only; the page learns its URL from /api/datasets. */
    if (o->basemap != NULL) {
        map = o->basemap;
        map_size = basemap_member(map, o->basemap_credit, s->basemap_json);
    }
    snprintf(s->www_csp, sizeof s->www_csp,
             "Content-Security-Policy: default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self' data: blob:%s%.*s; connect-src 'self'; base-uri 'none'; "
             "form-action 'none'; frame-ancestors %s%s\r\n",
             map_size > 0 ? " " : "", map_size, map, frame[0] != '\0' ? "'self' " : "'none'", frame);
    return 0;
}

static int listen_on(struct server_ctx *s, const char *host, unsigned port)
{
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    socklen_t size = sizeof address;
    const int one = 1;
    if (inet_pton(AF_INET, host, &address.sin_addr) != 1)
        return say(2, "bad --host (want an IPv4 address such as 127.0.0.1)");
    s->listener = socket(AF_INET, SOCK_STREAM, 0);
    if (s->listener < 0 || setsockopt(s->listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) != 0 || bind(s->listener, (struct sockaddr *)&address, sizeof address) != 0 ||
        listen(s->listener, SERVER_MAX_CONNECTIONS) != 0 || prepare_fd(s->listener) != 0 || getsockname(s->listener, (struct sockaddr *)&address, &size) != 0)
        return say(1, "can't listen on %s:%u: %s", host, port, strerror(errno));
    snprintf(s->default_host, sizeof s->default_host, "%s:%u", strcmp(host, "0.0.0.0") == 0 ? "127.0.0.1" : host, (unsigned)ntohs(address.sin_port));
    return 0;
}

static int no_room(void)
{
    return say(1, "out of memory or pipe error");
}

static int open_datasets(struct server_ctx *s)
{
    /* Files that the process may have open: some of its own, each dataset and its folder, and for a manifest twice the most that it can have, as one that was replaced stays in use for a while. */
    struct rlimit most = {RLIM_INFINITY, RLIM_INFINITY}, more;
    size_t manifests = 0u;
    for (size_t i = 0u; i < s->count; i++)
        manifests += s->datasets[i].manifest_path != NULL;
    const uint64_t own = 64u + 2u * s->count, twice = 2u * (1u + MANIFEST_MAX_FILES) * manifests, least = own + twice + SERVER_MIN_CONNECTIONS;
    (void)getrlimit(RLIMIT_NOFILE, &most);
    more = (struct rlimit){.rlim_cur = most.rlim_max < SERVER_MAX_FILES ? most.rlim_max : SERVER_MAX_FILES, .rlim_max = most.rlim_max};
    if (most.rlim_cur < more.rlim_cur && setrlimit(RLIMIT_NOFILE, &more) == 0)
        most = more;
    const uint64_t files = (uint64_t)most.rlim_cur;
    if (manifests > 0u && files < least)
        return say(1, "RLIMIT_NOFILE (%" PRIu64 ") is too low for %zu manifest dataset(s) (need at least %" PRIu64 " open files; raise ulimit -n)", files, manifests, least);
    if (server_render_fingerprint(&s->render_fp1, &s->render_fp2) != 0)
        return no_room();
    s->png_before = tilefile_total_png_encodes();
    s->reads_before = tilefile_total_chunk_reads();
    for (size_t i = 0u; i < s->count; i++) {
        const struct dataset *const d = &s->datasets[i];
        struct ds_state *const ds = &s->ds[i];
        struct manifest *man = d->manifest;
        char why[192];
        const char *const path = d->manifest_path != NULL ? d->manifest_path : man == NULL ? d->path : NULL;
        const int found = path != NULL && manifest_open_folder(path, &ds->dir_fd, &ds->base, why, sizeof why) == 0, opens = d->manifest_path != NULL && man == NULL;
        /* (Without its folder, a .gpt2 only has no zones.) */
        if (d->manifest_path != NULL && (!found || (opens && manifest_open_at(ds->dir_fd, ds->base, s->cache, &man, why, sizeof why) != 0)))
            return say(1, "%s: %s", path, why);
        ds->view = view_new(s, i, man, opens);
        if (ds->view == NULL) {
            if (opens)
                manifest_close(man);
            return no_room();
        }
        ds->view->gen = ++s->gens;
        atomic_fetch_add(&s->open_files, ds->view->fds);
    }
    /* What is left is for the connections, and for zones: whoever counts in them has a file open for each part of a manifest, and it may get more parts while it is served. */
    const uint64_t zones = (uint64_t)(manifests > 0u ? MANIFEST_MAX_SEGMENTS : 1u) * SERVER_COUNTING(s->workers), left = files - own - twice;
    s->room = files < least + zones ? SERVER_MIN_CONNECTIONS : left - zones < SERVER_MAX_CONNECTIONS ? (size_t)(left - zones) : SERVER_MAX_CONNECTIONS;
    s->most_files = files < least + zones ? twice : files - own - zones - s->room;
    return 0;
}

static struct gate *gate_of(struct server_ctx *s, size_t i)
{
    struct gate *const all[] = {&s->unpacking, &s->forgotten, &s->reload, &s->to_answer.gate, &s->to_export.gate, &s->done.gate, &s->log.gate};
    return i < sizeof all / sizeof all[0] ? all[i] : NULL;
}

static int start_threads(struct server_ctx *s, int access_log)
{
    struct gate *g;
    for (size_t i = 0u; (g = gate_of(s, i)) != NULL; i++) {
        if (gate_open(g) != 0)
            return no_room();
    }
    if (access_log)
        s->log.lines = calloc(LOG_LINES, sizeof *s->log.lines);
    if ((access_log && s->log.lines == NULL) || pipe(s->wake) != 0 || prepare_fd(s->wake[0]) != 0 || prepare_fd(s->wake[1]) != 0)
        return no_room();
    sigset_t all, before; /* signals are for the first thread */
    sigfillset(&all);
    (void)pthread_sigmask(SIG_SETMASK, &all, &before);
    int failed = 0;
    for (size_t i = 0u; i < s->workers + SERVER_MAX_EXPORTS + 2u && !failed; i++) {
        void *(*const work)(void *) = i < s->workers ? api_main : i < s->workers + SERVER_MAX_EXPORTS ? export_main : i == s->workers + SERVER_MAX_EXPORTS ? reload_main : log_main;
        failed = pthread_create(&s->threads[i], NULL, work, work == log_main ? (void *)&s->log : (void *)s) != 0;
        s->started += failed ? 0u : 1u;
    }
    (void)pthread_sigmask(SIG_SETMASK, &before, NULL);
    return failed ? say(1, "can't start worker threads") : 0;
}

static void give_back(struct server_ctx *s)
{
    struct gate *g;
    const int fds[] = {s->listener, s->wake[0], s->wake[1]};
    for (size_t i = 0u; (g = gate_of(s, i)) != NULL; i++) {
        if (g->ready)
            gate_stop(g);
    }
    for (size_t i = 0u; i < s->started; i++)
        pthread_join(s->threads[i], NULL);
    for (size_t i = 0u; (g = gate_of(s, i)) != NULL; i++)
        gate_close(g);
    for (size_t i = 0u; i < SERVER_MAX_DATASETS; i++) {
        view_free(s, s->ds[i].view);
        if (s->ds[i].dir_fd >= 0)
            close(s->ds[i].dir_fd);
    }
    for (size_t i = 0u; i < sizeof fds / sizeof fds[0]; i++) {
        if (fds[i] >= 0)
            close(fds[i]);
    }
    free(s->log.lines);
    free(s);
}

int server_run_opts(const char *host, unsigned port, unsigned timeout, const struct dataset *datasets, size_t count, const struct server_opts *opts)
{
    const struct server_opts none = {0};
    if (count > SERVER_MAX_DATASETS || (count > 0u && datasets == NULL))
        return say(2, "dataset count %zu exceeds limit %d", count, SERVER_MAX_DATASETS);
    struct server_ctx *const s = calloc(1u, sizeof *s);
    if (s == NULL)
        return no_room();
    s->datasets = datasets;
    s->count = count;
    s->timeout = (int)timeout;
    s->idle_timeout = timeout < 2u ? (int)timeout : 2;
    s->listener = s->wake[0] = s->wake[1] = -1;
    for (size_t i = 0u; i < SERVER_MAX_DATASETS; i++)
        s->ds[i].dir_fd = -1;
    signal(SIGPIPE, SIG_IGN);
    install_pid1_signal_handlers();
    if (opts == NULL)
        opts = &none;
    int limited;
    const unsigned processors = radix_processors(&limited);
    s->workers = opts->workers != 0u ? opts->workers : server_workers(processors, limited);
    int status = listen_on(s, host, port);
    if (status == 0)
        status = read_options(s, opts);
    if (status == 0)
        status = open_datasets(s);
    if (status == 0)
        status = start_threads(s, opts->access_log);
    if (status != 0) {
        give_back(s);
        return status;
    }
    printf("gpstiles serve: http://%s%s/\n", host, strrchr(s->default_host, ':'));
    fflush(stdout);
    for (;;) {
        char unused[256];
        while (read(s->wake[0], unused, sizeof unused) > 0) {
        }
        take_reloads(s);
        for (struct conn *c; (c = queue_pop(&s->done, 0)) != NULL;)
            take_answer(s, c);
        turn(s);
    }
}
