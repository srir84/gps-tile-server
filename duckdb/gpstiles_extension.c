/* DuckDB's stable C interface to libgpstiles. All SQL functions share immutable
 * snapshots. A table function that runs holds one, a scalar call one at a time. */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif
#define DUCKDB_EXTENSION_API_VERSION_MAJOR 1
#define DUCKDB_EXTENSION_API_VERSION_MINOR 2
#define DUCKDB_EXTENSION_API_VERSION_PATCH 0
#include <duckdb_extension.h>
#include <gpstiles.h>

#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

DUCKDB_EXTENSION_GLOBAL

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

/* The files that are open, the one used last first. The mutex is for this list and
 * its counters only: files are opened, asked and closed without it, so that a slow
 * disk holds up nobody else. */
struct snapshot {
    struct snapshot *next;
    gpstiles_dataset *ds;
    gpstiles_info meta; /* without the fingerprint, which takes time */
    uint64_t number;    /* its own: no other snapshot has ever had it */
    size_t users;
    bool old;           /* the path leads to another file now */
    char path[];
};

static struct snapshot *files;
static gpstiles_cache *cache;
static size_t databases;

static bool ends_with(const char *path, const char *end)
{
    size_t n = strlen(path), m = strlen(end);
    return n >= m && !strcasecmp(path + n - m, end);
}

static void discard(struct snapshot *s)
{
    while (s) {
        struct snapshot *next = s->next;
        gpstiles_close(s->ds);
        free(s);
        s = next;
    }
}

/* Files that nobody asks stay open for the next question: IDLE of them, counting each
 * file of a .gpsm, and in any case the one used last. Takes the others out of the list. */
#define IDLE 32
static struct snapshot *trim(size_t keep)
{
    struct snapshot *gone = NULL, **link = &files;
    size_t idle = 0;
    while (*link) {
        struct snapshot *s = *link;
        /* A .gpsm: itself, its segments and maybe a rollup. */
        size_t open = s->meta.generation ? s->meta.segments + 2 : 1;
        bool stays = s->users || (!s->old && keep && (!idle || idle + open <= keep));
        if (stays) {
            idle += s->users ? 0 : open;
            link = &s->next;
        } else {
            *link = s->next;
            s->next = gone;
            gone = s;
        }
    }
    if (!databases && !files) {
        gpstiles_cache_release(cache);
        cache = NULL;
    }
    return gone;
}

static void release(struct snapshot *s)
{
    if (s) {
        pthread_mutex_lock(&lock);
        s->users--;
        struct snapshot *gone = trim(databases ? IDLE : 0);
        pthread_mutex_unlock(&lock);
        discard(gone);
    }
}

static void unload(void *data)
{
    (void)data;
    pthread_mutex_lock(&lock);
    databases--;
    struct snapshot *gone = trim(databases ? IDLE : 0);
    pthread_mutex_unlock(&lock);
    discard(gone);
}

/* The newest snapshot of a path. It moves to the front. With the mutex held. */
static struct snapshot *newest(const char *path)
{
    for (struct snapshot **link = &files; *link; link = &(*link)->next) {
        struct snapshot *s = *link;
        if (!s->old && !strcmp(path, s->path)) {
            *link = s->next;
            s->next = files;
            files = s;
            return s;
        }
    }
    return NULL;
}

/* A snapshot of the file that the path leads to now. Whether that is the one we have
 * open, only the library can say: it knows the file, not just the path. A look at
 * the path before and after opening can't: it may lead elsewhere in between. */
static const char *acquire(const char *path, struct snapshot **out, gpstiles_error *err)
{
    static uint64_t numbers;
    for (int tries = 0;; tries++) {
        gpstiles_options opts = {.struct_size = sizeof opts};
        pthread_mutex_lock(&lock);
        struct snapshot *have = newest(path);
        uint64_t compared = have ? have->number : 0;
        if (have)
            have->users++;
        int rc = cache ? 0 : gpstiles_cache_create(256u << 20, &cache, err);
        opts.cache = cache;
        pthread_mutex_unlock(&lock);
        opts.known = have ? have->ds : NULL;
        gpstiles_dataset *ds = NULL;
        if (rc == 0)
            rc = gpstiles_open(path, &opts, &ds, err);
        if (rc == GPSTILES_ERR_IO && (err->system_error == EMFILE || err->system_error == ENFILE)) {
            /* Too many open files: close those that are open for nobody. */
            pthread_mutex_lock(&lock);
            struct snapshot *gone = trim(0);
            pthread_mutex_unlock(&lock);
            discard(gone);
            rc = gpstiles_open(path, &opts, &ds, err);
        }
        if (ds && ds == opts.known) {
            gpstiles_close(ds); /* have holds it */
            *out = have;
            return NULL;
        }
        release(have);
        if (rc < 0)
            return err->message;
        struct snapshot *s = malloc(sizeof *s + strlen(path) + 1);
        if (!s) {
            gpstiles_close(ds);
            return "out of memory";
        }
        *s = (struct snapshot){.ds = ds, .users = 1, .meta = {.struct_size = offsetof(gpstiles_info, fingerprint)}};
        strcpy(s->path, path);
        if (gpstiles_get_info(ds, &s->meta, err) < 0) {
            discard(s);
            return err->message;
        }
        pthread_mutex_lock(&lock);
        struct snapshot *other = newest(path), *gone = NULL;
        bool faster = other && other->number != compared && tries < 3;
        if (!faster) {
            if (other)
                other->old = true;
            s->number = ++numbers;
            s->next = files;
            files = s;
            gone = trim(IDLE);
        }
        pthread_mutex_unlock(&lock);
        discard(gone);
        if (!faster) {
            *out = s;
            return NULL;
        }
        discard(s); /* another thread has opened the file meanwhile: share that */
    }
}

/* Conversions shared by bind values and scalar vectors. */
#define SECOND INT64_C(1000000)
#define MAX_RING 65
#define MAX_EDGES 4097

static const char *micros(int64_t *values, idx_t n)
{
    for (idx_t i = 0; i < n; i++) {
        if (values[i] > INT64_MAX / SECOND || values[i] < INT64_MIN / SECOND)
            return "time exceeds the TIMESTAMP range";
        values[i] *= SECOND;
    }
    return NULL;
}

/* Times come as ANY type, to table functions and to scalar ones, and are read as what
 * they are. A conversion by DuckDB would take a TIMESTAMP WITH TIME ZONE for the
 * session's local time, cut nanoseconds off, ignore the zone of a text or not,
 * depending on its version, and make 1970 of a value that is no time. */
#define TIME_ERROR "t0 and t1 must be timestamps or dates, such as TIMESTAMP '2023-11-14 22:13:20'"
#define EDGE_ERROR "histogram edges must be a list of timestamps or dates"

/* How many ticks of a type are a second. 0: its values aren't times. */
static int64_t ticks(duckdb_type type)
{
    switch (type) {
    case DUCKDB_TYPE_DATE: /* days */
    case DUCKDB_TYPE_TIMESTAMP_S:
        return 1;
    case DUCKDB_TYPE_TIMESTAMP_MS:
        return 1000;
    case DUCKDB_TYPE_TIMESTAMP:
    case DUCKDB_TYPE_TIMESTAMP_TZ:
        return SECOND;
    case DUCKDB_TYPE_TIMESTAMP_NS:
        return 1000 * SECOND;
    default:
        return 0;
    }
}

/* A time in whole seconds, as the points have it: a lower bound rounds up, an upper
 * one down. DuckDB's infinities are the greatest number of a type and its negative:
 * the smallest number is a finite time. */
static int64_t seconds(duckdb_type type, int64_t t, bool lower)
{
    int64_t end = type == DUCKDB_TYPE_DATE ? INT32_MAX : INT64_MAX, per_second = ticks(type);
    if (t == end || t == -end)
        return t < 0 ? INT64_MIN : INT64_MAX;
    if (type == DUCKDB_TYPE_DATE)
        return t * 86400;
    /* C divides towards zero. A lower bound needs ceil, an upper floor. */
    return t / per_second + (lower ? t % per_second > 0 : -(t % per_second < 0));
}

