/* contract.c: checks what include/gpstiles.h promises, against its own answers over a few small files (step 43). Written from
 * the header alone, without a look at the library's source. Usage: contract FOLDER, after make_data.py FOLDER GPSTILES. */
#define _POSIX_C_SOURCE 200809L
#include "gpstiles.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef __has_feature
#define __has_feature(x) 0
#endif
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || defined(__SANITIZE_ADDRESS__) ||                      \
    defined(__SANITIZE_THREAD__)
#define SMALL_STACK (4u << 20) // a sanitizer's own needs
#else
#define SMALL_STACK (128u << 10)
#endif
#define LEN(a) (sizeof(a) / sizeof((a)[0]))
#define INIT(type) ((type){.struct_size = sizeof(type)})
#define MIB UINT64_C(1048576)
#define CELLS 65536
#define BOX GPSTILES_WHERE_BBOX
#define POLY GPSTILES_WHERE_POLYGON
#define TIME GPSTILES_WHERE_TIME
#define ARG GPSTILES_ERR_ARGUMENT
#define UNSUP GPSTILES_ERR_UNSUPPORTED
#define CORRUPT GPSTILES_ERR_CORRUPT
#define NO_TIME GPSTILES_ERR_NO_TIME
#define CANCEL GPSTILES_ERR_CANCELLED
#define DONE GPSTILES_DONE
typedef gpstiles_dataset Dataset;
typedef gpstiles_scan Scan;
typedef gpstiles_where Where;
typedef gpstiles_batch Batch;
typedef gpstiles_info Info;
typedef gpstiles_options Options;

static atomic_uint passed, failed;
static _Thread_local gpstiles_error error;
static _Thread_local const char *context = "general";
static _Thread_local size_t trial;
static _Thread_local bool damaged;

static bool check(bool ok, int line, const char *expr)
{
    if (ok)
        ++passed;
    else {
        ++failed;
        fprintf(stderr, "%s:%d [%s %zu] %s\n", __FILE__, line, context, trial, expr);
    }
    return ok;
}

#define CHECK(x) check((x), __LINE__, #x)

static bool status(int got, int want, int line, const char *expr)
{
    bool valid = got >= 0 || (error.code == got && error.message[0] && memchr(error.message, 0, sizeof error.message));
    if ((got == want || (damaged && got == CORRUPT)) && valid)
        ++passed;
    else {
        ++failed;
        fprintf(stderr, "%s:%d [%s %zu] %s expected %d got %d (err %d %.247s)\n", __FILE__, line, context, trial, expr, want, got,
                error.code, error.message);
    }
    return got == want;
}

#define EXPECT(code, call) (memset(&error, 0, sizeof error), status((call), (code), __LINE__, #call))
#define OK(call) EXPECT(GPSTILES_OK, call)

static void *allocate(size_t n, size_t size)
{
    void *p = calloc(n ? n : 1, size);
    if (!p) {
        perror("calloc");
        exit(2);
    }
    return p;
}

typedef struct {
    uint32_t x, y;
    int64_t t;
} Point;

typedef struct {
    Point *p;
    size_t n;
    uint32_t step, segments;
    uint64_t bytes;
    size_t all; // points of the whole file, if p is only a part of them
} Data;

static const double units = 4294967296., pi = 3.14159265358979323846;

static uint32_t world_x(double lon)
{
    return lon == 180 ? UINT32_MAX : (uint32_t)floor((lon + 180) / 360 * units);
}

static uint32_t world_y(double lat)
{
    double y = floor((1 - asinh(tan(lat * pi / 180)) / pi) * (units / 2));
    return y < 0 ? 0 : y > UINT32_MAX ? UINT32_MAX : (uint32_t)y;
}

static double longitude(uint32_t x)
{
    return (x + .5) / units * 360 - 180;
}

static double latitude(uint32_t y)
{
    return atan(sinh(pi * (1 - 2 * (y + .5) / units))) * 180 / pi;
}

static uint64_t file_size(const char *name)
{
    struct stat st;
    if (stat(name, &st)) {
        perror(name);
        exit(2);
    }
    return (uint64_t)st.st_size;
}

static Data read_data(const char *stem, uint32_t step, unsigned parts)
{
    Data d = {.p = allocate(50000, sizeof(Point)), .step = step, .segments = parts ? parts : 1};
    for (unsigned i = 0; i < d.segments; ++i) {
        char name[64], part[32];
        snprintf(part, sizeof part, "part%u", i);
        const char *base = parts ? part : stem;
        snprintf(name, sizeof name, "%s.gpt2", base);
        d.bytes += file_size(name);
        snprintf(name, sizeof name, "%s.txt", base);
        FILE *f = fopen(name, "r");
        if (!f) {
            perror(name);
            exit(2);
        }
        double a, b;
        int64_t t;
        while (fscanf(f, "%lf%lf%" SCNd64, &a, &b, &t) == 3) {
            if (d.n >= 50000)
                exit(2);
            d.p[d.n++] = (Point){world_x(a == 180 ? -180 : a), world_y(b), t};
        }
        if (!feof(f) || fclose(f))
            exit(2);
    }
    return d;
}

static void round_times(Data d, int64_t origin)
{
    for (size_t i = 0; i < d.n; i++) {
        int64_t delta = d.p[i].t - origin;
        d.p[i].t -= ((delta % d.step) + d.step) % d.step;
    }
}

