/* clients.c: many clients that ask an HTTP server at the same time, each on a connection of its own that stays open, and that check every answer (bench/step52.py).
 * Usage: clients HOST PORT CLIENTS SECONDS QUESTIONS [WARM-UP SECONDS] [SEED]. Prints one line of JSON; exit code 1 if an answer is wrong, missing or refused, or if a client never got one.
 * Only right answers count for the speed and the times: whoever refuses much isn't fast. */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

/* A line of the file QUESTIONS has parts with tabs between them: what the answer is, GET or POST, the path, and for POST the body. The answer is =TEXT (its whole body, without the end of its last
 * line), #CRC (the CRC-32 of its body, in hexadecimal digits), or a text that lies in it somewhere. A line with HEADER in place of GET: what stands behind it goes with all questions.
 * As soon as a client has its answer, it asks the next question of the one list that all share, in another order each time it is through. */

enum { CLIENTS_MOST = 4096 };

struct question {
    char *answer, *request;
    size_t request_size;
};

struct client {
    int fd, connected, turned_away; /* so many times, one after the other */
    int fresh, served;              /* nothing has come on this connection yet; and it has had an answer, on this one or another */
    const struct question *q;
    size_t sent, got, room;
    char *in;
    uint64_t since;
};

static struct question *questions;
static uint32_t *order;
static size_t question_count, next_question, answer_count, answer_room, with_warm_up; /* right answers; `with_warm_up`: also those before the time was measured */
static uint32_t *took; /* how long each answer took, in units of 100 ns */
static uint64_t state = 1u, wrong, refused, failed, bytes_in, turned_away, reset_later; /* connections that were turned away; and such that took the question before */
static struct addrinfo *server;

static _Noreturn void give_up(const char *what, const char *more)
{
    fprintf(stderr, "clients: %s%s%s\n", what, more != NULL ? ": " : "", more != NULL ? more : "");
    exit(2);
}

static void *need(void *p)
{
    if (p == NULL)
        give_up("out of memory", NULL);
    return p;
}

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static uint64_t random_number(void)
{
    uint64_t x = state += UINT64_C(0x9E3779B97F4A7C15);
    x = (x ^ x >> 30u) * UINT64_C(0xBF58476D1CE4E5B9);
    x = (x ^ x >> 27u) * UINT64_C(0x94D049BB133111EB);
    return x ^ x >> 31u;
}

static void read_questions(const char *path, const char *host, const char *port)
{
    FILE *const f = fopen(path, "r");
    char *line = NULL, *headers = need(strdup(""));
    size_t room = 0u, lines = 0u;
    if (f == NULL)
        give_up(path, strerror(errno));
    for (ssize_t n; (n = getline(&line, &room, f)) > 0;) {
        char *part[4] = {line, NULL, NULL, NULL};
        line[n - (line[n - 1] == '\n')] = '\0';
        for (int i = 1; i < 4 && part[i - 1] != NULL; i++) {
            part[i] = strchr(part[i - 1], '\t');
            if (part[i] != NULL)
                *part[i]++ = '\0';
        }
        if (part[2] != NULL && strcmp(part[1], "HEADER") == 0) {
            const size_t old = strlen(headers), size = strlen(part[2]) + 3u;
            headers = need(realloc(headers, old + size));
            snprintf(headers + old, size, "%s\r\n", part[2]);
            continue;
        }
        const int post = part[2] != NULL && strcmp(part[1], "POST") == 0;
        if (part[2] == NULL || (!post && strcmp(part[1], "GET") != 0) || post != (part[3] != NULL))
            give_up("a line that is none of ANSWER GET PATH, ANSWER POST PATH BODY, and HEADER TEXT", path);
        if (question_count == lines) {
            lines = lines * 2u + 64u;
            questions = need(realloc(questions, lines * sizeof *questions));
        }
        const char *const body = post ? part[3] : "";
        const size_t size = strlen(part[2]) + strlen(host) + strlen(port) + strlen(headers) + strlen(body) + 120u;
        char *const request = need(malloc(size)), length[48] = "";
        if (post)
            snprintf(length, sizeof length, "Content-Length: %zu\r\n", strlen(body));
        const int written = snprintf(request, size, "%s %s HTTP/1.1\r\nHost: %s:%s\r\n%s%s\r\n%s", part[1], part[2], host, port, headers, length, body);
        questions[question_count++] = (struct question){need(strdup(part[0])), request, (size_t)written};
    }
    free(headers);
    free(line);
    fclose(f);
    if (question_count == 0u)
        give_up("no questions", path);
    order = need(malloc(question_count * sizeof *order));
    for (size_t i = 0u; i < question_count; i++)
        order[i] = (uint32_t)i;
}