static void window(gpstiles_where *w, int64_t t0, int64_t t1)
{
    w->use |= GPSTILES_WHERE_TIME;
    w->t0 = t0;
    w->t1 = t1;
}

static void box(gpstiles_where *w, const double *v)
{
    w->use |= GPSTILES_WHERE_BBOX;
    w->west = v[0];
    w->south = v[1];
    w->east = v[2];
    w->north = v[3];
}

static void polygon(gpstiles_where *w, const double *xy, idx_t n)
{
    w->use |= GPSTILES_WHERE_POLYGON;
    w->corners = xy;
    w->corner_count = (uint32_t)n;
}

static uint64_t word(const unsigned char *p, unsigned n, bool little)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < n; i++)
        v = (v << 8) | p[little ? n - i - 1 : i];
    return v;
}

static const char *wkb(gpstiles_where *w, double *xy, const unsigned char *p, idx_t size)
{
    if (size < 5 || p[0] > 1)
        return "invalid WKB header or byte order";
    bool little = p[0] == 1;
    uint64_t type = word(p + 1, 4, little);
    if (type != 3 && type != 0x20000003)
        return "WKB must be a 2D Polygon (no MultiPolygon or Z/M)";
    bool srid = type != 3;
    unsigned pos = srid ? 9 : 5;
    if (size < pos + 4)
        return "truncated WKB polygon";
    if (srid && word(p + 5, 4, little) != 4326)
        return "EWKB polygon requires SRID 4326";
    uint64_t rings = word(p + pos, 4, little);
    if (rings != 1)
        return rings ? "WKB polygon needs exactly one ring (no holes)" : "the polygon is empty";
    if (size < pos + 8)
        return "truncated WKB polygon";
    uint64_t n = word(p + pos + 4, 4, little);
    if (n < 4 || n > MAX_RING || size != pos + 8 + n * 16)
        return "invalid WKB polygon length or point count (4 to 65)";
    for (idx_t i = 0; i < 2 * n; i++) {
        uint64_t bits = word(p + pos + 8 + i * 8, 8, little);
        memcpy(&xy[i], &bits, sizeof bits);
    }
    if (xy[0] != xy[2 * n - 2] || xy[1] != xy[2 * n - 1])
        return "WKB polygon ring must be closed";
    polygon(w, xy, n);
    return NULL;
}

static bool missing(duckdb_vector v, idx_t i)
{
    uint64_t *mask = duckdb_vector_get_validity(v);
    return mask && !duckdb_validity_row_is_valid(mask, i);
}

static void set_null(duckdb_vector v, idx_t i)
{
    duckdb_vector_ensure_validity_writable(v);
    duckdb_validity_set_row_invalid(duckdb_vector_get_validity(v), i);
}

#define DATA(v, type) ((type *)duckdb_vector_get_data(v))
#define COLUMN(chunk, i) duckdb_data_chunk_get_vector(chunk, i)
#define BOX_ERROR "bbox must contain four numbers"
#define RING_ERROR "polygon needs 3 to 64 corners plus optional closing corner"
#define PAIR_ERROR "each polygon corner must be a pair of numbers"
#define NULL_COORD "coordinates cannot be NULL"

enum operation { COUNT, QUANTILE, QUANTILES, HISTOGRAM };
enum place { NONE, BOX, RING, WKB };
struct signature {
    enum operation op;
    enum place place;
    bool window;
};

/* Scalar functions. DuckDB flattens the input chunk for C callbacks.
 * The offsets into LIST children need not start at zero or be in order. */
static const char *vector_place(gpstiles_where *w, double *xy, enum place p, duckdb_vector v, idx_t i)
{
    if (p == WKB) {
        duckdb_string_t *blob = &DATA(v, duckdb_string_t)[i];
        return wkb(w, xy, (const unsigned char *)duckdb_string_t_data(blob), duckdb_string_t_length(*blob));
    }
    duckdb_list_entry list = DATA(v, duckdb_list_entry)[i];
    duckdb_vector child = duckdb_list_vector_get_child(v);
    if (p == BOX) {
        if (list.length != 4)
            return BOX_ERROR;
        for (idx_t j = 0; j < 4; j++)
            if (missing(child, list.offset + j))
                return NULL_COORD;
        box(w, DATA(child, double) + list.offset);
        return NULL;
    }
    if (list.length < 3 || list.length > MAX_RING)
        return RING_ERROR;
    duckdb_vector coords = duckdb_list_vector_get_child(child);
    for (idx_t j = 0; j < list.length; j++) {
        idx_t at = list.offset + j;
        if (missing(child, at))
            return PAIR_ERROR;
        duckdb_list_entry pair = DATA(child, duckdb_list_entry)[at];
        if (pair.length != 2)
            return PAIR_ERROR;
        if (missing(coords, pair.offset) || missing(coords, pair.offset + 1))
            return NULL_COORD;
        memcpy(xy + 2 * j, DATA(coords, double) + pair.offset, 2 * sizeof(double));
    }
    polygon(w, xy, list.length);
    return NULL;
}

/* Reserve may move the child. Take its address only after resizing. */
static void *append_list(duckdb_vector out, idx_t i, idx_t n)
{
    idx_t offset = duckdb_list_vector_get_size(out);
    if (duckdb_list_vector_reserve(out, offset + n) != DuckDBSuccess ||
        duckdb_list_vector_set_size(out, offset + n) != DuckDBSuccess)
        return NULL;
    DATA(out, duckdb_list_entry)[i] = (duckdb_list_entry){offset, n};
    return DATA(duckdb_list_vector_get_child(out), uint64_t) + offset;
}

static const char *quantiles(gpstiles_dataset *ds, gpstiles_where *w, duckdb_vector arg, bool list,
                             duckdb_vector out, idx_t i, gpstiles_error *err)
{
    duckdb_list_entry q = {i, 1};
    if (list) {
        q = DATA(arg, duckdb_list_entry)[i];
        if (!q.length || q.length > 256)
            return "quantile requires 1 to 256 shares";
        arg = duckdb_list_vector_get_child(arg);
        for (idx_t j = 0; j < q.length; j++) {
            if (missing(arg, q.offset + j))
                return "quantile shares cannot contain NULL";
        }
    }
    int64_t times[256];
    uint64_t count;
    if (gpstiles_time_quantiles(ds, w, DATA(arg, double) + q.offset, (uint32_t)q.length, times, &count, err) < 0)
        return err->message;
    if (!count) {
        set_null(out, i);
        return NULL;
    }
    const char *error = micros(times, q.length);
    if (error)
        return error;
    int64_t *dest = list ? append_list(out, i, q.length) : DATA(out, int64_t) + i;
    if (!dest)
        return "cannot allocate quantile result";
    memcpy(dest, times, q.length * sizeof *times);
    return NULL;
}

/* The type of a vector's values, or of the elements if they are lists. */
static duckdb_type type_of(duckdb_vector v)
{
    duckdb_logical_type type = duckdb_vector_get_column_type(v);
    if (duckdb_get_type_id(type) == DUCKDB_TYPE_LIST) {
        duckdb_logical_type child = duckdb_list_type_child_type(type);
        duckdb_destroy_logical_type(&type);
        type = child;
    }
    duckdb_type id = duckdb_get_type_id(type);
    duckdb_destroy_logical_type(&type);
    return id;
}

static int64_t tick(duckdb_vector v, duckdb_type type, idx_t i)
{
    return type == DUCKDB_TYPE_DATE ? DATA(v, int32_t)[i] : DATA(v, int64_t)[i];
}

