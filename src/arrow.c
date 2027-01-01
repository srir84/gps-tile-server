/* arrow.c: the rows of a scan as a stream of Apache Arrow's C interface (gpstiles_scan_to_arrow in include/gpstiles.h, step 44).
 * Each batch is one piece of memory. It lives until everybody who took the batch, or single columns of it, has released them.
 * Only the names that a column's numbers stand for are shared by all batches. */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arrow_abi.h"
#include "columns.h"
#include "lib.h"
#include "sys.h"

#define ALIGN 64u /* bytes, as Arrow recommends */
#define DEFAULT_ROWS 65536u
#define MOST_ROWS (UINT32_C(1) << 24)

/* The columns in the order of their bits; then those of values. The point has two children: lon's and lat's numbers once more. */
enum { LON, LAT, TIME, X, Y, ROW, POINT, COLUMNS, ALL = COLUMNS + 8 };
#define NODES (1u + ALL + 2u + COLUMNS_MOST) /* the batch, its columns, the point's children, and the names of columns of values */
_Static_assert(GPSTILES_COLUMN_LON == 1 << LON && GPSTILES_COLUMN_LAT == 1 << LAT && GPSTILES_COLUMN_TIME == 1 << TIME &&
                   GPSTILES_COLUMN_X == 1 << X && GPSTILES_COLUMN_Y == 1 << Y && GPSTILES_COLUMN_ROW == 1 << ROW &&
                   GPSTILES_COLUMN_GEOMETRY == 1 << POINT && GPSTILES_COLUMN_VALUES == 1 << COLUMNS && COLUMNS_MOST == ALL - COLUMNS,
               "the header has the columns in another order");

struct field {
    const char *name, *format;
    size_t bytes; /* of a value; 0: it has none of its own */
};
static const struct field fixed[COLUMNS] = {
    [LON] = {"lon", "g", 8u}, [LAT] = {"lat", "g", 8u}, [TIME] = {"time", "tss:UTC", 8u},  [X] = {"x", "I", 4u},
    [Y] = {"y", "I", 4u},     [ROW] = {"row", "L", 8u}, [POINT] = {"geometry", "+s", 0u},
};

/* All names of a column, as Arrow has texts: where each one begins and the last one ends, and their bytes. */
struct words {
    _Atomic uint32_t users; /* the stream and its batches */
    int64_t n;
    const void *buffer[3];
};

struct stream {
    gpstiles_scan *scan;
    const struct columns *values; /* the dataset's, or NULL */
    uint32_t columns, capacity, time_step;
    struct words *words[COLUMNS_MOST]; /* of the columns of names that are asked for */
    gpstiles_error why;
};

struct schema {
    _Atomic uint32_t users; /* nodes that haven't been released */
    struct ArrowSchema node[NODES];
    struct ArrowSchema *child[NODES];
    char time_step[64], point[160]; /* metadata */
    char name[COLUMNS_MOST][COLUMN_NAME + 1u];
};

struct batch {
    _Atomic uint32_t users;
    struct ArrowArray node[NODES];
    struct ArrowArray *child[NODES];
    const void *buffer[ALL + 3u][2]; /* the first one says which rows have a value; NULL: all of them */
    struct words *words[COLUMNS_MOST];
};

/* Where the values of a batch go: NULL for what nobody wants. */
struct room {
    void *data[ALL];
    unsigned char *valid[COLUMNS_MOST]; /* a bit for each row: 1 if it has a value */
    int64_t none[COLUMNS_MOST];         /* so many have none */
};

static int wanted(const struct stream *t, uint32_t c)
{
    return (t->columns >> c & 1u) != 0u;
}

static struct field field_of(const struct stream *t, uint32_t c)
{
    if (c < COLUMNS)
        return fixed[c];
    const struct column *const v = &t->values->c[c - COLUMNS];
    return (struct field){v->name, v->category ? "i" : v->decimals != 0u ? "g" : "l", v->category ? sizeof(int32_t) : 8u};
}

static int refuse(gpstiles_error *err, int code, int system_error, const char *text)
{
    if (err != NULL) {
        memset(err, 0, sizeof *err);
        err->code = code;
        err->system_error = system_error;
        snprintf(err->message, sizeof err->message, "%s", text);
    }
    return code;
}

/* ---- What the columns are ---- */