static void ask(struct client *c)
{
    for (size_t i = next_question == 0u ? question_count : 0u; i > 1u; i--) {
        const size_t k = (size_t)(random_number() % i);
        const uint32_t t = order[i - 1u];
        order[i - 1u] = order[k];
        order[k] = t;
    }
    c->q = &questions[order[next_question]];
    next_question = (next_question + 1u) % question_count;
    c->sent = c->got = 0u;
    c->since = now_ns();
}

/* Begins a new connection, and go_on() looks what has become of it. Who is turned away tries again a little later: fd is -1 until then. */
static void connect_it(struct client *c)
{
    const int one = 1;
    if (c->fd >= 0)
        close(c->fd);
    c->fd = socket(server->ai_family, SOCK_STREAM, 0);
    if (c->fd < 0)
        give_up("can't open another connection", strerror(errno));
    fcntl(c->fd, F_SETFL, O_NONBLOCK);
    setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    c->connected = connect(c->fd, server->ai_addr, server->ai_addrlen) == 0 || errno != EINPROGRESS;
    c->fresh = 1;
}

/* macOS lets 128 wait to be accepted and turns away the others: some at once, and some only when they have asked. They ask again. */
static int try_again(struct client *c, int why)
{
    if (++c->turned_away == 1000)
        give_up("can't connect", strerror(why));
    turned_away++;
    close(c->fd);
    c->fd = -1;
    c->sent = 0u;
    return 0;
}

/* What stands behind a header's name, or NULL. `end`: where the headers end. */
static const char *header_of(const char *head, const char *end, const char *name)
{
    const size_t n = strlen(name);
    for (const char *line = strstr(head, "\r\n"); line != NULL && line < end; line = strstr(line + 2, "\r\n"))
        if (strncasecmp(line + 2, name, n) == 0)
            return line + 2 + n + strspn(line + 2 + n, " ");
    return NULL;
}

/* Puts the pieces of a body together that came with their sizes between them (Transfer-Encoding: chunked), once all are there: then they lie at its beginning. Returns its size, or -1: not yet. */
static ssize_t join_pieces(char *body, size_t n)
{
    size_t total = 0u;
    for (int join = 0; join < 2; join++) {
        for (size_t from = 0u, to = 0u;;) {
            const char *const line = from < n ? strstr(body + from, "\r\n") : NULL;
            const size_t size = line != NULL ? (size_t)strtoull(body + from, NULL, 16) : 0u, data = line != NULL ? (size_t)(line - body) + 2u : n;
            if (line == NULL || n - data < 2u || size > n - data - 2u)
                return -1;
            if (size == 0u) {
                total = to;
                break;
            }
            if (join)
                memmove(body + to, body + data, size);
            to += size;
            from = data + size + 2u;
        }
    }
    return (ssize_t)total;
}

static int is_right(const char *want, char *body, size_t n)
{
    if (want[0] == '#')
        return (uLong)strtoull(want + 1, NULL, 16) == crc32(0u, (const Bytef *)body, (uInt)n);
    while (n > 0u && (body[n - 1u] == '\n' || body[n - 1u] == '\r'))
        n--;
    body[n] = '\0';
    return want[0] == '=' ? strcmp(body, want + 1) == 0 : strstr(body, want) != NULL;
}

enum { LAST = 1, RIGHT = 2, REFUSED = 4, WRONG = 8, LOST = 16 };