static const char *histogram(gpstiles_dataset *ds, gpstiles_where *w, duckdb_vector arg, duckdb_type type,
                             duckdb_vector out, idx_t i, gpstiles_error *err)
{
    duckdb_list_entry list = DATA(arg, duckdb_list_entry)[i];
    if (list.length < 2 || list.length > MAX_EDGES)
        return "a histogram has 2 to 4,097 edges";
    if (!ticks(type))
        return EDGE_ERROR;
    duckdb_vector child = duckdb_list_vector_get_child(arg);
    int64_t edges[MAX_EDGES];
    uint32_t n = 0;
    for (idx_t j = 0; j < list.length; j++) {
        idx_t at = list.offset + j;
        if (missing(child, at))
            return "histogram edges cannot contain NULL";
        if (j && tick(child, type, at) <= tick(child, type, at - 1))
            return "histogram edges must be strictly increasing";
        /* Both edges of a half-open bin round up. Consecutive edges can
         * collapse onto one second. Reinsert the empty bins below. */
        int64_t t = seconds(type, tick(child, type, at), true);
        if (!n || edges[n - 1] != t)
            edges[n++] = t;
    }
    bool collapsed = n < list.length;
    if (n == 1) {
        /* Even a wholly empty range must validate the polygon and time index.
         * Only finite timestamps can collapse, so one more second fits. */
        edges[1] = edges[0] + 1;
        n = 2;
    }
    uint64_t *dest = append_list(out, i, list.length - 1);
    if (!dest)
        return "cannot allocate histogram result";
    if (gpstiles_time_histogram(ds, w, edges, n, dest, err) < 0)
        return err->message;
    if (collapsed) {
        uint32_t bins = n - 1;
        for (idx_t j = list.length - 1; j; j--) {
            idx_t at = list.offset + j;
            bool empty = seconds(type, tick(child, type, at), true) == seconds(type, tick(child, type, at - 1), true);
            dest[j - 1] = empty ? 0 : dest[--bins];
        }
    }
    return NULL;
}

static const char *answer(const struct signature *s, gpstiles_dataset *ds, const duckdb_vector *args, const duckdb_type *types,
                          idx_t argc, duckdb_vector out, idx_t i, gpstiles_error *err)
{
    gpstiles_where w = {.struct_size = sizeof w};
    double xy[2 * MAX_RING];
    if (s->place != NONE) {
        const char *error = vector_place(&w, xy, s->place, args[1], i);
        if (error)
            return error;
        args++;
        types++;
        argc--;
    }
    if (s->window) {
        idx_t a = argc - 2, b = argc - 1;
        if (!ticks(types[a]) || !ticks(types[b]))
            return TIME_ERROR;
        window(&w, seconds(types[a], tick(args[a], types[a], i), true), seconds(types[b], tick(args[b], types[b], i), false));
    }
    if (s->op == COUNT) {
        if (gpstiles_count(ds, &w, DATA(out, uint64_t) + i, err) < 0)
            return err->message;
        return NULL;
    }
    if (s->op == HISTOGRAM)
        return histogram(ds, &w, args[1], types[1], out, i, err);
    return quantiles(ds, &w, args[1], s->op == QUANTILES, out, i, err);
}

static void scalar(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector out)
{
    const struct signature *s = duckdb_scalar_function_get_extra_info(info);
    idx_t argc = duckdb_data_chunk_get_column_count(input);
    duckdb_vector args[5];
    duckdb_type types[5];
    for (idx_t j = 0; j < argc; j++) {
        args[j] = COLUMN(input, j);
        types[j] = type_of(args[j]);
    }
    gpstiles_error err;
    const char *error = NULL;
    struct snapshot *file = NULL;
    size_t length = 0;
    idx_t rows = duckdb_data_chunk_get_size(input);
    for (idx_t i = 0; i < rows; i++) {
        /* An unknown place, time or share has an unknown answer. For all points, the place is left out. */
        bool unknown = false;
        for (idx_t j = 0; j < argc; j++)
            unknown |= missing(args[j], i);
        if (unknown) {
            set_null(out, i);
            continue;
        }
        duckdb_string_t *str = &DATA(args[0], duckdb_string_t)[i];
        const char *path = duckdb_string_t_data(str);
        size_t len = duckdb_string_t_length(*str);
        if (!file || length != len || memcmp(file->path, path, len)) {
            if (memchr(path, 0, len)) {
                error = "path contains a NUL byte";
                break;
            }
            char *name = strndup(path, len);
            if (!name) {
                error = "out of memory";
                break;
            }
            release(file);
            file = NULL;
            error = acquire(name, &file, &err);
            free(name);
            if (error)
                break;
            length = len;
        }
        error = answer(s, file->ds, args, types, argc, out, i, &err);
        if (error) {
            if (error == err.message && err.code == GPSTILES_ERR_LIMIT && s->place != BOX)
                error = "the polygon needs more work than allowed: gpstiles_scan() takes a higher effort";
            break;
        }
    }
    release(file);
    if (error)
        duckdb_scalar_function_set_error(info, error);
}

/* Columns of values. A number is a DECIMAL, or without decimals a BIGINT; a name is one of an ENUM. */
#define MOST_VALUES 8
struct columns {
    uint32_t n;
    gpstiles_column of[MOST_VALUES];
    char *names; /* of all columns of names, each with a zero behind it */
    size_t size;
};

static const char *read_columns(gpstiles_dataset *ds, struct columns *all, gpstiles_error *err)
{
    size_t room = 0;
    for (all->n = 0; all->n < MOST_VALUES; all->n++) {
        gpstiles_column *c = &all->of[all->n];
        *c = (gpstiles_column){.struct_size = sizeof *c};
        int rc = gpstiles_get_column(ds, all->n, c, err);
        if (rc == GPSTILES_ERR_ARGUMENT)
            break; /* there are no more */
        if (rc < 0)
            return err->message;
        for (uint32_t k = 1; c->kind == GPSTILES_NAMES && k <= c->names; k++) {
            const char *name;
            uint32_t size;
            if (gpstiles_get_name(ds, all->n, k, &name, &size, err) < 0)
                return err->message;
            if (room - all->size <= size) {
                char *more = realloc(all->names, room = 2 * room + size + 1);
                if (!more)
                    return "out of memory";
                all->names = more;
            }
            memcpy(all->names + all->size, name, size);
            all->names[all->size + size] = 0;
            all->size += size + 1;
        }
    }
    return NULL;
}

/* The digits of a DECIMAL: 18 fit into 64 bits. */
static uint8_t digits(const gpstiles_column *c)
{
    const int64_t end = INT64_C(1000000000000000000);
    return c->lowest > -end && c->highest < end ? 18 : 19;
}

/* DuckDB's type for a column's values, or for sums of them. NULL: no memory. */
static duckdb_logical_type column_type(const struct columns *all, uint32_t column, bool sums)
{
    const gpstiles_column *c = &all->of[column];
    if (c->kind == GPSTILES_NUMBERS)
        return c->decimals ? duckdb_create_decimal_type(sums ? 38 : digits(c), (uint8_t)c->decimals) : duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    const char **names = malloc((c->names + 1) * sizeof *names), *at = all->names;
    if (!names)
        return NULL;
    for (uint32_t i = 0; i < column; i++)
        for (uint32_t k = 0; all->of[i].kind == GPSTILES_NAMES && k < all->of[i].names; k++)
            at += strlen(at) + 1;
    for (uint32_t k = 0; k < c->names; k++, at += strlen(at) + 1)
        names[k] = at;
    duckdb_logical_type type = duckdb_create_enum_type(names, c->names);
    free(names);
    return type;
}

/* Do they have the same types in DuckDB? Then a statement prepared for one can be answered from the other. */
static bool same_columns(const struct columns *a, const struct columns *b)
{
    bool same = a->n == b->n && a->size == b->size && (!a->size || !memcmp(a->names, b->names, a->size));
    for (uint32_t i = 0; same && i < a->n; i++) {
        const gpstiles_column *c = &a->of[i], *d = &b->of[i];
        same = c->kind == d->kind && c->names == d->names && c->decimals == d->decimals && digits(c) == digits(d) && !strcmp(c->name, d->name);
    }
    return same;
}

/* A column of a result while it is written. */
struct output {
    duckdb_vector vector;
    void *data;
    duckdb_type stored;
};

static struct output output(duckdb_data_chunk chunk, idx_t column)
{
    duckdb_vector v = COLUMN(chunk, column);
    duckdb_logical_type type = duckdb_vector_get_column_type(v);
    duckdb_type stored = duckdb_get_type_id(type);
    if (stored == DUCKDB_TYPE_DECIMAL)
        stored = duckdb_decimal_internal_type(type);
    else if (stored == DUCKDB_TYPE_ENUM)
        stored = duckdb_enum_internal_type(type);
    duckdb_destroy_logical_type(&type);
    return (struct output){v, duckdb_vector_get_data(v), stored};
}

