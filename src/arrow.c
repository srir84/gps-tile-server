/* arrow.c: the rows of a scan as a stream of Apache Arrow's C interface (gpstiles_scan_to_arrow in include/gpstiles.h, step 44).
 * Each batch is one piece of memory. It lives until everybody who took the batch, or single columns of it, has released them. */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arrow_abi.h"
#include "lib.h"
#include "sys.h"

#define ALIGN 64u /* bytes, as Arrow recommends */
#define DEFAULT_ROWS 65536u
#define MOST_ROWS (UINT32_C(1) << 24)

/* The columns in the order of their bits. The last one has two children: lon's and lat's numbers once more. */
enum { LON, LAT, TIME, X, Y, ROW, POINT, COLUMNS };
#define ALL_COLUMNS ((1u << COLUMNS) - 1u)
#define NODES (1u + COLUMNS + 2u) /* the batch, its columns, and the two children of the point */
_Static_assert(GPSTILES_COLUMN_LON == 1 << LON && GPSTILES_COLUMN_LAT == 1 << LAT && GPSTILES_COLUMN_TIME == 1 << TIME &&
                   GPSTILES_COLUMN_X == 1 << X && GPSTILES_COLUMN_Y == 1 << Y && GPSTILES_COLUMN_ROW == 1 << ROW &&
                   GPSTILES_COLUMN_GEOMETRY == 1 << POINT,
               "the header has the columns in another order");

static const struct {
    char name[9], format[8];
    uint8_t bytes; /* of a value; 0: it has none of its own */
} column[COLUMNS] = {
    [LON] = {"lon", "g", 8}, [LAT] = {"lat", "g", 8}, [TIME] = {"time", "tss:UTC", 8},  [X] = {"x", "I", 4},
    [Y] = {"y", "I", 4},     [ROW] = {"row", "L", 8}, [POINT] = {"geometry", "+s", 0},
};

struct stream {
    gpstiles_scan *scan;
    uint32_t columns, capacity, time_step;
    gpstiles_error why;
};

struct schema {
    _Atomic uint32_t users; /* nodes that haven't been released */
    struct ArrowSchema node[NODES];
    struct ArrowSchema *child[NODES];
    char time_step[64], point[160]; /* metadata */
};