static void schema_release(struct ArrowSchema *a)
{
    for (int64_t i = 0; i < a->n_children; i++) {
        if (a->children[i]->release != NULL) /* else somebody has taken it out */
            a->children[i]->release(a->children[i]);
    }
    if (a->dictionary != NULL && a->dictionary->release != NULL)
        a->dictionary->release(a->dictionary);
    struct schema *s = a->private_data;
    a->release = NULL;
    if (atomic_fetch_sub(&s->users, 1u) == 1u)
        free(s);
}

/* Appends a text as Arrow's metadata have it: its length as an int32, and then its bytes. */
static char *put_text(char *at, const char *text)
{
    const int32_t n = (int32_t)strlen(text);
    memcpy(at, &n, sizeof n);
    memcpy(at + sizeof n, text, (size_t)n);
    return at + sizeof n + n;
}

static int stream_schema(struct ArrowArrayStream *in, struct ArrowSchema *out)
{
    struct stream *t = in->private_data;
    memset(out, 0, sizeof *out);
    t->why.code = 0;
    struct schema *s = sys_calloc(1, sizeof *s);
    if (s == NULL)
        return refuse(&t->why, GPSTILES_ERR_MEMORY, ENOMEM, "out of memory"), ENOMEM;
    const int32_t one = 1, two = 2;
    char step[16];
    snprintf(step, sizeof step, "%" PRIu32, t->time_step);
    memcpy(s->time_step, &one, sizeof one);
    (void)put_text(put_text(s->time_step + sizeof one, "gpstiles:time_step"), step);
    memcpy(s->point, &two, sizeof two);
    char *at = put_text(put_text(s->point + sizeof two, "ARROW:extension:name"), "geoarrow.point");
    (void)put_text(put_text(at, "ARROW:extension:metadata"), "{\"crs\":\"OGC:CRS84\",\"crs_type\":\"authority_code\"}");

    uint32_t n = 1u; /* nodes; the first is the batch */
    struct ArrowSchema *of[ALL] = {NULL};
    for (uint32_t c = 0u; c < ALL; c++) {
        if (!wanted(t, c))
            continue;
        const struct field f = field_of(t, c);
        of[c] = s->child[n - 1u] = &s->node[n];
        s->node[n++] = (struct ArrowSchema){.format = f.format,
                                            .name = f.name,
                                            .metadata = c == TIME ? s->time_step : c == POINT ? s->point : NULL};
        if (c >= COLUMNS) { /* the dataset may be closed before the schema is released */
            of[c]->name = memcpy(s->name[c - COLUMNS], f.name, strlen(f.name) + 1u);
            of[c]->flags = ARROW_FLAG_NULLABLE;
        }
    }
    s->node[0] = (struct ArrowSchema){.format = "+s", .name = "", .n_children = n - 1u, .children = s->child};
    if (of[POINT] != NULL) {
        of[POINT]->n_children = 2;
        of[POINT]->children = &s->child[n - 1u];
        for (uint32_t i = 0u; i < 2u; i++, n++) {
            s->child[n - 1u] = &s->node[n];
            s->node[n] = (struct ArrowSchema){.format = fixed[LON].format, .name = fixed[X + i].name};
        }
    }
    for (uint32_t i = 0u; i < COLUMNS_MOST; i++) {
        if (t->words[i] != NULL) {
            of[COLUMNS + i]->dictionary = &s->node[n];
            s->node[n++] = (struct ArrowSchema){.format = "u", .name = ""};
        }
    }
    for (uint32_t i = 0u; i < n; i++) {
        s->node[i].release = schema_release;
        s->node[i].private_data = s;
    }
    atomic_store(&s->users, n);
    *out = s->node[0];
    return 0;
}

/* ---- Batches ---- */

static void drop_words(struct words *w)
{
    if (w != NULL && atomic_fetch_sub(&w->users, 1u) == 1u)
        free(w);
}

static struct words *make_words(const struct column *c)
{
    size_t bytes = 0u, size = 0u;
    for (uint32_t k = 1u; k <= c->names; k++, bytes += size)
        (void)column_text(c, k, &size);
    struct words *const w = sys_malloc(sizeof *w + ((size_t)c->names + 1u) * sizeof(int32_t) + bytes + 1u);
    if (w == NULL)
        return NULL;
    int32_t *const from = (int32_t *)(w + 1);
    char *const text = (char *)(from + c->names + 1u);
    atomic_init(&w->users, 1u);
    w->n = c->names;
    w->buffer[0] = NULL;
    w->buffer[1] = from;
    w->buffer[2] = text;
    from[0] = 0;
    for (uint32_t k = 1u; k <= c->names; k++) {
        const char *const name = column_text(c, k, &size);
        memcpy(text + from[k - 1u], name, size);
        from[k] = from[k - 1u] + (int32_t)size; /* a list of columns has at most 16 MiB */
    }
    return w;
}