static void put(const struct output *out, idx_t i, int64_t v)
{
    switch (out->stored) {
    case DUCKDB_TYPE_UTINYINT:
        ((uint8_t *)out->data)[i] = (uint8_t)v;
        break;
    case DUCKDB_TYPE_USMALLINT:
        ((uint16_t *)out->data)[i] = (uint16_t)v;
        break;
    case DUCKDB_TYPE_UINTEGER:
        ((uint32_t *)out->data)[i] = (uint32_t)v;
        break;
    case DUCKDB_TYPE_HUGEINT:
        ((duckdb_hugeint *)out->data)[i] = (duckdb_hugeint){.lower = (uint64_t)v, .upper = v < 0 ? -1 : 0};
        break;
    default:
        ((int64_t *)out->data)[i] = v;
    }
}

/* values[i] = 0: none. k > 0: the k-th name, or the k-th number from the lowest on. */
static void put_values(const struct output *out, const gpstiles_column *c, const uint32_t *values, idx_t n)
{
    uint64_t *known = NULL;
    for (idx_t i = 0; i < n; i++) {
        put(out, i, values[i] ? c->lowest + values[i] - 1 : 0);
        if (values[i])
            continue;
        if (!known) {
            duckdb_vector_ensure_validity_writable(out->vector);
            known = duckdb_vector_get_validity(out->vector);
        }
        duckdb_validity_set_row_invalid(known, i);
    }
}

/* The double that is nearest to sum / (n * 10^decimals). */
static double average(int64_t sum, uint64_t n, uint32_t decimals)
{
    __extension__ typedef unsigned __int128 wide;
    const uint64_t exact = UINT64_C(1) << 53, size = sum < 0 ? 0 - (uint64_t)sum : (uint64_t)sum;
    if (!size)
        return 0;
    wide by = n;
    for (uint32_t i = 0; i < decimals; i++)
        by *= 10;
    if (size <= exact && by <= exact)
        return (double)sum / (double)(uint64_t)by; /* of two numbers that are exact: rounded once */
    uint64_t q = (uint64_t)(size / by);
    wide rest = size % by;
    int shift = 0;
    for (; !(q >> 63); shift++) {
        rest <<= 1;
        q = q << 1 | (rest >= by);
        rest -= rest >= by ? by : 0;
    }
    /* Of 64 bits a double has room for 53. A half goes to the even one, more than a half up. */
    const uint64_t half = 1024, below = q & (2 * half - 1);
    q >>= 11;
    q += below > half || (below == half && (rest || q & 1));
    double v = (double)q;
    for (; shift < 11; shift++)
        v *= 2;
    for (; shift > 11; shift--)
        v /= 2;
    return sum < 0 ? -v : v;
}

/* What a table function found in one version of a file. */
struct answers {
    struct snapshot *file; /* held while it is asked, and while a statement runs */
    uint64_t number;       /* of that snapshot */
    gpstiles_info meta;
    struct columns columns;
    uint64_t rows;
    uint64_t *cells; /* of a tile, */
    int64_t *adds;   /* and what the values in each of them add up to, or how many different names they are */
    gpstiles_measure measure;
    char tracks[40]; /* for gpstiles_info(): the column that they go by, or nothing */
};

/* A table function's question, and what it found when the statement was bound. This
 * is immutable: before DuckDB 2.0, a prepared statement runs again without another
 * bind. table_init() then looks for the file anew, and nothing here keeps an old
 * one open. */
enum table_kind { SCAN, INFO, TILE, MEASURE };
struct binding {
    enum table_kind kind;
    char *path;
    char *filter, *of, *by; /* or NULL */
    uint64_t every;
    bool tracks; /* the rows of a scan come name by name, and with `every` only the first ones */
    gpstiles_where where;
    double xy[2 * MAX_RING];
    uint32_t zxy[3];
    bool nothing; /* a place or a time is NULL: no point is known to be there */
    struct answers bound;
};

static void forget(struct answers *a)
{
    release(a->file);
    free(a->columns.names);
    free(a->cells);
    free(a->adds);
    free(a->measure.sums);
}

static void unbind(void *data)
{
    struct binding *b = data;
    forget(&b->bound);
    duckdb_free(b->path);
    duckdb_free(b->filter);
    duckdb_free(b->of);
    duckdb_free(b->by);
    free(b);
}

/* The column of the points' values that this names. The library has answered for it, so it is there. */
static uint32_t column_of(const struct columns *all, const char *name)
{
    uint32_t i = 0;
    while (i + 1 < all->n && strcmp(all->of[i].name, name))
        i++;
    return i;
}

/* Is `of` a column of names? Then it is told how many different ones there are. */
static bool of_names(const struct binding *b, const struct answers *a)
{
    return b->of && a->columns.of[column_of(&a->columns, b->of)].kind == GPSTILES_NAMES;
}

/* Every group is a row, but a name only if points have it. The points without a name are the last row, as sums[names]. */
static const char *measure(const struct binding *b, struct answers *a, gpstiles_error *err)
{
    uint32_t groups = 65536, names = b->by ? a->columns.of[column_of(&a->columns, b->by)].names : 0;
    if (names >= groups)
        groups = names + 1;
    gpstiles_measure *m = &a->measure;
    *m = (gpstiles_measure){.struct_size = sizeof *m, .capacity = groups, .of = b->of, .by = b->by, .every = b->every,
                            .sums = malloc(((size_t)groups + 1) * sizeof *m->sums)};
    if (!m->sums)
        return "out of memory";
    if (gpstiles_measure_points(a->file->ds, &b->where, m, err) < 0)
        return err->message;
    a->rows = m->groups;
    if (b->by) {
        m->sums[m->groups] = m->sums[0];
        memmove(m->sums, m->sums + 1, m->groups * sizeof *m->sums);
        a->rows = 0;
        for (uint32_t i = 0; i < m->groups; i++)
            a->rows += m->sums[i].points != 0;
    }
    gpstiles_sums *fit = realloc(m->sums, m->groups * sizeof *m->sums);
    m->sums = fit ? fit : m->sums;
    return b->every ? micros(&m->begin, 1) : NULL;
}

/* Asks a->file. */
static const char *ask(const struct binding *b, struct answers *a, gpstiles_error *err)
{
    a->number = a->file->number;
    a->meta = a->file->meta;
    struct binding none;
    if (b->nothing && a->meta.has_time) { /* without what is NULL it could be about all points, and too much work */
        none = *b;
        window(&none.where, 1, 0);
        b = &none;
    }
    const char *error = b->kind == INFO ? NULL : read_columns(a->file->ds, &a->columns, err);
    if (error)
        return error;
    if (b->kind == TILE) {
        a->cells = malloc(65536 * sizeof *a->cells);
        a->adds = b->of ? malloc(65536 * sizeof *a->adds) : NULL;
        if (!a->cells || (b->of && !a->adds))
            return "out of memory";
        uint64_t total;
        const uint32_t *t = b->zxy;
        if ((b->of ? gpstiles_tile_sums(a->file->ds, t[0], t[1], t[2], &b->where, b->of, a->cells, a->adds, &total, err)
                   : gpstiles_tile_counts(a->file->ds, t[0], t[1], t[2], &b->where, a->cells, &total, err)) < 0)
            return err->message;
        for (size_t i = 0; i < 65536; i++)
            a->rows += a->cells[i] != 0;
    } else if (b->kind == INFO) {
        a->meta = (gpstiles_info){.struct_size = sizeof a->meta}; /* with the fingerprint */
        if (gpstiles_get_info(a->file->ds, &a->meta, err) < 0)
            return err->message;
        a->rows = 1;
        gpstiles_column by = {.struct_size = sizeof by};
        if (a->meta.tracks && gpstiles_get_column(a->file->ds, a->meta.tracks - 1, &by, err) < 0)
            return err->message;
        memcpy(a->tracks, by.name, sizeof a->tracks);
        error = micros(&a->meta.time_min, 1);
        return error ? error : micros(&a->meta.time_max, 1);
    } else if (b->kind == MEASURE) {
        error = measure(b, a, err);
        if (error)
            return error;
    } else if (b->tracks) {
        gpstiles_scan *scan; /* tells what is wrong, and about how many rows there are */
        if (gpstiles_scan_tracks(a->file->ds, &b->where, b->every, &scan, &a->rows, err) < 0)
            return err->message;
        gpstiles_scan_close(scan);
    } else if (gpstiles_count(a->file->ds, &b->where, &a->rows, err) < 0) {
        return err->message;
    }
    if (b->nothing)
        a->rows = 0;
    return NULL;
}