struct batch {
    _Atomic uint32_t users;
    struct ArrowArray node[NODES];
    struct ArrowArray *child[NODES];
    const void *buffer[NODES][2]; /* the first one, for nulls, is NULL: there are none */
};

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
    for (uint32_t c = 0u; c < COLUMNS; c++) {
        if ((t->columns >> c & 1u) != 0u) {
            s->child[n - 1u] = &s->node[n];
            s->node[n++] = (struct ArrowSchema){.format = column[c].format,
                                                .name = column[c].name,
                                                .metadata = c == TIME ? s->time_step : c == POINT ? s->point : NULL};
        }
    }
    s->node[0] = (struct ArrowSchema){.format = "+s", .name = "", .n_children = n - 1u, .children = s->child};
    if ((t->columns >> POINT & 1u) != 0u) {
        struct ArrowSchema *point = &s->node[n - 1u];
        point->n_children = 2;
        point->children = &s->child[n - 1u];
        for (uint32_t i = 0u; i < 2u; i++, n++) {
            s->child[n - 1u] = &s->node[n];
            s->node[n] = (struct ArrowSchema){.format = column[LON].format, .name = column[X + i].name};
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

static void array_release(struct ArrowArray *a)
{
    for (int64_t i = 0; i < a->n_children; i++) {
        if (a->children[i]->release != NULL)
            a->children[i]->release(a->children[i]);
    }
    struct batch *b = a->private_data;
    a->release = NULL;
    if (atomic_fetch_sub(&b->users, 1u) == 1u)
        free(b);
}

/* Memory for a batch of `rows` rows: at[c] is where the values of column c go, NULL if nobody wants them. */
static struct batch *new_batch(uint32_t columns, uint32_t rows, void *at[COLUMNS])
{
    if ((columns >> POINT & 1u) != 0u)
        columns |= 1u << LON | 1u << LAT;
    size_t bytes = sizeof(struct batch) + ALIGN, from[COLUMNS];
    for (uint32_t c = 0u; c < COLUMNS; c++) {
        from[c] = bytes;
        if ((columns >> c & 1u) != 0u)
            bytes += ((size_t)rows * column[c].bytes + ALIGN - 1u) / ALIGN * ALIGN;
    }
    struct batch *b = sys_malloc(bytes);
    if (b == NULL)
        return NULL;
    const size_t off = (size_t)((uintptr_t)b + sizeof *b) % ALIGN; /* what the columns are moved back to be aligned */
    for (uint32_t c = 0u; c < COLUMNS; c++)
        at[c] = (columns >> c & 1u) != 0u && column[c].bytes != 0u ? (char *)b + from[c] - off : NULL;
    return b;
}

/* Describes the rows that have been written to a batch. */
static void describe(uint32_t columns, struct batch *b, uint32_t rows, void *const at[COLUMNS], struct ArrowArray *out)
{
    memset(b, 0, sizeof *b);
    uint32_t n = 1u;
    for (uint32_t c = 0u; c < COLUMNS; c++) {
        if ((columns >> c & 1u) != 0u) {
            b->child[n - 1u] = &b->node[n];
            b->buffer[n][1] = at[c];
            b->node[n].n_buffers = at[c] != NULL ? 2 : 1;
            n++;
        }
    }
    b->node[0].n_buffers = 1;
    b->node[0].n_children = n - 1u;
    b->node[0].children = b->child;
    if ((columns >> POINT & 1u) != 0u) {
        struct ArrowArray *point = &b->node[n - 1u];
        point->n_children = 2;
        point->children = &b->child[n - 1u];
        for (uint32_t i = 0u; i < 2u; i++, n++) {
            b->child[n - 1u] = &b->node[n];
            b->buffer[n][1] = at[LON + i];
            b->node[n].n_buffers = 2;
        }
    }
    for (uint32_t i = 0u; i < n; i++) {
        b->node[i].length = rows;
        b->node[i].buffers = b->buffer[i];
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
    void *at[COLUMNS], *less[COLUMNS];
    uint64_t left;
    int rc = lib_rows_left(t->scan, &left, &t->why);
    if (rc != GPSTILES_OK || left == 0u) /* an error, or the end: a batch that has been released already */
        return rc != GPSTILES_OK ? to_errno(&t->why) : 0;
    /* The memory comes first, because rows that were read can't be given back. Other handles may get some of the rows. */
    const uint32_t capacity = left < t->capacity ? (uint32_t)left : t->capacity;
    struct batch *b = new_batch(t->columns, capacity, at);
    if (b == NULL)
        return (void)lib_scan_no_memory(t->scan, &t->why), to_errno(&t->why);
    uint32_t rows = 0u;
    while (rows < capacity) {
        gpstiles_batch q = {.struct_size = sizeof q, .capacity = capacity - rows};
        q.lon = from_row(at[LON], rows, sizeof *q.lon);
        q.lat = from_row(at[LAT], rows, sizeof *q.lat);
        q.x = from_row(at[X], rows, sizeof *q.x);
        q.y = from_row(at[Y], rows, sizeof *q.y);
        q.time = from_row(at[TIME], rows, sizeof *q.time);
        q.row = from_row(at[ROW], rows, sizeof *q.row);
        rc = gpstiles_scan_next(t->scan, &q, &t->why);
        if (rc != GPSTILES_OK)
            break;
        rows += q.rows;
    }
    if (rc < 0 || rows == 0u) {
        free(b);
        return rc < 0 ? to_errno(&t->why) : 0;
    }
    struct batch *fit = rows <= capacity / 2u ? new_batch(t->columns, rows, less) : NULL;
    if (fit != NULL) { /* a small answer isn't to keep the memory of a big one */
        for (uint32_t c = 0u; c < COLUMNS; c++) {
            if (at[c] != NULL)
                memcpy(less[c], at[c], (size_t)rows * column[c].bytes);
        }
        free(b);
    }
    describe(t->columns, fit != NULL ? fit : b, rows, fit != NULL ? less : at, out);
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
    if ((columns & ~ALL_COLUMNS) != 0u)
        return refuse(err, GPSTILES_ERR_UNSUPPORTED, 0, "columns has a bit that this libgpstiles doesn't know");
    if (columns == 0u)
        return refuse(err, GPSTILES_ERR_ARGUMENT, 0, "no columns");
    if (rows_per_batch > MOST_ROWS)
        return refuse(err, GPSTILES_ERR_ARGUMENT, 0, "rows_per_batch is above 16,777,216");
    const uint32_t step = lib_time_step(scan);
    if (step == 0u && (columns >> TIME & 1u) != 0u)
        return refuse(err, GPSTILES_ERR_NO_TIME, 0, "the points have no times");
    struct stream *t = sys_calloc(1, sizeof *t);
    if (t == NULL)
        return refuse(err, GPSTILES_ERR_MEMORY, ENOMEM, "out of memory");
    t->scan = scan;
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