static void array_release(struct ArrowArray *a)
{
    for (int64_t i = 0; i < a->n_children; i++) {
        if (a->children[i]->release != NULL)
            a->children[i]->release(a->children[i]);
    }
    if (a->dictionary != NULL && a->dictionary->release != NULL)
        a->dictionary->release(a->dictionary);
    struct batch *b = a->private_data;
    a->release = NULL;
    if (atomic_fetch_sub(&b->users, 1u) == 1u) {
        for (uint32_t i = 0u; i < COLUMNS_MOST; i++)
            drop_words(b->words[i]);
        free(b);
    }
}

/* Gives each column of a batch with so many rows its place from `base` on, or only says how much all of them take. */
static size_t lay_out(const struct stream *t, uint32_t rows, char *base, struct room *room)
{
    size_t at = 0u;
    memset(room, 0, sizeof *room);
    for (uint32_t c = 0u; c < ALL; c++) {
        const int point = c <= LAT && wanted(t, POINT);
        const size_t bytes = wanted(t, c) || point ? rows * field_of(t, c).bytes : 0u;
        if (base != NULL && bytes != 0u)
            room->data[c] = base + at;
        at += (bytes + ALIGN - 1u) / ALIGN * ALIGN;
        if (c < COLUMNS || bytes == 0u)
            continue;
        if (base != NULL)
            room->valid[c - COLUMNS] = (unsigned char *)base + at;
        at += (rows / 8u + ALIGN) / ALIGN * ALIGN;
    }
    return at;
}

/* Memory for a batch of `rows` rows. */
static struct batch *new_batch(const struct stream *t, uint32_t rows, struct room *room)
{
    struct batch *b = sys_malloc(sizeof *b + ALIGN + lay_out(t, rows, NULL, room));
    if (b == NULL)
        return NULL;
    char *const base = (char *)(b + 1);
    (void)lay_out(t, rows, base + (ALIGN - (uintptr_t)base % ALIGN) % ALIGN, room);
    return b;
}

/* units / ten, ten = 10^0 to 10^9, as the double that is nearest to it. */
static double nearest(int64_t units, uint64_t ten)
{
    const uint64_t n = units < 0 ? 0u - (uint64_t)units : (uint64_t)units;
    if (n <= UINT64_C(1) << 53)
        return (double)units / (double)ten; /* both are exact, and a division rounds once */
    uint64_t whole = n / ten, part = ((n % ten) << 32) / ten; /* 32 more bits, */
    const int rest = ((n % ten) << 32) % ten != 0u;           /* and whether there would be others. If not, all but the first few are 0 */
    uint32_t more = 32u;
    for (; whole >> (63u - more) != 0u; more--)
        part >>= 1;
    const double value = (double)(whole << more | part | (uint64_t)rest) / (double)(UINT64_C(1) << more); /* 55 bits or more are rounded once */
    return units < 0 ? -value : value;
}

/* Turns a column's numbers into its values, in the same place, and says which rows have one. Returns how many have none. */
static int64_t to_values(const struct column *c, char *data, unsigned char *valid, uint32_t rows)
{
    int64_t none = 0;
    uint64_t ten = 1u;
    for (uint32_t d = 0u; d < c->decimals; d++)
        ten *= 10u;
    memset(valid, 0, rows / 8u + 1u);
    for (uint32_t i = rows; i-- > 0u;) { /* from the end, because a value can take more room than its number */
        uint32_t number;
        memcpy(&number, data + (size_t)i * sizeof number, sizeof number);
        const int has = number != 0u;
        valid[i / 8u] = (unsigned char)(valid[i / 8u] | (unsigned)has << i % 8u);
        none += !has;
        const int64_t units = has ? c->lowest + (int64_t)number - 1 : 0;
        const double value = has && c->decimals != 0u ? nearest(units, ten) : 0.0;
        const int32_t name = has ? (int32_t)number - 1 : 0;
        if (c->category)
            memcpy(data + (size_t)i * sizeof name, &name, sizeof name);
        else if (c->decimals != 0u)
            memcpy(data + (size_t)i * sizeof value, &value, sizeof value);
        else
            memcpy(data + (size_t)i * sizeof units, &units, sizeof units);
    }
    return none;
}