static const char *find(const struct binding *b, struct answers *a, gpstiles_error *err)
{
    const char *error = ask(b, a, err);
    if (error == err->message && b->filter && !strncmp(err->message, "where", 5)) {
        /* What the library calls `where` is a word of SQL's own. */
        memmove(err->message + 6, err->message + 5, sizeof err->message - 6);
        memcpy(err->message, "filter", 6);
        err->message[sizeof err->message - 1] = 0;
    }
    return error;
}

static const char *numbers(duckdb_value list, double *out, idx_t n)
{
    if (duckdb_is_null_value(list) || duckdb_get_list_size(list) != n)
        return n == 4 ? BOX_ERROR : PAIR_ERROR;
    for (idx_t j = 0; j < n; j++) {
        duckdb_value val = duckdb_get_list_child(list, j);
        bool null = duckdb_is_null_value(val);
        if (!null)
            out[j] = duckdb_get_double(val);
        duckdb_destroy_value(&val);
        if (null)
            return NULL_COORD;
    }
    return NULL;
}

static const char *bind_place(struct binding *b, enum place p, duckdb_value value)
{
    if (duckdb_is_null_value(value)) {
        b->nothing = true;
        return NULL;
    }
    if (b->where.use & (GPSTILES_WHERE_BBOX | GPSTILES_WHERE_POLYGON))
        return "supply just one of bbox, poly or wkb";
    if (p == WKB) {
        duckdb_blob blob = duckdb_get_blob(value);
        const char *error = wkb(&b->where, b->xy, blob.data, blob.size);
        duckdb_free(blob.data);
        return error;
    }
    if (p == BOX) {
        const char *error = numbers(value, b->xy, 4);
        if (!error)
            box(&b->where, b->xy);
        return error;
    }
    idx_t n = duckdb_get_list_size(value);
    if (n < 3 || n > MAX_RING)
        return RING_ERROR;
    for (idx_t i = 0; i < n; i++) {
        duckdb_value pair = duckdb_get_list_child(value, i);
        const char *error = numbers(pair, b->xy + 2 * i, 2);
        duckdb_destroy_value(&pair);
        if (error)
            return error;
    }
    polygon(&b->where, b->xy, n);
    return NULL;
}

static const char *const place_names[] = {NULL, "bbox", "poly", "wkb"};

/* t0 or t1 in whole seconds, if it is given. */
static const char *bind_time(duckdb_bind_info info, const char *name, struct binding *b, bool *given, int64_t *t)
{
    duckdb_value v = duckdb_bind_get_named_parameter(info, name);
    if (!v)
        return NULL;
    if (duckdb_is_null_value(v)) { /* also of a file without times: no point is known to be there */
        b->nothing = true;
        duckdb_destroy_value(&v);
        return NULL;
    }
    duckdb_type type = duckdb_get_type_id(duckdb_get_value_type(v));
    int64_t at = 0;
    switch (type) {
    case DUCKDB_TYPE_DATE:
        at = duckdb_get_date(v).days;
        break;
    case DUCKDB_TYPE_TIMESTAMP_S:
        at = duckdb_get_timestamp_s(v).seconds;
        break;
    case DUCKDB_TYPE_TIMESTAMP_MS:
        at = duckdb_get_timestamp_ms(v).millis;
        break;
    case DUCKDB_TYPE_TIMESTAMP:
        at = duckdb_get_timestamp(v).micros;
        break;
    case DUCKDB_TYPE_TIMESTAMP_TZ:
        at = duckdb_get_timestamp_tz(v).micros;
        break;
    case DUCKDB_TYPE_TIMESTAMP_NS:
        at = duckdb_get_timestamp_ns(v).nanos;
        break;
    default:
        break;
    }
    duckdb_destroy_value(&v);
    if (!ticks(type))
        return TIME_ERROR;
    *given = true;
    *t = seconds(type, at, name[1] == '0');
    return NULL;
}

static const char *bind_where(duckdb_bind_info info, struct binding *b)
{
    b->where.struct_size = sizeof b->where;
    int64_t t0 = INT64_MIN, t1 = INT64_MAX;
    bool given = false;
    const char *error = bind_time(info, "t0", b, &given, &t0);
    if (!error)
        error = bind_time(info, "t1", b, &given, &t1);
    if (error)
        return error;
    if (given)
        window(&b->where, t0, t1);
    duckdb_value filter = duckdb_bind_get_named_parameter(info, "filter");
    if (filter) {
        if (duckdb_is_null_value(filter)) {
            b->nothing = true;
        } else {
            b->filter = duckdb_get_varchar(filter);
            b->where.use |= GPSTILES_WHERE_VALUES;
            b->where.values = b->filter;
        }
        duckdb_destroy_value(&filter);
    }
    duckdb_value effort = duckdb_bind_get_named_parameter(info, "effort");
    if (effort) {
        int32_t n = duckdb_is_null_value(effort) ? -1 : duckdb_get_int32(effort);
        duckdb_destroy_value(&effort);
        if (n < 0 || n > 1000)
            return "effort must be an integer from 0 to 1000";
        b->where.effort = (uint32_t)n;
    }
    for (enum place p = BOX; p <= WKB && b->kind != TILE; p++) {
        duckdb_value v = duckdb_bind_get_named_parameter(info, place_names[p]);
        if (v) {
            error = bind_place(b, p, v);
            duckdb_destroy_value(&v);
            if (error)
                return error;
        }
    }
    return NULL;
}

/* The length of a group's time in seconds: an INTERVAL without months, or a whole number. */
static const char *bind_every(duckdb_bind_info info, struct binding *b)
{
    duckdb_value v = duckdb_bind_get_named_parameter(info, "every");
    if (!v)
        return NULL;
    int64_t t = 0;
    if (!duckdb_is_null_value(v)) {
        duckdb_type type = duckdb_get_type_id(duckdb_get_value_type(v));
        if (type == DUCKDB_TYPE_INTERVAL) {
            duckdb_interval i = duckdb_get_interval(v);
            t = i.months || i.micros % SECOND ? 0 : INT64_C(86400) * i.days + i.micros / SECOND;
        } else if (type >= DUCKDB_TYPE_TINYINT && type <= DUCKDB_TYPE_UINTEGER) {
            t = duckdb_get_int64(v);
        }
    }
    duckdb_destroy_value(&v);
    b->every = t > 0 ? (uint64_t)t : 0;
    return t > 0 ? NULL : "every must be whole seconds, more than none and not in months: INTERVAL 1 HOUR, or the integer 3600";
}

/* The rows of a scan as tracks. */
static const char *bind_tracks(duckdb_bind_info info, struct binding *b)
{
    duckdb_value v = duckdb_bind_get_named_parameter(info, "by_track");
    if (v) {
        b->tracks = !duckdb_is_null_value(v) && duckdb_get_bool(v);
        duckdb_destroy_value(&v);
    }
    const char *error = bind_every(info, b);
    return error || b->tracks || !b->every ? error : "every needs by_track := true";
}

/* The names of columns, in a function that adds up. */
static const char *bind_columns(duckdb_bind_info info, struct binding *b)
{
    char **names[] = {&b->of, &b->by};
    for (int i = 0; i < (b->kind == MEASURE ? 2 : 1); i++) {
        duckdb_value v = duckdb_bind_get_named_parameter(info, i ? "by" : "of");
        if (!v)
            continue;
        if (!duckdb_is_null_value(v))
            *names[i] = duckdb_get_varchar(v);
        duckdb_destroy_value(&v);
        if (!*names[i])
            return "of and by must not be NULL: leave them out";
    }
    return b->kind == MEASURE ? bind_every(info, b) : NULL;
}