/* 0: the answer isn't all there yet. Else what it is, and LAST if the server closes the connection after it. */
static int answered(struct client *c)
{
    c->in[c->got] = '\0';
    char *const end = strstr(c->in, "\r\n\r\n");
    if (end == NULL)
        return 0;
    char *const body = end + 4;
    size_t n = c->got - (size_t)(body - c->in);
    const char *const length = header_of(c->in, end, "Content-Length:"), *const coding = header_of(c->in, end, "Transfer-Encoding:"), *const closing = header_of(c->in, end, "Connection:");
    const ssize_t size = length != NULL ? (ssize_t)strtoull(length, NULL, 10) : coding != NULL ? join_pieces(body, n) : 0;
    if (size < 0 || (size_t)size > n)
        return 0;
    n = (size_t)size;
    int is = closing != NULL && strncasecmp(closing, "close", 5u) == 0 ? LAST : 0;
    if (strncmp(c->in, "HTTP/1.1 503", 12u) == 0) {
        is |= REFUSED;
    } else if (strncmp(c->in, "HTTP/1.1 200", 12u) == 0 && is_right(c->q->answer, body, n)) {
        is |= RIGHT;
    } else {
        static int told;
        is |= WRONG;
        if (told++ < 3)
            fprintf(stderr, "clients: wanted %s, got %.12s: %.200s\n  for %.300s\n", c->q->answer, c->in, body, c->q->request);
    }
    return is;
}

/* Sends or takes what there is. Returns what answered() says, or LOST if the server has hung up before. */
static int go_on(struct client *c)
{
    int why = 0;
    if (!c->connected && (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &why, &(socklen_t){sizeof why}) != 0 || why != 0))
        return try_again(c, why);
    c->connected = 1;
    if (c->sent < c->q->request_size) {
        const ssize_t n = send(c->fd, c->q->request + c->sent, c->q->request_size - c->sent, 0);
        c->sent += n > 0 ? (size_t)n : 0u;
        if (n >= 0 || errno == EAGAIN || errno == EINTR)
            return 0;
        return c->fresh ? try_again(c, errno) : LOST;
    }
    if (c->room - c->got < 4096u)
        c->in = need(realloc(c->in, c->room *= 2u));
    const ssize_t n = recv(c->fd, c->in + c->got, c->room - c->got - 1u, 0);
    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return 0;
    if (n < 0 && c->fresh && errno == ECONNRESET) {
        reset_later++;
        return try_again(c, errno);
    }
    if (n <= 0)
        return LOST;
    c->turned_away = c->fresh = 0;
    c->got += (size_t)n;
    bytes_in += (size_t)n;
    return answered(c);
}