/* Describes the rows that have been written to a batch. */
static void describe(struct stream *t, struct batch *b, uint32_t rows, const struct room *room, struct ArrowArray *out)
{
    struct ArrowArray *of[ALL] = {NULL};
    memset(b, 0, sizeof *b);
    uint32_t n = 1u;
    for (uint32_t c = 0u; c < ALL; c++) {
        if (!wanted(t, c))
            continue;
        of[c] = b->child[n - 1u] = &b->node[n];
        b->buffer[n][1] = room->data[c];
        of[c]->n_buffers = c != POINT ? 2 : 1;
        of[c]->null_count = c >= COLUMNS ? room->none[c - COLUMNS] : 0;
        if (of[c]->null_count != 0)
            b->buffer[n][0] = room->valid[c - COLUMNS];
        n++;
    }
    b->node[0].n_buffers = 1;
    b->node[0].n_children = n - 1u;
    b->node[0].children = b->child;
    if (of[POINT] != NULL) {
        of[POINT]->n_children = 2;
        of[POINT]->children = &b->child[n - 1u];
        for (uint32_t i = 0u; i < 2u; i++, n++) {
            b->child[n - 1u] = &b->node[n];
            b->buffer[n][1] = room->data[LON + i];
            b->node[n].n_buffers = 2;
        }
    }
    for (uint32_t i = 0u; i < n; i++) {
        b->node[i].length = rows;
        b->node[i].buffers = b->buffer[i];
    }
    for (uint32_t i = 0u; i < COLUMNS_MOST; i++) {
        struct words *const w = b->words[i] = t->words[i];
        if (w == NULL)
            continue;
        atomic_fetch_add(&w->users, 1u);
        of[COLUMNS + i]->dictionary = &b->node[n];
        b->node[n++] = (struct ArrowArray){.length = w->n, .n_buffers = 3, .buffers = w->buffer};
    }
    for (uint32_t i = 0u; i < n; i++) {
        b->node[i].release = array_release;
        b->node[i].private_data = b;
    }
    atomic_store(&b->users, n);
    *out = b->node[0];
}

static int to_errno(const gpstiles_error *e)
{
    return e->code == GPSTILES_ERR_CANCELLED ? ECANCELED : e->system_error != 0 ? e->system_error : EIO;
}

static void *from_row(void *values, uint32_t row, size_t bytes)
{
    return values != NULL ? (char *)values + row * bytes : NULL;
}

static int stream_next(struct ArrowArrayStream *in, struct ArrowArray *out)
{
    struct stream *t = in->private_data;
    memset(out, 0, sizeof *out);
    t->why.code = 0;
    struct room room, less;
    uint64_t left;
    int rc = lib_rows_left(t->scan, &left, &t->why);
    if (rc != GPSTILES_OK || left == 0u) /* an error, or the end: a batch that has been released already */
        return rc != GPSTILES_OK ? to_errno(&t->why) : 0;
    /* The memory comes first, because rows that were read can't be given back. Other handles may get some of the rows. */
    const uint32_t capacity = left < t->capacity ? (uint32_t)left : t->capacity;
    struct batch *b = new_batch(t, capacity, &room);
    if (b == NULL)
        return (void)lib_scan_no_memory(t->scan, &t->why), to_errno(&t->why);
    uint32_t rows = 0u;
    while (rows < capacity) {
        uint32_t *numbers[COLUMNS_MOST];
        for (uint32_t i = 0u; i < COLUMNS_MOST; i++)
            numbers[i] = from_row(room.data[COLUMNS + i], rows, sizeof *numbers[i]);
        gpstiles_batch q = {.struct_size = sizeof q, .capacity = capacity - rows, .values = numbers};
        q.lon = from_row(room.data[LON], rows, sizeof *q.lon);
        q.lat = from_row(room.data[LAT], rows, sizeof *q.lat);
        q.x = from_row(room.data[X], rows, sizeof *q.x);
        q.y = from_row(room.data[Y], rows, sizeof *q.y);
        q.time = from_row(room.data[TIME], rows, sizeof *q.time);
        q.row = from_row(room.data[ROW], rows, sizeof *q.row);
        rc = gpstiles_scan_next(t->scan, &q, &t->why);
        if (rc != GPSTILES_OK)
            break;
        rows += q.rows;
    }
    if (rc < 0 || rows == 0u) {
        free(b);
        return rc < 0 ? to_errno(&t->why) : 0;
    }
    for (uint32_t i = 0u; i < COLUMNS_MOST; i++) {
        if (room.data[COLUMNS + i] != NULL)
            room.none[i] = to_values(&t->values->c[i], room.data[COLUMNS + i], room.valid[i], rows);
    }
    struct batch *fit = rows <= capacity / 2u ? new_batch(t, rows, &less) : NULL;
    if (fit != NULL) { /* a small answer isn't to keep the memory of a big one */
        for (uint32_t c = 0u; c < ALL; c++) {
            if (room.data[c] != NULL)
                memcpy(less.data[c], room.data[c], rows * field_of(t, c).bytes);
            if (c >= COLUMNS && room.data[c] != NULL)
                memcpy(less.valid[c - COLUMNS], room.valid[c - COLUMNS], rows / 8u + 1u);
        }
        memcpy(less.none, room.none, sizeof less.none);
        free(b);
    }
    describe(t, fit != NULL ? fit : b, rows, fit != NULL ? &less : &room, out);
    return 0;
}