static const char *bind_question(duckdb_bind_info info, struct binding *b, gpstiles_error *err)
{
    /* The interface gives a text without its length: unlike a scalar, this can't see that something follows a NUL byte. */
    duckdb_value v = duckdb_bind_get_parameter(info, 0);
    b->path = duckdb_is_null_value(v) ? NULL : duckdb_get_varchar(v);
    duckdb_destroy_value(&v);
    const char *error = b->path ? acquire(b->path, &b->bound.file, err) : "path must not be NULL";
    if (!error && b->kind != INFO)
        error = bind_where(info, b);
    if (!error && (b->kind == TILE || b->kind == MEASURE))
        error = bind_columns(info, b);
    if (!error && b->kind == SCAN)
        error = bind_tracks(info, b);
    for (idx_t j = 0; j < 3 && b->kind == TILE && !error; j++) {
        v = duckdb_bind_get_parameter(info, j + 1);
        int64_t n = duckdb_is_null_value(v) ? -1 : duckdb_get_int64(v);
        duckdb_destroy_value(&v);
        if (n < 0 || n > UINT32_MAX)
            error = "tile z, x and y must be nonnegative 32-bit integers";
        b->zxy[j] = (uint32_t)n;
    }
    if (!error)
        error = find(b, &b->bound, err);
    release(b->bound.file); /* it stays open for the next question, but not longer than others */
    b->bound.file = NULL;
    return error;
}

struct field {
    const char *name;
    duckdb_type type;
};
/* For count(*) DuckDB asks for the first column. That is the row's number: it is known without reading the point. */
#define TIME_FIELD 3
static const struct field scan_fields[] = {
    {"row", DUCKDB_TYPE_UBIGINT}, {"lon", DUCKDB_TYPE_DOUBLE}, {"lat", DUCKDB_TYPE_DOUBLE},
    {"time", DUCKDB_TYPE_TIMESTAMP}, {"x", DUCKDB_TYPE_UINTEGER}, {"y", DUCKDB_TYPE_UINTEGER}, {NULL, 0}
};
static const struct field info_fields[] = {
    {"points", DUCKDB_TYPE_UBIGINT}, {"bytes", DUCKDB_TYPE_UBIGINT},
    {"west", DUCKDB_TYPE_DOUBLE}, {"south", DUCKDB_TYPE_DOUBLE},
    {"east", DUCKDB_TYPE_DOUBLE}, {"north", DUCKDB_TYPE_DOUBLE},
    {"time_min", DUCKDB_TYPE_TIMESTAMP}, {"time_max", DUCKDB_TYPE_TIMESTAMP},
    {"time_step", DUCKDB_TYPE_UINTEGER}, {"segments", DUCKDB_TYPE_UINTEGER},
    {"generation", DUCKDB_TYPE_UBIGINT}, {"fingerprint", DUCKDB_TYPE_VARCHAR}, {"tracks", DUCKDB_TYPE_VARCHAR}, {NULL, 0}
};
static const struct field tile_fields[] = {
    {"col", DUCKDB_TYPE_USMALLINT}, {"row", DUCKDB_TYPE_USMALLINT}, {"n", DUCKDB_TYPE_UBIGINT}, {NULL, 0}
};
#define SCAN_FIELDS 6

static bool result_column(duckdb_bind_info info, const char *name, duckdb_logical_type type)
{
    bool ok = type != NULL;
    if (ok)
        duckdb_bind_add_result_column(info, name, type);
    duckdb_destroy_logical_type(&type);
    return ok;
}

/* The columns that depend on the points' values. */
static bool value_columns(duckdb_bind_info info, const struct binding *b)
{
    const struct columns *all = &b->bound.columns;
    bool ok = true;
    if (b->kind == SCAN)
        for (uint32_t i = 0; ok && i < all->n; i++)
            ok = result_column(info, all->of[i].name, column_type(all, i, false));
    if (b->kind == MEASURE) {
        if (b->by)
            ok = result_column(info, "name", column_type(all, column_of(all, b->by), false));
        if (b->every)
            ok = result_column(info, "start", duckdb_create_logical_type(DUCKDB_TYPE_TIMESTAMP));
        ok = ok && result_column(info, "points", duckdb_create_logical_type(DUCKDB_TYPE_UBIGINT));
        if (b->of)
            ok = ok && result_column(info, "with_value", duckdb_create_logical_type(DUCKDB_TYPE_UBIGINT));
    }
    if (of_names(b, &b->bound))
        return ok && result_column(info, "different", duckdb_create_logical_type(DUCKDB_TYPE_UBIGINT));
    if (b->of) {
        uint32_t of = column_of(all, b->of);
        ok = ok && result_column(info, "sum", column_type(all, of, true)) &&
             result_column(info, "avg", duckdb_create_logical_type(DUCKDB_TYPE_DOUBLE));
        if (b->kind == MEASURE)
            ok = ok && result_column(info, "least", column_type(all, of, false)) && result_column(info, "most", column_type(all, of, false));
    }
    return ok;
}

static void table_bind(duckdb_bind_info info)
{
    struct binding *b = calloc(1, sizeof *b);
    if (!b) {
        duckdb_bind_set_error(info, "out of memory");
        return;
    }
    b->kind = *(enum table_kind *)duckdb_bind_get_extra_info(info);
    gpstiles_error err;
    const char *error = bind_question(info, b, &err);
    if (error) {
        duckdb_bind_set_error(info, error);
        unbind(b);
        return;
    }
    static const struct field *const fixed[] = {scan_fields, info_fields, tile_fields, NULL};
    const struct field *fields = fixed[b->kind];
    for (size_t j = 0; fields && fields[j].name; j++) {
        if (b->kind == SCAN && j == TIME_FIELD && !b->bound.meta.has_time)
            continue;
        result_column(info, fields[j].name, duckdb_create_logical_type(fields[j].type));
    }
    if (!value_columns(info, b)) {
        duckdb_bind_set_error(info, "out of memory");
        unbind(b);
        return;
    }
    /* "Exact" to DuckDB is an estimate without an upper limit, and that is what it is for a prepared statement. */
    duckdb_bind_set_cardinality(info, b->bound.rows, true);
    duckdb_bind_set_bind_data(info, b, unbind);
}

struct execution {
    const struct answers *found; /* those of the bind, or `later` if the file has changed since */
    struct answers later;        /* also the snapshot that is open for this statement */
    gpstiles_scan *root;
    idx_t column[SCAN_FIELDS + MOST_VALUES]; /* index in the output chunk plus one, zero if unprojected */
    idx_t at;
};

static void finish(void *data)
{
    struct execution *e = data;
    gpstiles_scan_close(e->root);
    forget(&e->later);
    free(e);
}

static const char *start(duckdb_init_info info, const struct binding *b, struct execution *e, gpstiles_error *err)
{
    const char *error = acquire(b->path, &e->later.file, err);
    if (error)
        return error;
    e->found = &b->bound;
    if (e->later.file->number != b->bound.number) {
        e->found = &e->later;
        error = find(b, &e->later, err);
        if (error)
            return error;
        if ((b->kind == SCAN && e->later.meta.has_time != b->bound.meta.has_time) ||
            ((b->kind == SCAN || b->of || b->by) && !same_columns(&e->later.columns, &b->bound.columns)))
            return "the file has other columns now: prepare the statement again";
    }
    uint64_t rows = e->found->rows;
    if (b->kind != SCAN || !rows)
        return NULL;
    bool timed = e->found->meta.has_time, projected = false;
    const idx_t all = (timed ? SCAN_FIELDS : SCAN_FIELDS - 1) + e->found->columns.n;
    for (idx_t j = 0; j < duckdb_init_get_column_count(info); j++) {
        idx_t col = duckdb_init_get_column_index(info, j);
        if (col >= all)
            continue; /* count(*) may project a virtual column */
        if (!timed && col >= TIME_FIELD)
            col++;
        e->column[col] = j + 1;
        projected = true;
    }
    if (b->tracks) { /* in one thread, so that their order stays. Only the tracks tell how many rows `every` leaves */
        if (gpstiles_scan_tracks(e->later.file->ds, &b->where, b->every, &e->root, NULL, err) < 0)
            return err->message;
    } else if (projected) {
        if (gpstiles_scan_open(e->later.file->ds, &b->where, &e->root, NULL, err) < 0)
            return err->message;
        duckdb_init_set_max_threads(info, 1 + (rows - 1) / 65536);
    }
    return NULL;
}