static int compare_time(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

static int compare_point(const void *a, const void *b)
{
    const Point *p = a, *q = b;
    if (p->x != q->x)
        return p->x < q->x ? -1 : 1;
    if (p->y != q->y)
        return p->y < q->y ? -1 : 1;
    return compare_time(&p->t, &q->t);
}

static Where box(double w, double s, double e, double n)
{
    return (Where){.struct_size = sizeof(Where), .use = BOX, .west = w, .south = s, .east = e, .north = n};
}

static Where polygon(const double *v, uint32_t n)
{
    return (Where){.struct_size = sizeof(Where), .use = POLY, .corners = v, .corner_count = n};
}

static Where window(int64_t a, int64_t b)
{
    return (Where){.struct_size = sizeof(Where), .use = TIME, .t0 = a, .t1 = b};
}

// Compare signed products exactly, including spans wider than INT32_MAX.
static int orientation(Point a, Point b, Point p)
{
    int64_t dx = (int64_t)b.x - a.x, dy = (int64_t)b.y - a.y;
    int64_t px = (int64_t)p.x - a.x, py = (int64_t)p.y - a.y;
    uint64_t left = (uint64_t)llabs(dx) * (uint64_t)llabs(py);
    uint64_t right = (uint64_t)llabs(dy) * (uint64_t)llabs(px);
    bool neg = left && ((dx < 0) != (py < 0));
    if (neg != (right && ((dy < 0) != (px < 0))))
        return neg ? -1 : 1;
    return ((left > right) - (left < right)) * (neg ? -1 : 1);
}

static bool between(uint32_t x, uint32_t a, uint32_t b)
{
    return (a <= x && x <= b) || (b <= x && x <= a);
}

static bool inside(Point p, const Point *v, unsigned n)
{
    bool in = false;
    for (unsigned i = 0, j = n - 1; i < n; j = i++) {
        Point a = v[j], b = v[i];
        int side = orientation(a, b, p);
        if (!side && between(p.x, a.x, b.x) && between(p.y, a.y, b.y))
            return true;
        if ((a.y > p.y) != (b.y > p.y) && (side > 0) == (b.y > a.y))
            in = !in;
    }
    return in;
}

static Data select_rows(Data d, const Where *w)
{
    Data r = d;
    r.p = allocate(d.n, sizeof(Point));
    r.n = 0;
    r.all = d.all ? d.all : d.n;
    Point corners[65];
    unsigned use = w ? w->use : 0;
    if (use & POLY)
        for (unsigned i = 0; i < w->corner_count; ++i)
            corners[i] = (Point){world_x(w->corners[2 * i]), world_y(w->corners[2 * i + 1]), 0};
    for (size_t i = 0; i < d.n; ++i) {
        Point p = d.p[i];
        if ((use & TIME) && (p.t < w->t0 || p.t > w->t1))
            continue;
        if ((use & BOX) &&
            (p.x < world_x(w->west) || p.x > world_x(w->east) || p.y < world_y(w->north) || p.y > world_y(w->south)))
            continue;
        if ((use & POLY) && !inside(p, corners, w->corner_count))
            continue;
        r.p[r.n++] = p;
    }
    qsort(r.p, r.n, sizeof(Point), compare_point);
    return r;
}

static Dataset *open_file(const char *path, const Options *opts)
{
    Dataset *ds = NULL;
    if (!OK(gpstiles_open(path, opts, &ds, &error))) {
        CHECK(!ds);
        return NULL;
    }
    CHECK(ds != NULL);
    return ds;
}

static Info metadata(Dataset *ds, Data d, bool manifest)
{
    Info info = INIT(Info);
    if (!OK(gpstiles_get_info(ds, &info, &error)))
        return info;
    CHECK(info.points == d.n && info.has_time == (d.step != 0));
    CHECK(info.time_step == d.step && info.segments == d.segments);
    CHECK(info.bytes == d.bytes);
    if (!manifest)
        CHECK(info.generation == 0);
    bool hex = info.fingerprint[32] == 0;
    for (unsigned i = 0; i < 32; i++)
        hex = hex && isxdigit((unsigned char)info.fingerprint[i]);
    CHECK(hex);
    uint32_t xmin = UINT32_MAX, xmax = 0, ymin = UINT32_MAX, ymax = 0;
    int64_t tmin = INT64_MAX, tmax = INT64_MIN;
    for (size_t i = 0; i < d.n; i++) {
        Point p = d.p[i];
        if (p.x < xmin)
            xmin = p.x;
        if (p.x > xmax)
            xmax = p.x;
        if (p.y < ymin)
            ymin = p.y;
        if (p.y > ymax)
            ymax = p.y;
        if (p.t < tmin)
            tmin = p.t;
        if (p.t > tmax)
            tmax = p.t;
    }
    CHECK(info.time_min == (d.n ? tmin : 0) && info.time_max == (d.n ? tmax : 0));
    CHECK(info.west == (d.n ? longitude(xmin) : 0) && info.east == (d.n ? longitude(xmax) : 0));
    CHECK(fabs(info.north - (d.n ? latitude(ymin) : 0)) < 1e-11 && fabs(info.south - (d.n ? latitude(ymax) : 0)) < 1e-11);
    return info;
}

static void count_rows(Dataset *ds, const Where *w, size_t expected)
{
    uint64_t n = UINT64_MAX;
    if (OK(gpstiles_count(ds, w, &n, &error)))
        CHECK(n == expected);
    else
        CHECK(n == UINT64_MAX);
}

static void histogram(Dataset *ds, const Where *w, Data r, const int64_t *edges, uint32_t m)
{
    uint64_t *bins = allocate(m, sizeof *bins), *want = allocate(m, sizeof *want);
    for (size_t j = 0; j < r.n; j++) {
        int64_t t = r.p[j].t;
        for (unsigned i = 0; i + 1 < m; i++)
            if (edges[i] <= t && t < edges[i + 1]) {
                ++want[i];
                break;
            }
    }
    memset(bins, 0xff, m * sizeof *bins);
    if (OK(gpstiles_time_histogram(ds, w, edges, m, bins, &error))) {
        CHECK(!memcmp(bins, want, (m - 1) * sizeof *bins));
    } else
        for (unsigned i = 0; i + 1 < m; ++i)
            CHECK(bins[i] == UINT64_MAX);
    CHECK(bins[m - 1] == UINT64_MAX);
    free(want);
    free(bins);
}

static void quantiles(Dataset *ds, const Where *w, Data r, const double *q, uint32_t m)
{
    int64_t *sorted = allocate(r.n, sizeof *sorted), times[257];
    for (size_t i = 0; i < r.n; ++i)
        sorted[i] = r.p[i].t;
    qsort(sorted, r.n, sizeof *sorted, compare_time);
    for (unsigned i = 0; i <= m; ++i)
        times[i] = INT64_MIN;
    uint64_t count = UINT64_MAX;
    bool ok = OK(gpstiles_time_quantiles(ds, w, q, m, times, &count, &error));
    CHECK(count == (ok ? r.n : UINT64_MAX));
    for (unsigned i = 0; i < m; ++i) {
        double k = ceil((double)r.n * (q[i] - ldexp(1, -50)));
        CHECK(times[i] == (ok && r.n ? sorted[k > 1 ? (size_t)k - 1 : 0] : INT64_MIN));
    }
    CHECK(times[m] == INT64_MIN);
    free(sorted);
}

static void tile(Dataset *ds, const Where *w, Data r, unsigned z, uint32_t x, uint32_t y)
{
    uint64_t *want = allocate(CELLS, sizeof *want), *got = allocate(CELLS + 1, sizeof *got);
    uint64_t sum = 0, total = UINT64_MAX;
    for (size_t i = 0; i < r.n; ++i) {
        unsigned a = r.p[i].x >> (24 - z), b = r.p[i].y >> (24 - z);
        if (a / 256 == x && b / 256 == y) {
            ++want[(b % 256) * 256 + a % 256];
            ++sum;
        }
    }
    memset(got, 0xff, (CELLS + 1) * sizeof *got);
    if (OK(gpstiles_tile_counts(ds, z, x, y, w, got, &total, &error))) {
        CHECK(total == sum && !memcmp(got, want, CELLS * sizeof *got));
    } else {
        CHECK(total == UINT64_MAX);
        for (unsigned i = 0; i < CELLS; i++)
            if (got[i] != UINT64_MAX) {
                CHECK(false);
                break;
            }
    }
    CHECK(got[CELLS] == UINT64_MAX);
    free(want);
    free(got);
}

typedef struct {
    uint64_t first;
    size_t start, n;
} Run;

typedef struct {
    Point *points;
    uint64_t *numbers;
    Run *runs;
    size_t n, nr, limit;
    bool timed;
    pthread_mutex_t mutex;
} Result;

static int compare_run(const void *a, const void *b)
{
    const Run *x = a, *y = b;
    return (x->first > y->first) - (x->first < y->first);
}

static void begin_result(Result *out, Data r)
{
    out->points = allocate(r.n, sizeof(Point));
    out->numbers = allocate(r.n, sizeof *out->numbers);
    out->runs = allocate(r.n, sizeof(Run));
    out->n = out->nr = 0;
    out->limit = r.n;
    out->timed = r.step != 0;
    if (pthread_mutex_init(&out->mutex, NULL))
        exit(2);
}

// Reconstruct a single stream by sorting batches, never by thread completion.
static Point *finish_result(Result *out, Data r, const Point *reference, bool complete)
{
    Point *stream = allocate(r.n, sizeof(Point));
    if (complete && CHECK(out->n == r.n)) {
        qsort(out->runs, out->nr, sizeof(Run), compare_run);
        size_t next = 0;
        uint64_t after = 0; // the smallest number that the next row can have
        bool growing = true;
        for (size_t i = 0; i < out->nr; ++i) {
            Run a = out->runs[i];
            for (size_t j = 0; j < a.n; j++) {
                growing = growing && out->numbers[a.start + j] >= after;
                after = out->numbers[a.start + j] + 1;
            }
            memcpy(stream + next, out->points + a.start, a.n * sizeof(Point));
            next += a.n;
        }
        CHECK(growing && after <= (r.all ? r.all : r.n)); // so all rows of a file have the numbers 0, 1, 2, ...
        if (reference)
            CHECK(!memcmp(stream, reference, r.n * sizeof(Point)));
        qsort(out->points, out->n, sizeof(Point), compare_point);
        CHECK(!memcmp(out->points, r.p, r.n * sizeof(Point)));
    }
    free(out->points);
    free(out->numbers);
    free(out->runs);
    pthread_mutex_destroy(&out->mutex);
    return stream;
}

static Scan *start_scan(Dataset *ds, const Where *w, size_t n)
{
    Scan *s = NULL;
    uint64_t bound = 0;
    if (!OK(gpstiles_scan_open(ds, w, &s, &bound, &error))) {
        CHECK(!s && !bound);
        return NULL;
    }
    CHECK(s && bound >= n);
    return s;
}

static Scan *another(Scan *s)
{
    Scan *f = NULL;
    OK(gpstiles_scan_fork(s, &f, &error));
    CHECK(f && f != s);
    return f;
}

typedef struct {
    double *lon, *lat;
    uint32_t *x, *y;
    int64_t *t;
    uint64_t *row;
} Columns;

static Columns columns(size_t n)
{
    return (Columns){allocate(n + 1, sizeof(double)), allocate(n + 1, sizeof(double)), allocate(n + 1, sizeof(uint32_t)),
                     allocate(n + 1, sizeof(uint32_t)), allocate(n + 1, sizeof(int64_t)),  allocate(n + 1, sizeof(uint64_t))};
}

static void free_columns(Columns c)
{
    free(c.lon);
    free(c.lat);
    free(c.x);
    free(c.y);
    free(c.t);
    free(c.row);
}

static int receive(Scan *s, Result *out, uint32_t cap, Columns c, int expected)
{
    Batch b = INIT(Batch);
    b.capacity = cap;
    b.x = c.x;
    b.y = c.y;
    b.lon = c.lon;
    b.lat = c.lat;
    b.time = out->timed ? c.t : NULL;
    b.row = c.row;
    c.x[cap] = c.y[cap] = 123;
    c.lon[cap] = c.lat[cap] = 123;
    c.t[cap] = 123;
    c.row[cap] = 123;
    b.rows = UINT32_MAX;
    b.first_row = UINT64_MAX;
    memset(&error, 0, sizeof error);
    int rc = gpstiles_scan_next(s, &b, &error);
    if (rc == DONE && expected == 0) {
        CHECK(b.rows == 0);
        return rc;
    }
    status(rc, expected, __LINE__, "gpstiles_scan_next");
    if (rc != 0) {
        CHECK(b.rows == UINT32_MAX && b.first_row == UINT64_MAX);
        return rc;
    }
    if (!CHECK(b.rows && b.rows <= cap))
        return ARG;
    CHECK(c.x[cap] == 123 && c.y[cap] == 123 && c.lon[cap] == 123 && c.lat[cap] == 123 && c.t[cap] == 123 && c.row[cap] == 123);
    CHECK(c.row[0] == b.first_row);
    pthread_mutex_lock(&out->mutex);
    size_t offset = out->n;
    if (!CHECK(offset + b.rows <= out->limit)) {
        pthread_mutex_unlock(&out->mutex);
        return ARG;
    }
    out->runs[out->nr++] = (Run){b.first_row, offset, b.rows};
    out->n += b.rows;
    pthread_mutex_unlock(&out->mutex);
    bool centers = true;
    for (unsigned i = 0; i < b.rows; i++) {
        out->points[offset + i] = (Point){c.x[i], c.y[i], out->timed ? c.t[i] : 0};
        out->numbers[offset + i] = c.row[i];
        centers = centers && c.lon[i] == longitude(c.x[i]) && fabs(c.lat[i] - latitude(c.y[i])) < 1e-11;
    }
    CHECK(centers);
    return rc;
}

static int drain(Scan *s, Result *out, uint32_t cap)
{
    Columns c = columns(cap);
    int rc;
    do {
        rc = receive(s, out, cap, c, 0);
    } while (!rc);
    if (rc == DONE)
        CHECK(receive(s, out, cap, c, 0) == DONE);
    free_columns(c);
    return rc;
}

static Point *scan_rows(Dataset *ds, const Where *w, Data r, uint32_t cap, const Point *ref)
{
    Scan *s = start_scan(ds, w, r.n);
    if (!s)
        return NULL;
    Result out;
    begin_result(&out, r);
    int rc = drain(s, &out, cap);
    if (rc == CORRUPT) {
        Columns c = columns(1);
        receive(s, &out, 1, c, CORRUPT);
        free_columns(c);
    }
    gpstiles_scan_close(s);
    return finish_result(&out, r, ref, rc == DONE);
}

static void questions(Dataset *ds, Data d, const Where *w)
{
    static const int64_t edges[] = {INT64_MIN, -65536, -1, 0, 1, 41, 42, 43, 59, 60, 61, 120, 65535, 65536, INT64_MAX};
    static const double q[] = {1, .29, .5, 0, .5, .01, .07, .99, 1e-19, .3333333333333333};
    Data r = select_rows(d, w);
    count_rows(ds, w, r.n);
    if (d.step) {
        histogram(ds, w, r, edges, LEN(edges));
        quantiles(ds, w, r, q, LEN(q));
    }
    if (!w || !(w->use & (BOX | POLY))) {
        tile(ds, w, r, 0, 0, 0);
        tile(ds, w, r, 24, world_x(45) >> 8, world_y(0) >> 8);
        tile(ds, w, r, 4, 0, 0);
    }
    free(scan_rows(ds, w, r, 173, NULL));
    free(r.p);
}

static void boundaries(Dataset *ds, Data d)
{
    Where boxes[] = {INIT(Where),
                     box(-180, -85.0511, 180, 85.0511),
                     box(-180, -85.0511, -180, 85.0511),
                     box(180, -85.0511, 180, 85.0511),
                     box(-180, 0, 180, 0),
                     box(45, 0, 45, 0),
                     box(0, -85.0511, 0, 85.0511),
                     box(-180, 85.0511, 180, 85.0511),
                     box(-180, -85.0511, 180, -85.0511),
                     box(45.00000001, -1e-9, 45.00000002, 0),
                     box(13, 11, 13, 11),
                     box(-90, -45, 90, 45),
                     box(-180, -GPSTILES_MAX_LAT, 180, GPSTILES_MAX_LAT),
                     box(-180, GPSTILES_MAX_LAT, 180, GPSTILES_MAX_LAT)};
    boxes[0].west = NAN;
    boxes[0].t0 = 9;
    for (size_t i = 0; i < LEN(boxes); i++) {
        trial = i;
        questions(ds, d, &boxes[i]);
    }
}

static void polygons(Dataset *ds, Data d)
{
    double concave[] = {-90, -45, 90, -45, 90, 45, 45, 0, -90, 45, -90, -45};
    double reverse[] = {-90, 45, 45, 0, 90, 45, 90, -45, -90, -45};
    double half[] = {-90, -GPSTILES_MAX_LAT, 90, -GPSTILES_MAX_LAT, 90, GPSTILES_MAX_LAT, -90, GPSTILES_MAX_LAT};
    double triangle[] = {-90, 0, 90, 0, 0, 45};
    double east[] = {0, 0, 180, 0, 180, 45, 0, 45};
    double west[] = {-180, 0, 0, 0, 0, 45, -180, 45};
    double ring[130];
    for (int i = 0; i <= 64; i++) {
        ring[2 * i] = 60 * cos(2 * pi * (i % 64) / 64);
        ring[2 * i + 1] = 60 * sin(2 * pi * (i % 64) / 64);
    }
    Where filters[] = {polygon(concave, 5), polygon(concave, 6), polygon(reverse, 5), polygon(half, 4), polygon(triangle, 3),
                       polygon(ring, 64),   polygon(ring, 65),   polygon(west, 4),    polygon(east, 4)};
    filters[1].effort = 1;
    filters[2].effort = 1000;
    for (size_t i = 0; i < LEN(filters); i++) {
        trial = i;
        questions(ds, d, &filters[i]);
    }
}

static void time_windows(Dataset *ds, Data d)
{
    double v[] = {-90, -45, 90, -45, 90, 45, -90, 45};
    Where filters[] = {window(INT64_MIN, INT64_MAX),
                       window(1, 0),
                       window(INT64_MAX, INT64_MIN),
                       window(42, 42),
                       window(-1, 0),
                       window(59, 60),
                       window(61, 119),
                       window(-65536, 65535),
                       window(-119, -119),
                       window(-118, -60),
                       window(-59, -59),
                       window(1, 1),
                       window(INT64_C(-5242880000), INT64_C(-5242880000)),
                       window(INT64_C(5242880000), INT64_C(5242945535)),
                       window(INT64_MIN, INT64_MIN),
                       window(INT64_MAX, INT64_MAX),
                       box(45, 0, 90, 45),
                       polygon(v, 4)};
    for (size_t i = 0; i < LEN(filters); i++) {
        if (!(filters[i].use & TIME)) {
            filters[i].use |= TIME;
            filters[i].t0 = 42;
            filters[i].t1 = 60;
        }
        trial = i;
        questions(ds, d, &filters[i]);
    }
}

static void question_limits(Dataset *ds, Data d)
{
    int64_t edges[4097];
    double q[256];
    for (int i = 0; i <= 4096; i++)
        edges[i] = i - 100;
    for (int i = 0; i < 256; i++)
        q[i] = (255 - i) / 255.;
    histogram(ds, NULL, d, edges, 4097);
    histogram(ds, NULL, d, edges + 142, 2);
    quantiles(ds, NULL, d, q, 1);
    quantiles(ds, NULL, d, q, 256);
    for (unsigned z = 0; z <= 24; z++) {
        Point p = d.p[z % d.n];
        tile(ds, NULL, d, z, z ? p.x >> (32 - z) : 0, z ? p.y >> (32 - z) : 0);
    }
}

static void fixture(const char *name, Data d, bool full)
{
    context = name;
    trial = 0;
    Dataset *ds = open_file(name, NULL);
    if (!ds)
        return;
    OK(gpstiles_verify(ds, &error));
    metadata(ds, d, strstr(name, ".gpsm") != NULL);
    questions(ds, d, NULL);
    if (full) {
        boundaries(ds, d);
        polygons(ds, d);
        if (d.step) {
            time_windows(ds, d);
            question_limits(ds, d);
        }
    }
    gpstiles_close(ds);
}

static const int64_t two_edges[] = {0, 60};
static const double median = .5;
static max_align_t sentinel;
#define MARK ((void *)&sentinel)

static void bad_open(const char *path, const Options *opts, int code)
{
    Dataset *ds = MARK;
    EXPECT(code, gpstiles_open(path, opts, &ds, &error));
    CHECK(ds == NULL);
    if (ds && ds != MARK)
        gpstiles_close(ds);
}

static void cache_limits(void)
{
    context = "cache";
    const uint64_t sizes[] = {0, 1, MIB - 1, MIB, MIB + 1, 4096 * MIB, 4096 * MIB + 1, UINT64_MAX};
    for (size_t i = 0; i < LEN(sizes); i++) {
        uint64_t bytes = sizes[i];
        trial = i;
        bool valid = bytes >= MIB && bytes <= 4096 * MIB;
        gpstiles_cache *cache = MARK;
        EXPECT(valid ? 0 : ARG, gpstiles_cache_create(bytes, &cache, &error));
        CHECK(valid ? cache && cache != MARK : !cache);
        Options opts = INIT(Options);
        opts.cache_bytes = bytes;
        if (valid || !bytes)
            gpstiles_close(open_file("tiny.gpt2", &opts));
        else
            bad_open("tiny.gpt2", &opts, ARG);
        if (cache && cache != MARK) {
            opts.cache = cache;
            bad_open("tiny.gpt2", &opts, ARG);
            gpstiles_cache_release(cache);
        }
    }
}

/* gpstiles_options.known: the same dataset again as long as the path leads to its file. */
static void known_dataset(Data d)
{
    context = "known";
    Dataset *first = open_file("tiny.gpt2", NULL);
    for (unsigned i = 0; i < 100; i++) {
        trial = i;
        Options opts = INIT(Options);
        opts.known = first;
        Dataset *again = open_file("tiny.gpt2", &opts);
        CHECK(again == first);
        gpstiles_close(first); /* one of the two */
        count_rows(again, NULL, d.n);
    }
    Options opts = INIT(Options);
    opts.known = first;
    Dataset *other = open_file("empty.gpt2", &opts);
    CHECK(other != first);
    count_rows(other, NULL, 0);
    gpstiles_close(other);
    bad_open("missing.gpt2", &opts, GPSTILES_ERR_IO);
    count_rows(first, NULL, d.n);
    gpstiles_close(first);
}

static bool unchanged(const uint64_t *buffer, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (buffer[i] != UINT64_MAX)
            return false;
    return true;
}

static void bad_tile(Dataset *ds, const Where *w, unsigned z, unsigned x, unsigned y, int code)
{
    uint64_t *cells = allocate(CELLS, sizeof *cells), total = 123;
    memset(cells, 0xff, CELLS * sizeof *cells);
    EXPECT(code, gpstiles_tile_counts(ds, z, x, y, w, cells, &total, &error));
    CHECK(total == 123 && unchanged(cells, CELLS));
    free(cells);
}

static void bad_hist(Dataset *ds, const Where *w, const int64_t *e, unsigned n, int code)
{
    uint64_t bins[4098];
    memset(bins, 0xff, sizeof bins);
    EXPECT(code, gpstiles_time_histogram(ds, w, e, n, bins, &error));
    CHECK(unchanged(bins, LEN(bins)));
}

static void bad_shares(Dataset *ds, const Where *w, const double *q, unsigned n, int code)
{
    int64_t times[257] = {0};
    uint64_t count = 123;
    EXPECT(code, gpstiles_time_quantiles(ds, w, q, n, times, &count, &error));
    CHECK(count == 123 && !memcmp(times, (int64_t[257]){0}, sizeof times));
}

static void bad_filter(Dataset *ds, const Where *w, int code)
{
    uint64_t n = 123;
    EXPECT(code, gpstiles_count(ds, w, &n, &error));
    CHECK(n == 123);
    Scan *s = MARK;
    EXPECT(code, gpstiles_scan_open(ds, w, &s, &n, &error));
    CHECK(!s && n == 123);
    if (s && s != MARK)
        gpstiles_scan_close(s);
    bad_hist(ds, w, two_edges, 2, code);
    bad_shares(ds, w, &median, 1, code);
}

static void invalid_questions(Dataset *ds)
{
    context = "invalid question";
    double flat[] = {1, 1, 2, 1, 3, 1, 4, 4}, crossed[] = {1, 1, 4, 4, 1, 4, 4, 1};
    double touch[] = {1, 1, 4, 1, 4, 4, 3, 1, 1, 4}, duplicate[] = {1, 1, 1, 1, 2, 3, 5, 6};
    double nonfinite[] = {1, 1, NAN, 1, 3, 4}, large[132], wide[] = {-100, 0, 100, 0, 0, 45};
    double map[] = {-180, -85, 180, -85, 180, 85, -180, 85};
    for (int i = 0; i < 66; i++) {
        large[2 * i] = 30 * cos(i * 2 * pi / 66);
        large[2 * i + 1] = 30 * sin(i * 2 * pi / 66);
    }
    Where invalid[] = {box(1, 0, -1, 1),   box(-1, 1, 1, 0),    box(NAN, 0, 1, 1), box(0, 0, INFINITY, 1), box(-181, 0, 1, 1),
                       box(0, -90, 1, 90), polygon(NULL, 3),    polygon(flat, 0),  polygon(flat, 2),       polygon(large, 66),
                       polygon(flat, 4),   polygon(crossed, 4), polygon(touch, 5), polygon(duplicate, 4),  polygon(nonfinite, 3),
                       polygon(large, 3),  polygon(large, 3),   polygon(wide, 3),  polygon(map, 4),
                       box(0, 0, 1, nextafter(GPSTILES_MAX_LAT, 90)), box(0, nextafter(-GPSTILES_MAX_LAT, -90), 1, 0)};
    invalid[15].use |= BOX;
    invalid[16].effort = 1001;
    for (size_t i = 0; i < LEN(invalid); i++) {
        trial = i;
        bad_filter(ds, &invalid[i], ARG);
    }
    Where w = box(-10, -10, 10, 10);
    bad_tile(ds, &w, 0, 0, 0, ARG);
    w = polygon(large, 3);
    bad_tile(ds, &w, 0, 0, 0, ARG);
    bad_tile(ds, NULL, 25, 0, 0, ARG);
    bad_tile(ds, NULL, UINT32_MAX, 0, 0, ARG);
    bad_tile(ds, NULL, 0, 1, 0, ARG);
    bad_tile(ds, NULL, 24, 0, 1u << 24, ARG);
    int64_t edges[4098];
    for (int i = 0; i < 4098; i++)
        edges[i] = i;
    bad_hist(ds, NULL, edges, 0, ARG);
    bad_hist(ds, NULL, edges, 1, ARG);
    bad_hist(ds, NULL, edges, 4098, ARG);
    edges[4096] = 4095;
    bad_hist(ds, NULL, edges, 4097, ARG);
    edges[4096] = -1;
    bad_hist(ds, NULL, edges, 4097, ARG);
    double q[257] = {0};
    bad_shares(ds, NULL, q, 0, ARG);
    bad_shares(ds, NULL, q, 257, ARG);
    double bad[] = {-1e-10, 1.00000001, NAN, INFINITY, -INFINITY};
    for (size_t i = 0; i < LEN(bad); i++) {
        q[255] = bad[i];
        bad_shares(ds, NULL, q, 256, ARG);
    }
}

static void null_arguments(Dataset *ds)
{
    context = "NULL";
    trial = 0;
    gpstiles_cache_release(NULL);
    gpstiles_close(NULL);
    gpstiles_scan_close(NULL);
    gpstiles_scan_cancel(NULL);
    EXPECT(ARG, gpstiles_cache_create(MIB, NULL, &error));
    bad_open(NULL, NULL, ARG);
    EXPECT(ARG, gpstiles_open("tiny.gpt2", NULL, NULL, &error));
    EXPECT(ARG, gpstiles_verify(NULL, &error));
    EXPECT(ARG, gpstiles_get_info(ds, NULL, &error));
    Info info = INIT(Info), copy = info;
    EXPECT(ARG, gpstiles_get_info(NULL, &info, &error));
    CHECK(!memcmp(&info, &copy, sizeof info));
    bad_filter(NULL, NULL, ARG);
    bad_tile(NULL, NULL, 0, 0, 0, ARG);
    EXPECT(ARG, gpstiles_count(ds, NULL, NULL, &error));
    bad_hist(ds, NULL, NULL, 2, ARG);
    EXPECT(ARG, gpstiles_time_histogram(ds, NULL, two_edges, 2, NULL, &error));
    bad_shares(ds, NULL, NULL, 1, ARG);
    int64_t t = 123;
    uint64_t n = 123;
    EXPECT(ARG, gpstiles_time_quantiles(ds, NULL, &median, 1, NULL, &n, &error));
    EXPECT(ARG, gpstiles_time_quantiles(ds, NULL, &median, 1, &t, NULL, &error));
    CHECK(n == 123 && t == 123);
    uint64_t *cells = allocate(CELLS, sizeof *cells);
    memset(cells, 0xff, CELLS * sizeof *cells);
    EXPECT(ARG, gpstiles_tile_counts(ds, 0, 0, 0, NULL, cells, NULL, &error));
    EXPECT(ARG, gpstiles_tile_counts(ds, 0, 0, 0, NULL, NULL, &n, &error));
    CHECK(n == 123 && unchanged(cells, CELLS));
    free(cells);
    EXPECT(ARG, gpstiles_scan_open(ds, NULL, NULL, &n, &error));
    CHECK(n == 123);
    Scan *s = MARK;
    EXPECT(ARG, gpstiles_scan_fork(NULL, &s, &error));
    CHECK(!s);
    s = start_scan(ds, NULL, 1);
    gpstiles_scan_close(another(s));
    EXPECT(ARG, gpstiles_scan_fork(s, NULL, &error));
    EXPECT(ARG, gpstiles_scan_next(s, NULL, &error));
    Batch b = INIT(Batch);
    b.capacity = 1;
    EXPECT(ARG, gpstiles_scan_next(NULL, &b, &error));
    gpstiles_scan_close(s);
}

static void optional_errors(void)
{
    context = "err=NULL";
    gpstiles_cache *cache = NULL;
    Dataset *ds = NULL;
    Info info = INIT(Info);
    CHECK(gpstiles_cache_create(MIB, &cache, NULL) == 0);
    gpstiles_cache_release(cache);
    CHECK(gpstiles_open("tiny.gpt2", NULL, &ds, NULL) == 0);
    CHECK(gpstiles_verify(ds, NULL) == 0 && gpstiles_get_info(ds, &info, NULL) == 0);
    uint64_t n, *cells = allocate(CELLS, sizeof *cells);
    int64_t t;
    CHECK(gpstiles_count(ds, NULL, &n, NULL) == 0 && n == 100);
    CHECK(gpstiles_time_histogram(ds, NULL, two_edges, 2, &n, NULL) == 0);
    CHECK(gpstiles_time_quantiles(ds, NULL, &median, 1, &t, &n, NULL) == 0 && n == 100);
    CHECK(gpstiles_tile_counts(ds, 0, 0, 0, NULL, cells, &n, NULL) == 0 && n == 100);
    free(cells);
    Scan *s = NULL, *f = NULL;
    CHECK(gpstiles_scan_open(ds, NULL, &s, NULL, NULL) == 0);
    CHECK(gpstiles_scan_fork(s, &f, NULL) == 0);
    Batch b = INIT(Batch);
    CHECK(gpstiles_scan_next(s, &b, NULL) == ARG);
    b.capacity = 1;
    CHECK(gpstiles_scan_next(s, &b, NULL) == 0 && b.rows == 1);
    gpstiles_scan_close(f);
    gpstiles_scan_close(s);
    gpstiles_close(ds);
    CHECK(gpstiles_cache_create(0, &cache, NULL) == ARG && !cache);
    CHECK(gpstiles_open(NULL, NULL, &ds, NULL) == ARG && !ds);
    CHECK(gpstiles_verify(NULL, NULL) == ARG);
    CHECK(gpstiles_get_info(NULL, &info, NULL) == ARG);
    CHECK(gpstiles_count(NULL, NULL, &n, NULL) == ARG);
    CHECK(gpstiles_time_histogram(NULL, NULL, two_edges, 2, &n, NULL) == ARG);
    CHECK(gpstiles_time_quantiles(NULL, NULL, &median, 1, &t, &n, NULL) == ARG);
    CHECK(gpstiles_tile_counts(NULL, 0, 0, 0, NULL, NULL, NULL, NULL) == ARG);
    CHECK(gpstiles_scan_open(NULL, NULL, &s, &n, NULL) == ARG && !s);
    CHECK(gpstiles_scan_fork(NULL, &f, NULL) == ARG && !f);
}

static void wrong_batch(Scan *s, Batch *b, int code)
{
    b->rows = 77;
    b->first_row = 88;
    EXPECT(code, gpstiles_scan_next(s, b, &error));
    CHECK(b->rows == 77 && b->first_row == 88);
}

static void no_time(const char *name, Data d)
{
    context = name;
    Dataset *ds = open_file(name, NULL);
    Where w = window(0, 1);
    bad_filter(ds, &w, NO_TIME);
    bad_tile(ds, &w, 0, 0, 0, NO_TIME);
    bad_hist(ds, NULL, two_edges, 2, NO_TIME);
    bad_shares(ds, NULL, &median, 1, NO_TIME);
    Scan *s = start_scan(ds, NULL, d.n);
    int64_t t;
    Batch b = INIT(Batch);
    b.time = &t;
    b.capacity = 1;
    wrong_batch(s, &b, NO_TIME);
    Data r = select_rows(d, NULL);
    Result result;
    begin_result(&result, r);
    CHECK(drain(s, &result, 17) == DONE);
    free(finish_result(&result, r, NULL, true));
    free(r.p);
    gpstiles_scan_close(s);
    gpstiles_close(ds);
}

#define EXTENDED(T)                                                                                                              \
    struct {                                                                                                                     \
        T base;                                                                                                                  \
        unsigned char extra[16];                                                                                                 \
    }

static void struct_sizes(Dataset *ds, Data d)
{
    context = "struct_size";
    Scan *s = start_scan(ds, NULL, d.n);
    for (unsigned i = 0; i < sizeof(Info) + 16; i++) {
        trial = i;
        EXTENDED(Options) o = {0};
        EXTENDED(Where) w = {0};
        EXTENDED(Info) info = {0};
        EXTENDED(Batch) b = {0};
        o.base.struct_size = w.base.struct_size = info.base.struct_size = b.base.struct_size = i;
        b.base.capacity = 1;
        bool extended = i >= sizeof(Info);
        if (extended) {
            unsigned tail = i - (unsigned)sizeof(Info);
            o.base.struct_size = sizeof(Options) + tail + 1;
            w.base.struct_size = sizeof(Where) + tail + 1;
            info.base.struct_size = sizeof(Info) + tail + 1;
            b.base.struct_size = sizeof(Batch) + tail + 1;
            gpstiles_close(open_file("tiny.gpt2", &o.base));
            count_rows(ds, &w.base, d.n);
            OK(gpstiles_get_info(ds, &info.base, &error));
            CHECK(info.base.points == d.n);
            CHECK(info.base.struct_size == sizeof(Info)); /* what it knows, not what was asked for */
            info.base = INIT(Info);
            info.base.struct_size = sizeof(Info) + tail + 1;
            o.extra[tail] = w.extra[tail] = info.extra[tail] = b.extra[tail] = 1;
        }
        int code = extended ? UNSUP : ARG;
        if (i == offsetof(Info, fingerprint)) { /* the one shorter struct that is allowed */
            Info whole = INIT(Info);
            OK(gpstiles_get_info(ds, &whole, &error));
            memset(info.base.fingerprint, 7, sizeof info.base.fingerprint);
            OK(gpstiles_get_info(ds, &info.base, &error));
            CHECK(info.base.struct_size == i && info.base.fingerprint[0] == 7 && info.base.fingerprint[39] == 7);
            info.base.struct_size = sizeof(Info);
            CHECK(!memcmp(&info.base, &whole, i));
            info.base.struct_size = i - 1;
        }
        if (extended || i < sizeof(Options))
            bad_open("tiny.gpt2", &o.base, code);
        if (extended || i < sizeof(Where)) {
            bad_filter(ds, &w.base, code);
            bad_tile(ds, &w.base, 0, 0, 0, code);
        }
        unsigned char saved[sizeof info];
        memcpy(saved, &info, sizeof info);
        EXPECT(code, gpstiles_get_info(ds, &info.base, &error));
        CHECK(!memcmp(saved, &info, sizeof info));
        if (extended || i < sizeof(Batch))
            wrong_batch(s, &b.base, code);
    }
    Options opts = INIT(Options);
    opts.reserved = 1;
    bad_open("tiny.gpt2", &opts, UNSUP);
    Where w = INIT(Where);
    for (unsigned bit = 3; bit < 32; bit++) {
        trial = bit;
        w.use = (UINT32_C(1) << bit) | TIME;
        bad_filter(ds, &w, UNSUP);
        bad_tile(ds, &w, 0, 0, 0, UNSUP);
    }
    EXTENDED(Batch) b = {0};
    b.base = INIT(Batch);
    wrong_batch(s, &b.base, ARG);
    b.base.capacity = 1;
    b.base.reserved = 1;
    wrong_batch(s, &b.base, UNSUP);
    b.base.reserved = 0;
    b.base.struct_size = sizeof b;
    OK(gpstiles_scan_next(s, &b.base, &error));
    CHECK(b.base.rows == 1);
    Result result;
    begin_result(&result, d);
    CHECK(drain(s, &result, 29) == DONE);
    CHECK(result.n + 1 == d.n);
    free(finish_result(&result, d, NULL, false));
    gpstiles_scan_close(s);
}

static void opening_errors(void)
{
    context = "file types";
    const char *version = gpstiles_version();
    CHECK(version && *version && gpstiles_abi_version() == GPSTILES_ABI_VERSION);
    CHECK(GPSTILES_OK == 0 && GPSTILES_DONE == 1);
    bad_open("no-such-directory/missing.gpt2", NULL, GPSTILES_ERR_IO);
    CHECK(error.system_error == ENOENT);
    bad_open("older.gpt", NULL, UNSUP);
    bad_open("tiny.pts", NULL, CORRUPT);
    bad_open("tiny.raw", NULL, CORRUPT);
    bad_open("tiny.txt", NULL, CORRUPT);
    bad_open("empty.raw", NULL, CORRUPT);
}

static void capacities(Data tiny)
{
    context = "capacity";
    Dataset *ds = open_file("tiny.gpt2", NULL);
    Data r = select_rows(tiny, NULL);
    Point *ref = scan_rows(ds, NULL, r, 4096, NULL);
    for (uint32_t cap = 1; cap <= 2049; cap++) {
        trial = cap;
        free(scan_rows(ds, NULL, r, cap, ref));
    }
    // Even the maximum capacity needs no storage if every column is omitted.
    Batch b = INIT(Batch);
    b.capacity = UINT32_MAX;
    Scan *s = start_scan(ds, NULL, r.n);
    size_t n = 0;
    int rc;
    while ((rc = gpstiles_scan_next(s, &b, &error)) == 0) {
        if (!CHECK(b.rows && b.rows <= r.n - n))
            break;
        n += b.rows;
    }
    CHECK(rc == DONE && n == r.n && b.rows == 0);
    gpstiles_scan_close(s);
    free(ref);
    free(r.p);
    gpstiles_close(ds);
}

// A step alone does not specify an origin. Accept any consistent grid on
// which each input is rounded downward by strictly less than one step.
static void unanchored_time(void)
{
    context = "unanchored.gpt2";
    Data d = read_data("rounded", 60, 0);
    d.bytes = file_size(context);
    Dataset *ds = open_file(context, NULL);
    OK(gpstiles_verify(ds, &error));
    Info info = INIT(Info);
    if (OK(gpstiles_get_info(ds, &info, &error)) && CHECK(info.time_min <= -119 && info.time_min > -179)) {
        round_times(d, info.time_min);
        metadata(ds, d, false);
        questions(ds, d, NULL);
        time_windows(ds, d);
    }
    gpstiles_close(ds);
    free(d.p);
}

// Exercise the same range on a stream longer than every capacity. The
// library can return a short batch even with a large buffer.
static void capacity_prefixes(Dataset *ds, const Point *ref, size_t n)
{
    context = "capacity prefix";
    Columns c = columns(2049);
    for (uint32_t cap = 1; cap <= 2049; cap++) {
        trial = cap;
        Scan *s = start_scan(ds, NULL, n);
        Batch b = INIT(Batch);
        b.capacity = cap;
        b.x = c.x;
        b.y = c.y;
        b.time = c.t;
        b.row = c.row;
        size_t offset = 0;
        while (offset < cap) {
            if (!OK(gpstiles_scan_next(s, &b, &error)) || !CHECK(b.rows && b.rows <= cap && offset + b.rows <= n))
                break;
            bool same = true;
            for (unsigned i = 0; i < b.rows; i++) {
                same = same && c.row[i] == offset; // the whole file, through one handle
                Point p = ref[offset++];
                same = same && p.x == c.x[i] && p.y == c.y[i] && p.t == c.t[i];
            }
            CHECK(same);
        }
        gpstiles_scan_close(s);
    }
    free_columns(c);
}

// Compare each requested column with a complete, independently checked stream.
static void changing_columns(Dataset *ds, Data r, const Point *ref)
{
    context = "columns";
    Scan *s = start_scan(ds, NULL, r.n);
    size_t offset = 0;
    for (unsigned mask = 0;; mask = (mask + 1) % 64) {
        trial = mask;
        Batch b = INIT(Batch);
        b.capacity = 1 + mask * 3;
        Columns c = columns(b.capacity);
        if (mask & 1)
            b.x = c.x;
        if (mask & 2)
            b.y = c.y;
        if (mask & 4)
            b.lon = c.lon;
        if (mask & 8)
            b.lat = c.lat;
        if (mask & 16)
            b.time = c.t;
        if (mask & 32)
            b.row = c.row;
        int rc = gpstiles_scan_next(s, &b, &error);
        if (rc == DONE) {
            CHECK(!b.rows);
            free_columns(c);
            break;
        }
        if (!CHECK(!rc && b.rows && b.rows <= b.capacity && offset + b.rows <= r.n)) {
            free_columns(c);
            break;
        }
        bool match = true;
        for (unsigned j = 0; j < b.rows; j++) {
            Point p = ref[offset + j];
            match = match && (!b.x || b.x[j] == p.x) && (!b.y || b.y[j] == p.y) && (!b.lon || b.lon[j] == longitude(p.x)) &&
                    (!b.lat || fabs(b.lat[j] - latitude(p.y)) < 1e-11) && (!b.time || b.time[j] == p.t) && (!b.row || b.row[j] == offset + j);
        }
        CHECK(match && b.first_row == offset);
        offset += b.rows;
        free_columns(c);
    }
    CHECK(offset == r.n);
    gpstiles_scan_close(s);
}

static void late_fork(Dataset *ds, Data r, const Point *ref)
{
    context = "late fork";
    Scan *a = start_scan(ds, NULL, r.n);
    gpstiles_scan_close(another(a));
    Result out;
    begin_result(&out, r);
    Columns c = columns(3);
    CHECK(receive(a, &out, 3, c, 0) == 0);
    Scan *b = another(a);
    CHECK(drain(b, &out, 57) == DONE);
    gpstiles_scan_close(b);
    CHECK(drain(a, &out, 2048) == DONE);
    Scan *late = another(a);
    CHECK(receive(late, &out, 3, c, 0) == DONE);
    gpstiles_scan_close(a);
    gpstiles_scan_close(late);
    free(finish_result(&out, r, ref, true));
    free_columns(c);
}

static void cancellation(Dataset *ds, Data d)
{
    context = "cancel";
    Scan *unused = start_scan(ds, NULL, d.n);
    gpstiles_scan_cancel(unused);
    Batch b0 = INIT(Batch);
    b0.capacity = 1;
    wrong_batch(unused, &b0, CANCEL);
    Scan *after = NULL;
    int rc = gpstiles_scan_fork(unused, &after, &error);
    if (rc == 0) {
        wrong_batch(after, &b0, CANCEL);
        gpstiles_scan_close(after);
    } else
        CHECK(rc == CANCEL && error.code == rc && !after);
    gpstiles_scan_close(unused);
    for (int early = 0; early <= 1; early++) {
        Scan *a = start_scan(ds, NULL, d.n), *b = another(a), *c = another(b);
        Columns cols = columns(1);
        Result out;
        begin_result(&out, d);
        CHECK(receive(a, &out, 1, cols, 0) == 0);
        if (early)
            gpstiles_scan_close(a);
        else {
            gpstiles_scan_cancel(b);
            gpstiles_scan_cancel(b);
            receive(a, &out, 1, cols, CANCEL);
            gpstiles_scan_close(a);
        }
        receive(b, &out, 1, cols, CANCEL);
        receive(c, &out, 1, cols, CANCEL);
        receive(c, &out, 1, cols, CANCEL);
        gpstiles_scan_close(b);
        gpstiles_scan_close(c);
        free(finish_result(&out, d, NULL, false));
        free_columns(cols);
        count_rows(ds, NULL, d.n);
    }
}

typedef struct {
    Scan *s;
    atomic_bool started, cancelled;
} Race;

static void *cancel_worker(void *arg)
{
    Race *race = arg;
    while (!atomic_load(&race->started))
        sched_yield();
    gpstiles_scan_cancel(race->s);
    atomic_store(&race->cancelled, true);
    return NULL;
}

static void concurrent_cancel(Dataset *ds)
{
    context = "concurrent cancel";
    Race race = {.s = start_scan(ds, NULL, 1), .started = false, .cancelled = false};
    Scan *other = another(race.s);
    pthread_t thread;
    if (pthread_create(&thread, NULL, cancel_worker, &race))
        exit(2);
    Batch b = INIT(Batch);
    b.capacity = 1;
    atomic_store(&race.started, true);
    // A call already in progress may win the race. Once cancel returns
    // even the other handle must observe the same terminal error.
    while (!atomic_load(&race.cancelled)) {
        int rc = gpstiles_scan_next(race.s, &b, &error);
        if (rc == CANCEL || rc == DONE)
            break;
        if (!CHECK(rc == 0 && b.rows == 1))
            break;
    }
    CHECK(!pthread_join(thread, NULL));
    wrong_batch(other, &b, CANCEL);
    wrong_batch(race.s, &b, CANCEL);
    gpstiles_scan_close(other);
    gpstiles_scan_close(race.s);
}

static unsigned descriptor_count(void)
{
    unsigned count = 0;
    for (int fd = 0; fd < 1024; fd++)
        if (fcntl(fd, F_GETFD) >= 0)
            count++;
    return count;
}

static void borrowed_inputs(Data d)
{
    context = "borrowed inputs";
    unsigned before = descriptor_count();
    char path[] = "world.gpt2";
    Options opts = INIT(Options);
    Dataset *ds = open_file(path, &opts);
    double v[] = {-90, -45, 90, -45, 90, 45, -90, 45};
    Where w = polygon(v, 4);
    Data r = select_rows(d, &w);
    Scan *s = start_scan(ds, &w, r.n);
    memset(path, 0, sizeof path);
    memset(&opts, 0, sizeof opts);
    memset(v, 0, sizeof v);
    memset(&w, 0, sizeof w);
    gpstiles_close(ds);
    Scan *f = another(s);
    gpstiles_scan_close(s);
    Result out;
    begin_result(&out, r);
    CHECK(drain(f, &out, 4096) == DONE);
    gpstiles_scan_close(f);
    free(finish_result(&out, r, NULL, true));
    free(r.p);
    CHECK(descriptor_count() == before);
}

typedef struct {
    Dataset *ds;
    Data data;
    Scan *root;
    Result *out;
    uint32_t cap;
    atomic_bool *go;
} Worker;

static void *shared_queries(void *arg)
{
    Worker *job = arg;
    context = "shared queries";
    trial = job->cap;
    while (!atomic_load(job->go))
        sched_yield();
    Scan *s = another(job->root);
    CHECK(drain(s, job->out, job->cap) == DONE);
    for (int i = 0; i < 3; i++) {
        count_rows(job->ds, NULL, job->data.n);
        histogram(job->ds, NULL, job->data, two_edges, 2);
        quantiles(job->ds, NULL, job->data, &median, 1);
        tile(job->ds, NULL, job->data, 0, 0, 0);
        OK(gpstiles_verify(job->ds, &error));
    }
    gpstiles_scan_close(s);
    return NULL;
}

static void shared_cache(Data world, Data series)
{
    context = "shared cache";
    gpstiles_cache *cache = NULL;
    OK(gpstiles_cache_create(MIB, &cache, &error));
    Options opts = INIT(Options);
    opts.cache = cache;
    Dataset *ds[12];
    for (size_t i = 0; i < LEN(ds); i++)
        ds[i] = open_file(i % 2 ? "series.gpsm" : "world.gpt2", &opts);
    gpstiles_cache_release(cache);
    Data r = select_rows(world, NULL);
    Point *ref = scan_rows(ds[0], NULL, r, 8192, NULL);
    if (ref) {
        capacity_prefixes(ds[0], ref, r.n);
        changing_columns(ds[0], r, ref);
    }
    late_fork(ds[0], r, ref);
    cancellation(ds[0], world);
    concurrent_cancel(ds[0]);
    Scan *root = start_scan(ds[0], NULL, r.n);
    Result out;
    begin_result(&out, r);
    atomic_bool go = false;
    pthread_t threads[12];
    Worker jobs[12];
    for (unsigned i = 0; i < LEN(jobs); i++) {
        unsigned k = i < 6 ? 0 : i;
        jobs[i] = (Worker){ds[k], k % 2 ? series : world, root, &out, 1 + 13 * i, &go};
        if (pthread_create(&threads[i], NULL, shared_queries, &jobs[i]))
            exit(2);
    }
    atomic_store(&go, true);
    CHECK(drain(root, &out, 11) == DONE);
    for (size_t i = 0; i < LEN(jobs); i++)
        CHECK(!pthread_join(threads[i], NULL));
    gpstiles_scan_close(root);
    free(finish_result(&out, r, ref, true));
    free(ref);
    free(r.p);
    for (size_t i = 0; i < LEN(ds); i++)
        gpstiles_close(ds[i]);
}

static void *small_stack(void *arg)
{
    Data d = *(Data *)arg;
    context = "128 KiB";
    Dataset *ds = open_file("series.gpsm", NULL);
    OK(gpstiles_verify(ds, &error));
    metadata(ds, d, true);
    double v[] = {-90, -45, 90, -45, 90, 45, -90, 45};
    Where w = polygon(v, 4);
    questions(ds, d, &w);
    questions(ds, d, NULL);
    question_limits(ds, d);
    gpstiles_close(ds);
    return NULL;
}

static void stack_limit(Data d)
{
    pthread_attr_t attr;
    pthread_t thread;
    if (pthread_attr_init(&attr) || pthread_attr_setstacksize(&attr, SMALL_STACK) ||
        pthread_create(&thread, &attr, small_stack, &d))
        exit(2);
    pthread_attr_destroy(&attr);
    CHECK(!pthread_join(thread, NULL));
}

static unsigned char *read_bytes(const char *name, size_t *size)
{
    *size = (size_t)file_size(name);
    unsigned char *bytes = allocate(*size, 1);
    FILE *f = fopen(name, "rb");
    if (!f || fread(bytes, 1, *size, f) != *size || fclose(f)) {
        perror(name);
        exit(2);
    }
    return bytes;
}

static void publish(const char *name, const unsigned char *bytes, size_t size)
{
    char path[] = "new-XXXXXX";
    int fd = mkstemp(path);
    FILE *f = fd < 0 ? NULL : fdopen(fd, "wb");
    if (!f || fwrite(bytes, 1, size, f) != size || fclose(f) || rename(path, name)) {
        perror(name);
        exit(2);
    }
}

static void replace_file(const char *dest, const char *source)
{
    size_t len;
    unsigned char *bytes = read_bytes(source, &len);
    publish(dest, bytes, len);
    free(bytes);
}

static void temporary(char *name)
{
    int fd = mkstemp(name);
    if (fd < 0 || close(fd)) {
        perror(name);
        exit(2);
    }
}

static void snapshots(const char *before, Data a, const char *after, Data b, bool manifest)
{
    context = before;
    char name[] = "snapshot-XXXXXX";
    temporary(name);
    replace_file(name, before);
    Options opts = INIT(Options);
    OK(gpstiles_cache_create(MIB, &opts.cache, &error));
    Dataset *old = open_file(name, &opts);
    Info initial = metadata(old, a, manifest);
    Scan *s = start_scan(old, NULL, a.n);
    replace_file(name, after);
    Dataset *fresh = open_file(name, &opts);
    gpstiles_cache_release(opts.cache);
    Info current = metadata(fresh, b, manifest);
    Info stable = metadata(old, a, manifest);
    CHECK(stable.generation == initial.generation);
    CHECK(!memcmp(stable.fingerprint, initial.fingerprint, 32));
    CHECK(memcmp(current.fingerprint, initial.fingerprint, 32) != 0);
    if (manifest)
        CHECK(current.generation > initial.generation);
    CHECK(!unlink(name));
    OK(gpstiles_verify(fresh, &error));
    OK(gpstiles_verify(old, &error));
    questions(fresh, b, NULL);
    questions(old, a, NULL);
    gpstiles_close(old);
    gpstiles_close(fresh);
    Result out;
    Data r = select_rows(a, NULL);
    begin_result(&out, r);
    CHECK(drain(s, &out, 11) == DONE);
    gpstiles_scan_close(s);
    free(finish_result(&out, r, NULL, true));
    free(r.p);
}

static void rollup_generation(Data seven, Data rolled)
{
    context = "rollup generation";
    Dataset *a = open_file("seven.gpsm", NULL), *b = open_file("rolled.gpsm", NULL);
    Info before = metadata(a, seven, true), after = metadata(b, rolled, true);
    CHECK(after.generation > before.generation);
    gpstiles_close(a);
    gpstiles_close(b);
}

static void damaged_answers(Dataset *ds, Data d, const Where *w)
{
    Data r = select_rows(d, w);
    count_rows(ds, w, r.n);
    histogram(ds, w, r, two_edges, 2);
    quantiles(ds, w, r, &median, 1);
    if (!w || w->use == TIME)
        tile(ds, w, r, 0, 0, 0);
    Scan *s = start_scan(ds, w, r.n);
    if (s) {
        Scan *f = another(s);
        Result out;
        begin_result(&out, r);
        int rc = drain(s, &out, 31);
        if (rc == CORRUPT) {
            Columns c = columns(1);
            receive(s, &out, 1, c, CORRUPT);
            receive(f, &out, 1, c, CORRUPT);
            free_columns(c);
        } else {
            CHECK(rc == DONE);
            rc = drain(f, &out, 31);
        }
        free(finish_result(&out, r, NULL, rc == DONE));
        gpstiles_scan_close(f);
        gpstiles_scan_close(s);
    }
    free(r.p);
}

static void corruption(const char *file, Data d, size_t samples)
{
    context = file;
    char name[] = "damaged-XXXXXX";
    temporary(name);
    size_t len;
    unsigned char *bytes = read_bytes(file, &len);
    for (size_t n = 0; n < len; n = n ? 2 * n : 1) {
        trial = n;
        publish(name, bytes, n);
        bad_open(name, NULL, CORRUPT);
    }
    publish(name, bytes, len - 1);
    bad_open(name, NULL, CORRUPT);
    for (size_t i = 0; i < samples; i++) {
        trial = i * (len - 1) / (samples - 1);
        unsigned char bit = (unsigned char)(1u << (i % 8));
        bytes[trial] ^= bit;
        publish(name, bytes, len);
        bytes[trial] ^= bit;
        Dataset *ds = MARK;
        memset(&error, 0, sizeof error);
        int rc = gpstiles_open(name, NULL, &ds, &error);
        if (rc) {
            status(rc, rc == UNSUP ? UNSUP : CORRUPT, __LINE__, "open after bit flip");
            CHECK(ds == NULL);
            continue;
        }
        if (!CHECK(ds && ds != MARK))
            continue;
        damaged = true;
        metadata(ds, d, strstr(file, ".gpsm") != NULL);
        Where w = box(-90, -45, 90, 45), t = window(42, 60);
        damaged_answers(ds, d, NULL);
        damaged_answers(ds, d, &w);
        damaged_answers(ds, d, &t);
        damaged = false;
        EXPECT(CORRUPT, gpstiles_verify(ds, &error));
        gpstiles_close(ds);
    }
    free(bytes);
    CHECK(!unlink(name));
}

// Fork before starting our threads. Never use the parent's dataset in the child.
static int limited_child(size_t n)
{
    struct rlimit limit;
    for (int fd = 3; fd < 256; fd++) // what the program was started with, and the parent's
        close(fd);
    if (getrlimit(RLIMIT_NOFILE, &limit))
        return 10;
    limit.rlim_cur = 8;
    if (setrlimit(RLIMIT_NOFILE, &limit))
        return 11;
    struct sigaction original[5], current;
    int signals[] = {SIGINT, SIGTERM, SIGPIPE, SIGHUP, SIGALRM};
    for (unsigned i = 0; i < LEN(signals); i++)
        if (sigaction(signals[i], NULL, &original[i]))
            return 12;
    for (int i = 0; i < 32; i++) {
        Dataset *ds = NULL;
        int rc = gpstiles_open("series.gpsm", NULL, &ds, &error);
        if (!rc) {
            uint64_t count;
            if (gpstiles_count(ds, NULL, &count, &error) || count != n)
                return 13;
            gpstiles_close(ds);
        } else if (rc != GPSTILES_ERR_IO || error.code != rc || error.system_error != EMFILE || ds)
            return 14;
        if (gpstiles_open("tiny.gpt2", NULL, &ds, &error) || gpstiles_verify(ds, &error))
            return 15;
        gpstiles_close(ds);
    }
    for (unsigned i = 0; i < LEN(signals); i++)
        if (sigaction(signals[i], NULL, &current) || original[i].sa_handler != current.sa_handler)
            return 16;
    return 0;
}

static void guest(size_t n)
{
    context = "limited child";
    Dataset *parent = open_file("tiny.gpt2", NULL);
    char log[] = "output-XXXXXX";
    int fd = mkstemp(log);
    if (fd < 0)
        exit(2);
    fflush(NULL);
    pid_t child = fork();
    if (!child) {
        if (dup2(fd, 1) < 0 || dup2(fd, 2) < 0)
            _exit(20);
        close(fd);
        int rc = limited_child(n);
        fflush(NULL);
        _exit(rc ? rc : 71);
    }
    int result = 0;
    if (child < 0 || waitpid(child, &result, 0) != child)
        exit(2);
    trial = (size_t)result;
    CHECK(WIFEXITED(result) && WEXITSTATUS(result) == 71);
    CHECK(file_size(log) == 0);
    close(fd);
    CHECK(!unlink(log));
    count_rows(parent, NULL, 100);
    gpstiles_close(parent);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: contract FOLDER\n");
        return 2;
    }
    if (chdir(argv[1])) {
        perror(argv[1]);
        return 2;
    }
    Data tiny = read_data("tiny", 1, 0), world = read_data("world", 1, 0);
    Data plain = read_data("plain", 0, 0), empty = read_data("empty", 0, 0);
    Data rounded = read_data("rounded", 60, 0), series = read_data(NULL, 1, 8);
    round_times(rounded, -119);
    Data exact = read_data("rounded", 1, 0); /* the same points, whose seconds the file knows: as if it had steps of a second */
    exact.bytes = file_size("exact.gpt2");
    Data seven = read_data(NULL, 1, 7), first = read_data(NULL, 1, 1);
    Data rolled = seven; /* the rollup of those seven stays when the eighth comes */
    rolled.bytes += file_size("rollup.gpt2");
    series.bytes += file_size("rollup.gpt2");
    fixture("tiny.gpt2", tiny, true);
    fixture("world.gpt2", world, true);
    fixture("plain.gpt2", plain, true);
    fixture("empty.gpt2", empty, true);
    fixture("rounded.gpt2", rounded, true);
    fixture("exact.gpt2", exact, true);
    unanchored_time();
    fixture("first.gpsm", first, false);
    fixture("seven.gpsm", seven, false);
    fixture("rolled.gpsm", rolled, false);
    fixture("series.gpsm", series, true);
    guest(series.n);
    snapshots("tiny.gpt2", tiny, "world.gpt2", world, false);
    snapshots("first.gpsm", first, "seven.gpsm", seven, true);
    snapshots("rolled.gpsm", rolled, "series.gpsm", series, true);
    rollup_generation(seven, rolled);
    corruption("tiny.gpt2", tiny, 151);
    corruption("exact.gpt2", exact, 151);
    corruption("world.gpt2", world, 29);
    corruption("series.gpsm", series, 51);
    capacities(tiny);
    borrowed_inputs(world);
    shared_cache(world, series);
    stack_limit(series);
    opening_errors();
    cache_limits();
    optional_errors();
    Dataset *ds = open_file("tiny.gpt2", NULL);
    null_arguments(ds);
    invalid_questions(ds);
    struct_sizes(ds, tiny);
    known_dataset(tiny);
    gpstiles_close(ds);
    no_time("plain.gpt2", plain);
    no_time("empty.gpt2", empty);
    free(first.p);
    free(seven.p);
    free(series.p);
    free(exact.p);
    free(rounded.p);
    free(empty.p);
    free(plain.p);
    free(world.p);
    free(tiny.p);
    printf("library contract  %u passed  %u failed\n", atomic_load(&passed), atomic_load(&failed));
    return failed ? 1 : 0;
}