static int by_time(const void *a, const void *b)
{
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

/* The time that this part of the answers took at most, in milliseconds (nearest rank). */
static double within(double part)
{
    size_t i = (size_t)(part * (double)answer_count);
    if (i > 0u && (double)i >= part * (double)answer_count)
        i--;
    return answer_count != 0u ? took[i] / 1e4 : 0.0;
}

static double processor_seconds(void)
{
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    return (double)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) + (double)(u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
}

int main(int argc, char **argv)
{
    const long clients = argc > 3 ? strtol(argv[3], NULL, 10) : 0;
    const double seconds = argc > 4 ? strtod(argv[4], NULL) : 0.0, warm = argc > 6 ? strtod(argv[6], NULL) : 1.0;
    if (argc < 6 || argc > 8 || clients < 1 || clients > CLIENTS_MOST || !(seconds > 0.0) || !(warm >= 0.0))
        give_up("usage: clients HOST PORT CLIENTS SECONDS QUESTIONS [WARM-UP SECONDS] [SEED], with 1 to 4096 clients", NULL);
    signal(SIGPIPE, SIG_IGN); /* who is turned away is a failure to count, not the end */
    state = argc > 7 ? strtoull(argv[7], NULL, 10) : 1u;
    read_questions(argv[5], argv[1], argv[2]);
    const struct addrinfo want = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM};
    if (getaddrinfo(argv[1], argv[2], &want, &server) != 0)
        give_up("unknown host", argv[1]);
    struct rlimit files;
    if (getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur < CLIENTS_MOST + 16u) {
        files.rlim_cur = files.rlim_max < CLIENTS_MOST + 16u ? files.rlim_max : CLIENTS_MOST + 16u;
        (void)setrlimit(RLIMIT_NOFILE, &files);
    }

    struct client *const all = need(calloc((size_t)clients, sizeof *all));
    struct pollfd *const set = need(calloc((size_t)clients, sizeof *set));
    for (long i = 0; i < clients; i++) {
        struct client *const c = &all[i];
        *c = (struct client){.fd = -1, .room = 65536u, .in = need(malloc(65536u))};
        connect_it(c);
        ask(c);
        if (i % 64 == 63)
            nanosleep(&(struct timespec){.tv_nsec = 5000000}, NULL); /* macOS forgets some if more than 128 wait to be accepted */
    }
    const uint64_t start = now_ns() + (uint64_t)(warm * 1e9), stop = start + (uint64_t)(seconds * 1e9);
    double busy = 0.0;
    uint64_t bad_before = 0u;
    int measuring = 0;
    for (uint64_t now = now_ns(); now < stop; now = now_ns()) {
        if (!measuring && now >= start) {
            measuring = 1;
            busy = processor_seconds();
            bad_before = wrong + refused + failed;
            bytes_in = wrong = refused = failed = 0u;
        }
        int away = 0;
        for (long i = 0; i < clients; i++) {
            away |= all[i].fd < 0;
            set[i] = (struct pollfd){.fd = all[i].fd, .events = all[i].sent < all[i].q->request_size ? POLLOUT : POLLIN};
        }
        if (poll(set, (nfds_t)clients, away ? 5 : 100) < 0 && errno != EINTR)
            give_up("poll", strerror(errno));
        for (long i = 0; i < clients; i++) {
            struct client *const c = &all[i];
            const int done = set[i].revents != 0 ? go_on(c) : 0;
            if (set[i].fd < 0)
                connect_it(c);
            if (done == 0)
                continue;
            const uint64_t ended = now_ns();
            wrong += (done & WRONG) != 0;
            refused += (done & REFUSED) != 0;
            failed += (done & LOST) != 0;
            with_warm_up += (done & RIGHT) != 0;
            c->served |= (done & RIGHT) != 0;
            if ((done & (LAST | LOST)) != 0)
                connect_it(c);
            if ((done & RIGHT) != 0 && ended >= start && ended <= stop) { /* also who has waited since before */
                if (answer_count == answer_room) {
                    answer_room = answer_room * 2u + 65536u;
                    took = need(realloc(took, answer_room * sizeof *took));
                }
                const uint64_t t = (ended - c->since) / 100u;
                took[answer_count++] = t < UINT32_MAX ? (uint32_t)t : UINT32_MAX;
            }
            if (ended <= stop) /* (else it has waited until the end) */
                ask(c);
        }
    }
    busy = (processor_seconds() - busy) / seconds;
    uint64_t longest = 0u; /* of those who still wait */
    long never = 0;        /* had an answer */
    for (long i = 0; i < clients; i++) {
        longest = all[i].since < stop && stop - all[i].since > longest ? stop - all[i].since : longest;
        never += !all[i].served;
    }
    if (answer_count != 0u)
        qsort(took, answer_count, sizeof *took, by_time);
    printf("{\"clients\": %ld, \"seconds\": %g, \"answers\": %zu, \"per_second\": %.1f, \"p50_ms\": %.3f, \"p95_ms\": %.3f, \"p99_ms\": %.3f, \"most_ms\": %.3f, \"still_waiting_ms\": %.3f, "
           "\"never_served\": %ld, \"wrong\": %" PRIu64 ", \"refused\": %" PRIu64 ", \"failed\": %" PRIu64 ", \"bad_in_warm_up\": %" PRIu64 ", \"with_warm_up\": %zu, \"turned_away\": %" PRIu64 ", \"reset_later\": %" PRIu64
           ", \"bytes_per_second\": %.0f, \"client_busy\": %.2f}\n",
           clients, seconds, answer_count, (double)answer_count / seconds, within(.5), within(.95), within(.99), within(1.0), (double)longest / 1e6, never, wrong, refused, failed, bad_before, with_warm_up, turned_away,
           reset_later, (double)bytes_in / seconds, busy);
    return wrong != 0u || refused != 0u || failed != 0u || bad_before != 0u || never != 0 || answer_count == 0u;
}