static void table_init(duckdb_init_info info)
{
    struct execution *e = calloc(1, sizeof *e);
    if (!e) {
        duckdb_init_set_error(info, "out of memory");
        return;
    }
    duckdb_init_set_init_data(info, e, finish);
    duckdb_init_set_max_threads(info, 1);
    gpstiles_error err;
    const char *error = start(info, duckdb_init_get_bind_data(info), e, &err);
    if (error)
        duckdb_init_set_error(info, error);
}

struct worker {
    gpstiles_scan *scan;
    uint32_t *values; /* of the columns that are asked for, one after the other */
};

static void finish_worker(void *data)
{
    struct worker *local = data;
    gpstiles_scan_close(local->scan);
    free(local->values);
    free(local);
}

static void local_init(duckdb_init_info info)
{
    struct worker *local = calloc(1, sizeof *local);
    if (!local)
        duckdb_init_set_error(info, "out of memory");
    else
        duckdb_init_set_init_data(info, local, finish_worker);
}

static void scan_rows(duckdb_function_info info, duckdb_data_chunk out)
{
    struct execution *e = duckdb_function_get_init_data(info);
    idx_t capacity = duckdb_vector_size();
    if (!e->root) {
        idx_t n = e->found->rows - e->at;
        if (n > capacity)
            n = capacity;
        e->at += n;
        duckdb_data_chunk_set_size(out, n);
        return;
    }
    struct worker *local = duckdb_function_get_local_init_data(info);
    gpstiles_error err;
    if (!local->scan && gpstiles_scan_fork(e->root, &local->scan, &err) < 0) {
        duckdb_function_set_error(info, err.message);
        return;
    }
    const struct columns *columns = &e->found->columns;
    const idx_t *asked = e->column + SCAN_FIELDS;
    if (columns->n && !local->values) {
        local->values = malloc(columns->n * capacity * sizeof *local->values);
        if (!local->values) {
            duckdb_function_set_error(info, "out of memory");
            return;
        }
    }
    void *col[SCAN_FIELDS] = {0};
    for (size_t j = 0; j < SCAN_FIELDS; j++)
        if (e->column[j])
            col[j] = duckdb_vector_get_data(COLUMN(out, e->column[j] - 1));
    uint32_t *values[MOST_VALUES] = {0};
    for (uint32_t i = 0; i < columns->n; i++)
        if (asked[i])
            values[i] = local->values + i * capacity;
    gpstiles_batch batch = {.struct_size = sizeof batch, .capacity = (uint32_t)capacity, .values = columns->n ? values : NULL,
                            .row = col[0], .lon = col[1], .lat = col[2], .time = col[TIME_FIELD], .x = col[4], .y = col[5]};
    if (gpstiles_scan_next(local->scan, &batch, &err) < 0) {
        duckdb_function_set_error(info, err.message);
        return;
    }
    if (batch.time) {
        const char *error = micros(batch.time, batch.rows);
        if (error) {
            duckdb_function_set_error(info, error);
            return;
        }
    }
    for (uint32_t i = 0; i < columns->n; i++)
        if (asked[i]) {
            const struct output to = output(out, asked[i] - 1);
            put_values(&to, &columns->of[i], values[i], batch.rows);
        }
    duckdb_data_chunk_set_size(out, batch.rows);
}

/* The sum and the average of n values. Without any, both are NULL, as SQL has it. */
static void put_sums(const struct output *sums, const struct output *averages, idx_t i, int64_t sum, uint64_t n, uint32_t decimals)
{
    if (n) {
        put(sums, i, sum);
        ((double *)averages->data)[i] = average(sum, n, decimals);
    } else {
        set_null(sums->vector, i);
        set_null(averages->vector, i);
    }
}

static void measure_rows(duckdb_function_info info, duckdb_data_chunk chunk)
{
    struct execution *e = duckdb_function_get_init_data(info);
    const struct binding *b = duckdb_function_get_bind_data(info);
    const gpstiles_measure *m = &e->found->measure;
    const struct columns *all = &e->found->columns;
    const uint32_t decimals = b->of ? all->of[column_of(all, b->of)].decimals : 0;
    const bool names = of_names(b, e->found);
    struct output out[7]; /* name or start; points, with_value, then sum, avg, least, most, or different */
    const idx_t capacity = duckdb_vector_size(), grouped = b->by || b->every ? 0 : 1;
    for (idx_t j = grouped; j < (names ? 4 : b->of ? 7 : 2); j++)
        out[j] = output(chunk, j - grouped);
    idx_t n = 0;
    for (; e->found->rows && e->at < m->groups && n < capacity; e->at++) {
        const gpstiles_sums *s = &m->sums[e->at];
        if (b->by && !s->points)
            continue;
        if (b->by && e->at == m->groups - 1)
            set_null(out[0].vector, n);
        else if (!grouped)
            put(&out[0], n, b->by ? (int64_t)e->at : (int64_t)((uint64_t)m->begin + e->at * b->every * (uint64_t)SECOND)); /* that far can the last span be from the first one */
        put(&out[1], n, (int64_t)s->points);
        if (b->of)
            put(&out[2], n, (int64_t)s->with_value);
        if (names) {
            put(&out[3], n, s->sum);
        } else if (b->of) {
            put_sums(&out[3], &out[4], n, s->sum, s->with_value, decimals);
            if (s->with_value) {
                put(&out[5], n, s->least);
                put(&out[6], n, s->most);
            } else {
                set_null(out[5].vector, n);
                set_null(out[6].vector, n);
            }
        }
        n++;
    }
    duckdb_data_chunk_set_size(chunk, n);
}

static void tile_rows(duckdb_function_info info, duckdb_data_chunk chunk)
{
    struct execution *e = duckdb_function_get_init_data(info);
    const struct binding *b = duckdb_function_get_bind_data(info);
    const uint64_t *cells = e->found->cells;
    const struct columns *all = &e->found->columns;
    const uint32_t decimals = b->of ? all->of[column_of(all, b->of)].decimals : 0;
    const bool names = of_names(b, e->found);
    struct output out[5]; /* col, row, n; sum, avg, or different */
    for (idx_t j = 0; j < (names ? 4 : b->of ? 5 : 3); j++)
        out[j] = output(chunk, j);
    idx_t n = 0, capacity = duckdb_vector_size();
    while (e->found->rows && e->at < 65536 && n < capacity) {
        idx_t cell = e->at++;
        if (cells[cell]) {
            put(&out[0], n, (int64_t)(cell % 256));
            put(&out[1], n, (int64_t)(cell / 256));
            put(&out[2], n, (int64_t)cells[cell]);
            if (names)
                put(&out[3], n, e->found->adds[cell]);
            else if (b->of)
                put_sums(&out[3], &out[4], n, e->found->adds[cell], cells[cell], decimals);
            n++;
        }
    }
    duckdb_data_chunk_set_size(chunk, n);
}

static void info_row(duckdb_function_info info, duckdb_data_chunk out)
{
    struct execution *e = duckdb_function_get_init_data(info);
    if (e->at++) {
        duckdb_data_chunk_set_size(out, 0);
        return;
    }
    const gpstiles_info *m = &e->found->meta;
    /* Without points there is no place, and without times no time: NULL, not the 0 of the C struct. */
#define PUT(j, type, member, known) \
    if (known) \
        DATA(COLUMN(out, j), type)[0] = m->member; \
    else \
        set_null(COLUMN(out, j), 0)
    PUT(0, uint64_t, points, true);
    PUT(1, uint64_t, bytes, true);
    PUT(2, double, west, m->points);
    PUT(3, double, south, m->points);
    PUT(4, double, east, m->points);
    PUT(5, double, north, m->points);
    PUT(6, int64_t, time_min, m->has_time);
    PUT(7, int64_t, time_max, m->has_time);
    PUT(8, uint32_t, time_step, m->has_time);
    PUT(9, uint32_t, segments, true);
    PUT(10, uint64_t, generation, true);
#undef PUT
    duckdb_vector_assign_string_element(COLUMN(out, 11), 0, m->fingerprint);
    if (e->found->tracks[0])
        duckdb_vector_assign_string_element(COLUMN(out, 12), 0, e->found->tracks);
    else
        set_null(COLUMN(out, 12), 0);
    duckdb_data_chunk_set_size(out, 1);
}