static const char *stream_error(struct ArrowArrayStream *in)
{
    const struct stream *t = in->private_data;
    return t->why.code != 0 ? t->why.message : NULL;
}

static void stream_release(struct ArrowArrayStream *in)
{
    struct stream *t = in->private_data;
    for (uint32_t i = 0u; i < COLUMNS_MOST; i++)
        drop_words(t->words[i]);
    gpstiles_scan_close(t->scan);
    free(t);
    in->release = NULL;
}

int gpstiles_scan_to_arrow(gpstiles_scan *scan, uint32_t columns, uint32_t rows_per_batch, struct ArrowArrayStream *out,
                           gpstiles_error *err)
{
    if (out == NULL)
        return refuse(err, GPSTILES_ERR_ARGUMENT, 0, "out is NULL");
    memset(out, 0, sizeof *out);
    if (scan == NULL)
        return refuse(err, GPSTILES_ERR_ARGUMENT, 0, "no scan");
    if (columns >> ALL != 0u)
        return refuse(err, GPSTILES_ERR_UNSUPPORTED, 0, "columns has a bit that this libgpstiles doesn't know");
    if (columns == 0u)
        return refuse(err, GPSTILES_ERR_ARGUMENT, 0, "no columns");
    const struct columns *const values = lib_columns(scan);
    if (columns >> COLUMNS != 0u && values == NULL)
        return refuse(err, GPSTILES_ERR_NO_VALUES, 0, "the points have no values");
    if (columns >> COLUMNS != 0u && columns >> COLUMNS >> values->n != 0u)
        return refuse(err, GPSTILES_ERR_ARGUMENT, 0, "columns asks for a column of values that the points don't have");
    if (rows_per_batch > MOST_ROWS)
        return refuse(err, GPSTILES_ERR_ARGUMENT, 0, "rows_per_batch is above 16,777,216");
    const uint32_t step = lib_time_step(scan);
    if (step == 0u && (columns >> TIME & 1u) != 0u)
        return refuse(err, GPSTILES_ERR_NO_TIME, 0, "the points have no times");
    struct stream *t = sys_calloc(1, sizeof *t);
    if (t == NULL)
        return refuse(err, GPSTILES_ERR_MEMORY, ENOMEM, "out of memory");
    for (uint32_t i = 0u; i < COLUMNS_MOST; i++) {
        if ((columns >> COLUMNS >> i & 1u) == 0u || !values->c[i].category || (t->words[i] = make_words(&values->c[i])) != NULL)
            continue;
        while (i-- > 0u)
            drop_words(t->words[i]);
        free(t);
        return refuse(err, GPSTILES_ERR_MEMORY, ENOMEM, "out of memory");
    }
    t->scan = scan;
    t->values = values;
    t->columns = columns;
    t->capacity = rows_per_batch != 0u ? rows_per_batch : DEFAULT_ROWS;
    t->time_step = step;
    *out = (struct ArrowArrayStream){.get_schema = stream_schema,
                                     .get_next = stream_next,
                                     .get_last_error = stream_error,
                                     .release = stream_release,
                                     .private_data = t};
    return GPSTILES_OK;
}