static void replacement(duckdb_replacement_scan_info info, const char *name, void *data)
{
    (void)data;
    if (!ends_with(name, ".gpt2") && !ends_with(name, ".gpsm"))
        return;
    duckdb_replacement_scan_set_function_name(info, "gpstiles_scan");
    duckdb_value path = duckdb_create_varchar(name);
    duckdb_replacement_scan_add_parameter(info, path);
    duckdb_destroy_value(&path);
}

/* Registration */

static duckdb_logical_type sql_type(duckdb_type id, int depth)
{
    duckdb_logical_type type = duckdb_create_logical_type(id);
    for (int i = 0; i < depth; i++) {
        duckdb_logical_type list = duckdb_create_list_type(type);
        duckdb_destroy_logical_type(&type);
        type = list;
    }
    return type;
}

static duckdb_logical_type place_type(enum place p)
{
    if (p == WKB)
        return sql_type(DUCKDB_TYPE_BLOB, 0);
    return sql_type(DUCKDB_TYPE_DOUBLE, p == RING ? 2 : 1);
}

static bool overload(duckdb_scalar_function_set set, const char *name, enum operation op, enum place p, bool window)
{
    struct signature *s = malloc(sizeof *s);
    if (!s)
        return false;
    *s = (struct signature){op, p, window};
    duckdb_scalar_function f = duckdb_create_scalar_function();
    duckdb_scalar_function_set_name(f, name);
    duckdb_scalar_function_set_extra_info(f, s, free);
    duckdb_scalar_function_set_function(f, scalar);
    duckdb_scalar_function_set_special_handling(f);
    /* A prepared query may outlive a rename. Volatile prevents DuckDB
     * from reusing a folded result on the next execution. */
    duckdb_scalar_function_set_volatile(f);
    duckdb_logical_type args[5];
    int n = 0;
    args[n++] = sql_type(DUCKDB_TYPE_VARCHAR, 0);
    if (p != NONE)
        args[n++] = place_type(p);
    if (op == HISTOGRAM)
        args[n++] = sql_type(DUCKDB_TYPE_ANY, 1); /* see ticks() */
    if (op == QUANTILE || op == QUANTILES)
        args[n++] = sql_type(DUCKDB_TYPE_DOUBLE, op == QUANTILES);
    if (window) {
        args[n++] = sql_type(DUCKDB_TYPE_ANY, 0);
        args[n++] = sql_type(DUCKDB_TYPE_ANY, 0);
    }
    for (int i = 0; i < n; i++) {
        duckdb_scalar_function_add_parameter(f, args[i]);
        duckdb_destroy_logical_type(&args[i]);
    }
    duckdb_logical_type ret = sql_type(op == COUNT || op == HISTOGRAM ? DUCKDB_TYPE_UBIGINT : DUCKDB_TYPE_TIMESTAMP,
                                       op == HISTOGRAM || op == QUANTILES);
    duckdb_scalar_function_set_return_type(f, ret);
    duckdb_destroy_logical_type(&ret);
    bool ok = duckdb_add_scalar_function_to_set(set, f) == DuckDBSuccess;
    duckdb_destroy_scalar_function(&f);
    return ok;
}

static bool register_scalars(duckdb_connection conn, const char *name, enum operation op)
{
    duckdb_scalar_function_set set = duckdb_create_scalar_function_set(name);
    bool ok = true;
    for (enum place p = NONE; p <= WKB && ok; p++) {
        ok = overload(set, name, op, p, false);
        if (ok && op != HISTOGRAM)
            ok = overload(set, name, op, p, true);
        if (ok && op == QUANTILE)
            ok = overload(set, name, QUANTILES, p, false) && overload(set, name, QUANTILES, p, true);
    }
    ok = ok && duckdb_register_scalar_function_set(conn, set) == DuckDBSuccess;
    duckdb_destroy_scalar_function_set(&set);
    return ok;
}

static void parameter(duckdb_table_function f, const char *name, duckdb_logical_type type)
{
    if (name)
        duckdb_table_function_add_named_parameter(f, name, type);
    else
        duckdb_table_function_add_parameter(f, type);
    duckdb_destroy_logical_type(&type);
}

static bool register_table(duckdb_connection conn, const char *name, enum table_kind kind, duckdb_table_function_t run)
{
    static enum table_kind kinds[] = {SCAN, INFO, TILE, MEASURE};
    duckdb_table_function f = duckdb_create_table_function();
    duckdb_table_function_set_name(f, name);
    duckdb_table_function_set_extra_info(f, &kinds[kind], NULL);
    duckdb_table_function_set_bind(f, table_bind);
    duckdb_table_function_set_init(f, table_init);
    duckdb_table_function_set_function(f, run);
    parameter(f, NULL, sql_type(DUCKDB_TYPE_VARCHAR, 0));
    if (kind == TILE)
        for (int j = 0; j < 3; j++)
            parameter(f, NULL, sql_type(DUCKDB_TYPE_BIGINT, 0));
    if (kind != INFO) {
        parameter(f, "t0", sql_type(DUCKDB_TYPE_ANY, 0));
        parameter(f, "t1", sql_type(DUCKDB_TYPE_ANY, 0));
        parameter(f, "filter", sql_type(DUCKDB_TYPE_VARCHAR, 0));
        parameter(f, "effort", sql_type(DUCKDB_TYPE_INTEGER, 0));
    }
    if (kind == SCAN || kind == MEASURE)
        for (enum place p = BOX; p <= WKB; p++)
            parameter(f, place_names[p], place_type(p));
    if (kind == TILE || kind == MEASURE)
        parameter(f, "of", sql_type(DUCKDB_TYPE_VARCHAR, 0));
    if (kind == MEASURE)
        parameter(f, "by", sql_type(DUCKDB_TYPE_VARCHAR, 0));
    if (kind == SCAN || kind == MEASURE)
        parameter(f, "every", sql_type(DUCKDB_TYPE_ANY, 0));
    if (kind == SCAN) {
        parameter(f, "by_track", sql_type(DUCKDB_TYPE_BOOLEAN, 0));
        duckdb_table_function_set_local_init(f, local_init);
        duckdb_table_function_supports_projection_pushdown(f, true);
    }
    bool ok = duckdb_register_table_function(conn, f) == DuckDBSuccess;
    duckdb_destroy_table_function(&f);
    return ok;
}

/* Several databases may LOAD this image while earlier ones are querying.
 * Publish the immutable vtable only once. */
DUCKDB_CAPI_ENTRY_VISIBILITY bool gpstiles_init_c_api(duckdb_extension_info info, struct duckdb_extension_access *access)
{
    const duckdb_ext_api_v1 *api = access->get_api(info, DUCKDB_EXTENSION_API_VERSION_STRING);
    if (!api)
        return false;
    pthread_mutex_lock(&lock);
    if (!duckdb_connect)
        duckdb_ext_api = *api;
    bool same = !memcmp(&duckdb_ext_api, api, sizeof duckdb_ext_api);
    pthread_mutex_unlock(&lock);
    if (!same) {
        access->set_error(info, "another DuckDB in this process uses this file: load a copy of it");
        return false;
    }
    duckdb_database *db = access->get_database(info);
    duckdb_connection conn;
    if (duckdb_connect(*db, &conn) != DuckDBSuccess)
        return false;
    bool ok = register_scalars(conn, "gpstiles_count", COUNT) &&
              register_scalars(conn, "gpstiles_quantile", QUANTILE) &&
              register_scalars(conn, "gpstiles_histogram", HISTOGRAM) &&
              register_table(conn, "gpstiles_scan", SCAN, scan_rows) &&
              register_table(conn, "gpstiles_info", INFO, info_row) &&
              register_table(conn, "gpstiles_tile", TILE, tile_rows) &&
              register_table(conn, "gpstiles_measure", MEASURE, measure_rows);
    if (ok) {
        pthread_mutex_lock(&lock);
        databases++;
        pthread_mutex_unlock(&lock);
        duckdb_add_replacement_scan(*db, replacement, &databases, unload);
    }
    duckdb_disconnect(&conn);
    if (!ok)
        access->set_error(info, "could not register gpstiles functions");
    return ok;
}
