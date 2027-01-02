/* lib.c: the functions of include/gpstiles.h (step 43). Checks what the program hands over, asks the same code as the
 * server, and lends each call a context (threadctx.h), so that nothing stays behind in the program's threads. */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../include/gpstiles.h"
#include "cache.h"
#include "geo.h"
#include "gpt2.h"
#include "lib.h"
#include "manifest.h"
#include "measure.h"
#include "rows.h"
#include "sys.h"
#include "threadctx.h"
#include "verify.h"
#include "version.h"
#include "wm.h"

#define CONTEXTS 8u /* that a dataset keeps for the next calls */
#define WHY 240u    /* bytes for the reason why a question about values can't be answered */

/* Part of the ABI: programs were built with these. Three structs were shorter in the first header. */
_Static_assert(sizeof(gpstiles_error) == 256 && sizeof(gpstiles_options) == 32 && sizeof(gpstiles_info) == 136 && sizeof(gpstiles_column) == 72 &&
                   sizeof(gpstiles_where) == 80 && sizeof(gpstiles_sums) == 40 && sizeof(gpstiles_measure) == 56 && sizeof(gpstiles_batch) == 80,
               "a struct of the header has another size than in ABI 1");
#define FIRST_INFO 128u
#define FIRST_WHERE 72u
#define FIRST_BATCH 72u
_Static_assert(offsetof(gpstiles_info, columns) == FIRST_INFO && offsetof(gpstiles_where, values) == FIRST_WHERE &&
                   offsetof(gpstiles_batch, values) == FIRST_BATCH,
               "a struct has grown in the middle");

struct gpstiles_cache {
    _Atomic uint64_t users; /* the program, and every dataset with it */
    struct blkcache *blocks;
};

struct gpstiles_dataset {
    _Atomic uint64_t users; /* the program, for each time it has got it, and every scan */
    _Atomic(struct threadctx *) spare[CONTEXTS];
    struct gpstiles_cache *cache;
    struct tilefile tf;     /* a .gpt2, or */
    struct manifest *m;     /* a .gpsm */
};

struct scan {
    _Atomic uint64_t users; /* handles */
    struct gpstiles_dataset *ds;
    struct rows_plan plan;
    _Atomic size_t next;    /* the piece that the next handle in need of one gets */
    _Atomic uint64_t left;  /* the rows of the pieces that no handle has got */
    _Atomic int ending;     /* one handle has begun to write `why` */
    _Atomic int ended;      /* 0, or the code in `why`, which every handle gives from now on */
    gpstiles_error why;
    /* Of tracks there is one walk, and its handles take turns: */
    pthread_mutex_t turn;
    struct track_walk *walk; /* or NULL */
    struct threadctx *ctx;   /* the walk's */
    struct rows_where where;
    struct measure ask;
    struct measure_list list;
    gpstiles_batch *batch;   /* of the one whose turn it is */
    uint64_t given;          /* rows, so far */
};

/* What a handle knows about the times of the piece it is reading. */
enum when {
    WHEN_UNKNOWN,
    WHEN_INSIDE, /* which rows are in the time window */
    WHEN_EXACT
};

struct gpstiles_scan {
    struct scan *all;
    struct threadctx *ctx;
    size_t chunk, end;        /* of the piece it is reading: the chunks that it hasn't read */
    uint64_t left;            /* rows of that piece that it hasn't given */
    uint32_t at;              /* rows of the block that it has given */
    enum when known;
    uint32_t row;             /* of when[]: where the block's chunk begins */
    uint16_t *when;           /* rows_times(), once a piece has needed them */
    struct rows_block block;  /* chunk - 1 */
    struct rows_reader reader;
    uint32_t have;            /* the columns whose numbers for the block are in */
    uint64_t *value;          /* rows_values(), once a batch has wanted them */
};

/* ---- Errors ---- */

/* Makes a text UTF-8 without control characters, whatever is in a file's name or the system's own words: every byte that doesn't
 * fit becomes a '?'. A text that was too long can end in the middle of a character: that goes. */
static void clean_text(char *text)
{
    static const uint32_t least[4] = {0x20u, 0xA0u, 0x800u, 0x10000u}; /* the first code that needs so many bytes more */
    for (unsigned char *p = (unsigned char *)text; *p != 0u;) {
        const uint32_t more = *p >= 0xF0u ? 3u : *p >= 0xE0u ? 2u : *p >= 0xC0u ? 1u : 0u;
        uint32_t have = 0u, code = more == 0u ? *p : *p & (0x3Fu >> more);
        for (; have < more && (p[have + 1u] & 0xC0u) == 0x80u; have++)
            code = code << 6 | (p[have + 1u] & 0x3Fu);
        if (have < more && p[have + 1u] == 0u) {
            *p = 0u;
        } else if (have < more || code < least[more] || *p > 0xF4u || code > 0x10FFFFu || code >> 11 == 0x1Bu ||
                   (more == 0u && code >= 0x7Fu)) {
            *p++ = '?';
        } else {
            p += more + 1u;
        }
    }
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 4, 5)))
#endif
static int fail(gpstiles_error *err, int code, int system_error, const char *format, ...)
{
    if (err != NULL) {
        memset(err, 0, sizeof *err);
        err->code = code;
        err->system_error = system_error;
        va_list ap;
        va_start(ap, format);
        vsnprintf(err->message, sizeof err->message, format, ap);
        va_end(ap);
        clean_text(err->message); /* strerror() speaks the program's language, perhaps not in UTF-8 */
    }
    return code;
}

static int no_memory(gpstiles_error *err)
{
    return fail(err, GPSTILES_ERR_MEMORY, ENOMEM, "out of memory");
}

/* What went wrong in the context of this call. */
static int area_fail(gpstiles_error *err, enum area_status st, const char *why)
{
    const struct threadctx *t = threadctx_peek();
    const char *detail = t != NULL && t->last_error[0] != '\0' ? t->last_error : NULL;
    switch (st) {
    case AREA_NO_MEMORY:
        return no_memory(err);
    case AREA_IO_ERROR:
        return fail(err, GPSTILES_ERR_IO, detail != NULL && t->last_errno != 0 ? t->last_errno : EIO, "can't read: %s",
                    detail != NULL ? detail : "I/O error");
    case AREA_LIMIT:
        return fail(err, GPSTILES_ERR_LIMIT, 0, "%s",
                    why != NULL ? why : "the polygon needs more work than allowed: a higher effort allows more");
    case AREA_BAD_POLY:
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "%s", why != NULL ? why : "invalid polygon");
    default:
        return fail(err, GPSTILES_ERR_CORRUPT, 0, "damaged: %s", detail != NULL ? detail : "contradicts itself");
    }
}

/* For the functions of measure.h. Their limits are the server's, and so are the words for that: here an effort can help. */
static int measure_fail(gpstiles_error *err, int st, const struct measure *ask, const char *why)
{
    if (st == MEASURE_WRONG)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "%s", why);
    if (st == AREA_LIMIT)
        why = ask->poly == NULL || ask->where != NULL || ask->of != NULL || ask->by != NULL || ask->every != 0u
                  ? "the question needs more work than allowed: a higher effort allows more, and a smaller area needs less"
                  : NULL;
    return area_fail(err, (enum area_status)st, st == AREA_LIMIT || st == AREA_BAD_POLY ? why : NULL);
}

/* ---- What the program hands over ---- */

/* Copies a struct of the program, whose first member is its struct_size, into *out: `known` bytes here, but the program may
 * have been built with a later header, or with the `first` one. What that hasn't got is 0. */
static int take(void *out, size_t known, size_t first, const void *in, const char *name, gpstiles_error *err)
{
    uint32_t size;
    memcpy(&size, in, sizeof size);
    if ((size < known && size != first) || size > 4096u)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "%s.struct_size is %" PRIu32 ": set it to sizeof(%s)", name, size, name);
    for (size_t i = known; i < size; i++) {
        if (((const unsigned char *)in)[i] != 0u)
            return fail(err, GPSTILES_ERR_UNSUPPORTED, 0, "%s asks for something that only a newer libgpstiles knows", name);
    }
    memset(out, 0, known);
    memcpy(out, in, size < known ? size : known);
    return GPSTILES_OK;
}

static int has_time(const gpstiles_dataset *ds)
{
    return ds->m != NULL || tilefile_has_time(&ds->tf);
}

/* The seconds from one time to the next that a point can have. */
static uint32_t time_step(const gpstiles_dataset *ds)
{
    const struct wm_params *p = wm_get_params(tilefile_wm(ds->m != NULL ? &ds->m->segs[0].tf : &ds->tf));
    return p->seconds ? 1u : p->t_step;
}

static int need_time(const gpstiles_dataset *ds, gpstiles_error *err)
{
    return has_time(ds) ? GPSTILES_OK : fail(err, GPSTILES_ERR_NO_TIME, 0, "the points have no times");
}

static const struct columns *columns_of(const gpstiles_dataset *ds)
{
    return measure_columns(&ds->tf, ds->m);
}

/* 1 + the index of the column by whose names the points are kept as tracks; or 0. */
static uint32_t tracks_of(const gpstiles_dataset *ds)
{
    uint64_t bytes;
    const struct column *const who = measure_tracks(&ds->tf, ds->m, &bytes);
    return who != NULL ? (uint32_t)(who - columns_of(ds)->c) + 1u : 0u;
}

static int need_values(const gpstiles_dataset *ds, gpstiles_error *err)
{
    return columns_of(ds) != NULL ? GPSTILES_OK : fail(err, GPSTILES_ERR_NO_VALUES, 0, "the points have no values");
}

static int take_where(const gpstiles_dataset *ds, const gpstiles_where *in, struct rows_where *w, gpstiles_error *err)
{
    memset(w, 0, sizeof *w);
    if (in == NULL)
        return GPSTILES_OK;
    gpstiles_where q;
    int rc = take(&q, sizeof q, FIRST_WHERE, in, "gpstiles_where", err);
    if (rc != GPSTILES_OK)
        return rc;
    const uint32_t values = in->struct_size > FIRST_WHERE ? GPSTILES_WHERE_VALUES : 0u; /* the first header had neither the bit nor room for them */
    if ((q.use & ~(GPSTILES_WHERE_BBOX | GPSTILES_WHERE_POLYGON | GPSTILES_WHERE_TIME | values)) != 0u)
        return fail(err, GPSTILES_ERR_UNSUPPORTED, 0, "gpstiles_where.use has a bit that this libgpstiles doesn't know");
    if ((q.use & GPSTILES_WHERE_BBOX) != 0u && (q.use & GPSTILES_WHERE_POLYGON) != 0u)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "either a box or a polygon, not both");
    if (q.effort > 1000u)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "effort is %" PRIu32 ", but 1,000 at most", q.effort);
    w->effort = q.effort;
    if ((q.use & GPSTILES_WHERE_BBOX) != 0u) {
        const char *why = NULL;
        if (area_make_bbox((const double[4]){q.west, q.south, q.east, q.north}, &w->box, &why) != 0)
            return fail(err, GPSTILES_ERR_ARGUMENT, 0, "%s", why);
        w->place = ROWS_BOX;
    }
    if ((q.use & GPSTILES_WHERE_POLYGON) != 0u) {
        const double *c = q.corners;
        size_t n = q.corner_count;
        if (c == NULL)
            return fail(err, GPSTILES_ERR_ARGUMENT, 0, "gpstiles_where.corners is NULL");
        if (n > 1u && n <= AREA_POLY_MAX_VERTS + 1u && c[0] == c[2u * n - 2u] && c[1] == c[2u * n - 1u])
            n--;
        const char *why = NULL;
        if (n > AREA_POLY_MAX_VERTS)
            return fail(err, GPSTILES_ERR_ARGUMENT, 0, "a polygon has 3 to 64 corners");
        if (area_make_poly(c, (uint32_t)n, &w->poly, &why) != AREA_OK)
            return fail(err, GPSTILES_ERR_ARGUMENT, 0, "%s", why);
        w->place = ROWS_POLYGON;
    }
    if ((q.use & GPSTILES_WHERE_TIME) != 0u) {
        w->has_time = 1;
        w->t0 = q.t0;
        w->t1 = q.t1;
        rc = need_time(ds, err);
    }
    if (rc == GPSTILES_OK && (q.use & GPSTILES_WHERE_VALUES) != 0u) {
        w->values = q.values;
        rc = q.values != NULL ? need_values(ds, err) : fail(err, GPSTILES_ERR_ARGUMENT, 0, "gpstiles_where.values is NULL");
    }
    return rc;
}

/* The same question for measure.h, while `w` stays. */
static struct measure ask_measure(struct rows_where *w)
{
    if (w->place == ROWS_ALL)
        w->box = (struct area_box){
            .x1 = UINT32_MAX, .y1 = UINT32_MAX, .west = -180.0, .south = -GEO_MAX_LAT, .east = 180.0, .north = GEO_MAX_LAT};
    return (struct measure){.box = w->place != ROWS_POLYGON ? &w->box : NULL,
                            .poly = w->place == ROWS_POLYGON ? &w->poly : NULL,
                            .has_time = w->has_time,
                            .t0 = w->t0,
                            .t1 = w->t1,
                            .where = w->values,
                            .effort = w->effort};
}

/* ---- Contexts: one per call or scan handle ---- */

struct visit {
    struct threadctx *own, *before;
};

static int enter(struct visit *v, struct threadctx *t, gpstiles_error *err)
{
    v->own = t;
    if (t == NULL)
        return no_memory(err);
    if (threadctx_swap(t, &v->before) != 0) {
        threadctx_free(t);
        return no_memory(err);
    }
    t->last_error[0] = '\0';
    return GPSTILES_OK;
}

static struct threadctx *leave(const struct visit *v)
{
    struct threadctx *was;
    (void)threadctx_swap(v->before, &was); /* can't fail: the thread has the room already */
    return v->own;
}

static int call_begin(gpstiles_dataset *ds, struct visit *v, gpstiles_error *err)
{
    struct threadctx *t = NULL;
    for (uint32_t i = 0u; t == NULL && i < CONTEXTS; i++)
        t = atomic_exchange(&ds->spare[i], NULL);
    return enter(v, t != NULL ? t : threadctx_new(), err);
}

static int call_end(gpstiles_dataset *ds, const struct visit *v, int rc)
{
    struct threadctx *t = leave(v);
    for (uint32_t i = 0u; t != NULL && i < CONTEXTS; i++) {
        struct threadctx *none = NULL;
        if (atomic_compare_exchange_strong(&ds->spare[i], &none, t))
            t = NULL;
    }
    threadctx_free(t);
    return rc;
}

/* ---- Opening ---- */

const char *gpstiles_version(void)
{
    return GPSTILES_VERSION;
}

uint32_t gpstiles_abi_version(void)
{
    return GPSTILES_ABI_VERSION;
}

int gpstiles_cache_create(uint64_t bytes, gpstiles_cache **out, gpstiles_error *err)
{
    if (out == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "out is NULL");
    *out = NULL;
    if (bytes < (UINT64_C(1) << 20) || bytes > ((uint64_t)BLKCACHE_MAX_MIB << 20))
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "a cache has 1 MiB to 4 GiB, not %" PRIu64 " bytes", bytes);
    gpstiles_cache *c = sys_calloc(1, sizeof *c);
    if (c == NULL)
        return no_memory(err);
    c->blocks = blkcache_new_bytes((size_t)bytes);
    if (c->blocks == NULL) {
        free(c);
        return no_memory(err);
    }
    atomic_store(&c->users, 1u);
    *out = c;
    return GPSTILES_OK;
}

void gpstiles_cache_release(gpstiles_cache *cache)
{
    if (cache != NULL && atomic_fetch_sub(&cache->users, 1u) == 1u) {
        blkcache_free(cache->blocks);
        free(cache);
    }
}

/* The first bytes of a file, or 0xff after its end, which no file of ours begins with. Returns 0, or -1 and errno. */
static int read_magic(int fd, char magic[8])
{
    memset(magic, 0xff, 8u);
    for (size_t have = 0u; have < 8u;) {
        const ssize_t n = sys_pread(fd, magic + have, 8u - have, (off_t)have);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return n == 0 ? 0 : -1;
        have += (size_t)n;
    }
    return 0;
}

static int open_manifest(gpstiles_dataset *ds, const char *path, const char *name, gpstiles_error *err)
{
    char why[192] = "";
    errno = 0;
    const int rc = manifest_open(path, ds->cache->blocks, &ds->m, why, sizeof why);
    const int e = errno;
    if (rc == 0)
        return GPSTILES_OK;
    if (e == ENOMEM)
        return no_memory(err);
    if (e != 0)
        return fail(err, GPSTILES_ERR_IO, e, "%s: %s", name,
                    e == ELOOP ? "a symbolic link: open the .gpsm by its own name, its files lie beside it" : why);
    return fail(err, rc == MANIFEST_NEWER ? GPSTILES_ERR_UNSUPPORTED : GPSTILES_ERR_CORRUPT, 0, "%s: %s", name, why);
}

/* Takes `fd` if it succeeds. */
static int open_gpt2(gpstiles_dataset *ds, int fd, const struct stat *st, const char *name, gpstiles_error *err)
{
    struct tilefile_stat_snap snap;
    tilefile_stat_take(st, &snap);
    const enum tilefile_status rc = tilefile_open_v2_fd(fd, snap.size, &snap, &ds->tf);
    const int e = errno;
    switch (rc) {
    case TILEFILE_OK:
        tilefile_set_cache(&ds->tf, ds->cache->blocks);
        return GPSTILES_OK;
    case TILEFILE_OPEN_ERROR:
        return fail(err, GPSTILES_ERR_IO, e, "%s: %s", name, strerror(e));
    case TILEFILE_NO_MEMORY:
        return no_memory(err);
    case TILEFILE_UNFINISHED:
        return fail(err, GPSTILES_ERR_CORRUPT, 0, "%s: unfinished, its build was stopped before the end", name);
    case TILEFILE_BAD_VERSION:
    case TILEFILE_BAD_HEADER:
        return fail(err, GPSTILES_ERR_UNSUPPORTED, 0, "%s: made by a newer gpstiles, or its version number is damaged", name);
    case TILEFILE_CUT_SHORT:
    case TILEFILE_SIZE_MISMATCH:
        return fail(err, GPSTILES_ERR_CORRUPT, 0, "%s: cut short, or longer than it says", name);
    default:
        return fail(err, GPSTILES_ERR_CORRUPT, 0, "%s: damaged: a checksum or its directory is wrong", name);
    }
}

static int open_files(gpstiles_dataset *ds, const char *path, gpstiles_error *err)
{
    const char *slash = strrchr(path, '/');
    char name[80], magic[8];
    snprintf(name, sizeof name, "%s", slash != NULL && slash[1] != '\0' ? slash + 1 : path);
    clean_text(name);
    struct stat st;
    int fd, rc;
    do
        fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK); /* a named pipe must not wait for a writer */
    while (fd < 0 && errno == EINTR);
    if (fd < 0 || sys_fstat(fd, &st) != 0)
        rc = fail(err, GPSTILES_ERR_IO, errno, "%s: %s", name, strerror(errno));
    else if (!S_ISREG(st.st_mode))
        rc = fail(err, GPSTILES_ERR_CORRUPT, 0, "%s: a folder, pipe or device, not a file", name);
    else if (read_magic(fd, magic) != 0)
        rc = fail(err, GPSTILES_ERR_IO, errno, "%s: %s", name, strerror(errno));
    else if (memcmp(magic, GPT2_MAGIC, sizeof magic) == 0)
        rc = open_gpt2(ds, fd, &st, name, err);
    else if (memcmp(magic, MANIFEST_MAGIC, sizeof magic) == 0)
        rc = open_manifest(ds, path, name, err); /* opens it once more, together with its folder */
    else if (memcmp(magic, BUILD_MAGIC, sizeof magic) == 0)
        rc = fail(err, GPSTILES_ERR_UNSUPPORTED, 0, "%s: a .gpt of version 1: build a .gpt2 from its points", name);
    else
        rc = fail(err, GPSTILES_ERR_CORRUPT, 0, "%s: not a .gpt2 or .gpsm file", name);
    if (fd >= 0 && ds->tf.v2 == NULL)
        (void)sys_close(fd);
    return rc;
}

/* Whether a path leads to the very file that a dataset has open. */
static int leads_to(const char *path, const gpstiles_dataset *ds)
{
    struct stat st;
    struct tilefile_stat_snap now;
    if (stat(path, &st) != 0)
        return 0; /* opening it will say why */
    tilefile_stat_take(&st, &now);
    return tilefile_stat_compare(ds->m != NULL ? &ds->m->manifest_stat : &ds->tf.open_stat, &now) == TILEFILE_STAT_UNCHANGED;
}

static void dataset_drop(gpstiles_dataset *ds)
{
    if (atomic_fetch_sub(&ds->users, 1u) != 1u)
        return;
    for (uint32_t i = 0u; i < CONTEXTS; i++)
        threadctx_free(atomic_exchange(&ds->spare[i], NULL));
    manifest_close(ds->m);
    tilefile_close(&ds->tf);
    gpstiles_cache_release(ds->cache);
    free(ds);
    threadctx_drop();
}

int gpstiles_open(const char *path, const gpstiles_options *options, gpstiles_dataset **out, gpstiles_error *err)
{
    if (out == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "out is NULL");
    *out = NULL;
    if (path == NULL || path[0] == '\0')
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "no path");
    gpstiles_options o = {.struct_size = sizeof o};
    int rc = options != NULL ? take(&o, sizeof o, sizeof o, options, "gpstiles_options", err) : GPSTILES_OK;
    if (rc != GPSTILES_OK)
        return rc;
    if (o.reserved != 0u)
        return fail(err, GPSTILES_ERR_UNSUPPORTED, 0, "gpstiles_options.reserved isn't 0");
    if (o.cache != NULL && o.cache_bytes != 0u)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "either a cache or cache_bytes, not both");
    if (o.known != NULL && leads_to(path, o.known)) {
        atomic_fetch_add(&o.known->users, 1u);
        *out = o.known;
        return GPSTILES_OK;
    }
    if (o.cache != NULL)
        atomic_fetch_add(&o.cache->users, 1u);
    else if ((rc = gpstiles_cache_create(o.cache_bytes != 0u ? o.cache_bytes : (uint64_t)BLKCACHE_DEFAULT_MIB << 20, &o.cache,
                                         err)) != GPSTILES_OK)
        return rc;

    gpstiles_dataset *ds = sys_calloc(1, sizeof *ds);
    if (ds == NULL || threadctx_hold() != 0) {
        free(ds);
        gpstiles_cache_release(o.cache);
        return no_memory(err);
    }
    atomic_store(&ds->users, 1u);
    ds->cache = o.cache;
    struct visit v;
    rc = call_begin(ds, &v, err);
    if (rc == GPSTILES_OK)
        rc = call_end(ds, &v, open_files(ds, path, err));
    if (rc != GPSTILES_OK) {
        dataset_drop(ds);
        return rc;
    }
    *out = ds;
    return GPSTILES_OK;
}

void gpstiles_close(gpstiles_dataset *ds)
{
    if (ds != NULL)
        dataset_drop(ds);
}

static int verify_fail(gpstiles_error *err, enum verify_status st, int system_error, const char *section, const char *message)
{
    if (st == VERIFY_NO_MEMORY)
        return no_memory(err);
    if (st == VERIFY_IO_ERROR)
        return fail(err, GPSTILES_ERR_IO, system_error != 0 ? system_error : EIO, "can't read (%s): %s", section, message);
    if (st == VERIFY_UNKNOWN)
        return fail(err, GPSTILES_ERR_UNSUPPORTED, 0, "can't be checked: %s", message);
    return fail(err, GPSTILES_ERR_CORRUPT, 0, "damaged (%s): %s", section, message);
}

/* What the open file is like now. */
static int look(int fd, struct tilefile_stat_snap *out, gpstiles_error *err)
{
    struct stat st;
    if (sys_fstat(fd, &st) != 0)
        return fail(err, GPSTILES_ERR_IO, errno, "can't read: %s", strerror(errno));
    tilefile_stat_take(&st, out);
    return GPSTILES_OK;
}

static int verify_open(const gpstiles_dataset *ds, gpstiles_error *err)
{
    const char *const other = "the file isn't the one that was opened: something has written into it";
    if (ds->m == NULL) {
        const int fd = gpt2_fd(ds->tf.v2);
        struct tilefile_stat_snap before, after;
        uint64_t fp1, fp2;
        gpt2_header_fingerprint(ds->tf.v2, &fp1, &fp2);
        int rc = look(fd, &before, err);
        for (int tries = 1; rc == GPSTILES_OK; tries++) {
            struct verify_result r;
            tilefile_stat_settle(&before, 1u);
            const enum verify_status st = before.size == ds->tf.size ? tilefile_verify_fd(fd, ds->tf.size, &r) : VERIFY_OK;
            if (st != VERIFY_OK)
                return verify_fail(err, st, r.sys_errno, r.section, r.message);
            if (before.size != ds->tf.size || r.fp1 != fp1 || r.fp2 != fp2)
                return fail(err, GPSTILES_ERR_CORRUPT, 0, "%s", other);
            if ((rc = look(fd, &after, err)) != GPSTILES_OK)
                break;
            const enum tilefile_stat_cmp now = tilefile_stat_compare(&before, &after);
            if (now == TILEFILE_STAT_UNCHANGED)
                break;
            if (now == TILEFILE_STAT_MUTATED || tries == MANIFEST_VERIFY_TRIES)
                return fail(err, GPSTILES_ERR_CORRUPT, 0, "%s", other);
            before = after; /* renamed meanwhile, or written into and its time set back: once more */
        }
        return rc;
    }
    struct manifest *now; /* without the cache, which other threads use meanwhile */
    char why[192] = "";
    if (manifest_reopen(ds->m, &now, why, sizeof why) != 0) {
        const int e = errno;
        return verify_fail(err, e == ENOMEM ? VERIFY_NO_MEMORY : e != 0 ? VERIFY_IO_ERROR : VERIFY_CORRUPT, e, "manifest", why);
    }
    struct manifest_verify_result r;
    const enum verify_status st = manifest_verify(now, &r);
    const int same = now->fp1 == ds->m->fp1 && now->fp2 == ds->m->fp2;
    manifest_close(now);
    if (st != VERIFY_OK)
        return verify_fail(err, st, r.sys_errno, r.section, r.message);
    return same ? GPSTILES_OK : fail(err, GPSTILES_ERR_CORRUPT, 0, "%s", other);
}

int gpstiles_verify(gpstiles_dataset *ds, gpstiles_error *err)
{
    if (ds == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "no dataset");
    struct visit v;
    const int rc = call_begin(ds, &v, err);
    return rc != GPSTILES_OK ? rc : call_end(ds, &v, verify_open(ds, err));
}

int gpstiles_get_info(gpstiles_dataset *ds, gpstiles_info *info, gpstiles_error *err)
{
    if (ds == NULL || info == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, ds == NULL ? "no dataset" : "info is NULL");
    gpstiles_info out;
    memcpy(&out.struct_size, info, sizeof out.struct_size);
    const size_t size =
        out.struct_size == offsetof(gpstiles_info, fingerprint) || out.struct_size == FIRST_INFO ? out.struct_size : sizeof out;
    int rc = take(&out, size, size, info, "gpstiles_info", err);
    if (rc != GPSTILES_OK)
        return rc;
    const struct build_header *h = ds->m != NULL ? &ds->m->header : &ds->tf.header;
    out = (gpstiles_info){.struct_size = (uint32_t)size}; /* so a program with a later header sees what isn't filled in */
    out.points = h->count;
    out.bytes = ds->tf.size;
    for (uint32_t i = 0u; ds->m != NULL && i < ds->m->file_count; i++)
        out.bytes += ds->m->segs[i].file_size;
    out.segments = ds->m != NULL ? ds->m->seg_count : 1u;
    out.generation = ds->m != NULL ? ds->m->generation : 0u;
    if (h->count > 0u) { /* the middles of the units, as in a scan */
        out.west = geo_lon(h->min_x + 0.5);
        out.east = geo_lon(h->max_x + 0.5);
        out.north = geo_lat(h->min_y + 0.5);
        out.south = geo_lat(h->max_y + 0.5);
    }
    if (has_time(ds)) {
        out.has_time = 1u;
        out.time_step = time_step(ds);
        if (ds->m != NULL)
            manifest_time_limits(ds->m, &out.time_min, &out.time_max);
        else
            tilefile_time_limits(&ds->tf, &out.time_min, &out.time_max);
    }
    if (size >= FIRST_INFO) {
        uint64_t fp1, fp2;
        if (ds->m != NULL) {
            fp1 = ds->m->fp1;
            fp2 = ds->m->fp2;
        } else {
            gpt2_header_fingerprint(ds->tf.v2, &fp1, &fp2);
        }
        snprintf(out.fingerprint, sizeof out.fingerprint, "%016" PRIx64 "%016" PRIx64, fp1, fp2);
    }
    const struct columns *const cs = columns_of(ds);
    out.columns = cs != NULL ? cs->n : 0u;
    out.tracks = tracks_of(ds);
    memcpy(info, &out, size);
    return GPSTILES_OK;
}

static const struct column *column_at(const gpstiles_dataset *ds, uint32_t index, gpstiles_error *err)
{
    const struct columns *const cs = columns_of(ds);
    if (cs != NULL && index < cs->n)
        return &cs->c[index];
    (void)fail(err, GPSTILES_ERR_ARGUMENT, 0, "no column %" PRIu32 ": the points have %" PRIu32 " columns of values", index, cs != NULL ? cs->n : 0u);
    return NULL;
}

int gpstiles_get_column(gpstiles_dataset *ds, uint32_t index, gpstiles_column *column, gpstiles_error *err)
{
    if (ds == NULL || column == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, ds == NULL ? "no dataset" : "column is NULL");
    gpstiles_column out;
    const int rc = take(&out, sizeof out, sizeof out, column, "gpstiles_column", err);
    const struct column *const c = rc == GPSTILES_OK ? column_at(ds, index, err) : NULL;
    if (c == NULL)
        return rc == GPSTILES_OK ? GPSTILES_ERR_ARGUMENT : rc;
    out = (gpstiles_column){.struct_size = sizeof out, .kind = c->category ? GPSTILES_NAMES : GPSTILES_NUMBERS, .decimals = c->decimals, .names = c->names};
    memcpy(out.name, c->name, sizeof c->name);
    if (!c->category) {
        out.lowest = c->lowest;
        out.highest = c->lowest + (int64_t)c->most - 1;
    }
    *column = out;
    return GPSTILES_OK;
}

int gpstiles_get_name(gpstiles_dataset *ds, uint32_t index, uint32_t number, const char **name, uint32_t *size, gpstiles_error *err)
{
    if (ds == NULL || name == NULL || size == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, ds == NULL ? "no dataset" : name == NULL ? "name is NULL" : "size is NULL");
    const struct column *const c = column_at(ds, index, err);
    if (c == NULL)
        return GPSTILES_ERR_ARGUMENT;
    if (number == 0u || number > c->names)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "no name %" PRIu32 ": column %s has %" PRIu32, number, c->name, c->names);
    size_t n;
    *name = column_text(c, number, &n);
    *size = (uint32_t)n;
    return GPSTILES_OK;
}

/* ---- Questions ---- */

static int count_points(const gpstiles_dataset *ds, struct rows_where *w, uint64_t *count, gpstiles_error *err)
{
    const struct measure ask = ask_measure(w);
    char why[WHY] = "";
    *count = 0u;
    if (w->values == NULL && w->place == ROWS_ALL && !w->has_time) {
        *count = ds->m != NULL ? ds->m->header.count : ds->tf.header.count;
        return GPSTILES_OK;
    }
    const int st = measure_points(&ds->tf, ds->m, &ask, count, why, sizeof why);
    return st == AREA_OK ? GPSTILES_OK : measure_fail(err, st, &ask, why);
}

int gpstiles_count(gpstiles_dataset *ds, const gpstiles_where *where, uint64_t *count, gpstiles_error *err)
{
    if (ds == NULL || count == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, ds == NULL ? "no dataset" : "count is NULL");
    struct rows_where w;
    struct visit v;
    int rc = take_where(ds, where, &w, err);
    if (rc != GPSTILES_OK || (rc = call_begin(ds, &v, err)) != GPSTILES_OK)
        return rc;
    uint64_t n;
    rc = call_end(ds, &v, count_points(ds, &w, &n, err));
    if (rc == GPSTILES_OK)
        *count = n;
    return rc;
}

/* The questions about how the points lie along time are answered by the time index, which knows nothing of values. */
static int no_conditions(const struct rows_where *w, gpstiles_error *err)
{
    return w->values == NULL ? GPSTILES_OK
                             : fail(err, GPSTILES_ERR_UNSUPPORTED, 0, "not with GPSTILES_WHERE_VALUES: gpstiles_measure_points() counts such points by spans of time");
}

/* What values_sums say of a group, in units of the column's last decimal. */
static gpstiles_sums tell(const struct measured *all, uint32_t group)
{
    const struct values_sums *const s = &all->sums;
    gpstiles_sums out = {.points = s->points[group]};
    if (all->of != NULL && s->with[group] != 0u) { /* a value is stored as one more than it is above the lowest */
        const uint64_t below = (uint64_t)all->of->lowest - 1u, sum = below * s->with[group] + s->sum[group];
        out.with_value = s->with[group];
        memcpy(&out.sum, &sum, sizeof sum);
        if (!all->of->category) { /* else the sum is how many different names there are; their numbers begin with 1 */
            out.least = all->of->lowest + (int64_t)s->least[group] - 1;
            out.most = all->of->lowest + (int64_t)s->most[group] - 1;
        }
    }
    return out;
}

int gpstiles_measure_points(gpstiles_dataset *ds, const gpstiles_where *where, gpstiles_measure *measured, gpstiles_error *err)
{
    if (ds == NULL || measured == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, ds == NULL ? "no dataset" : "measure is NULL");
    gpstiles_measure q;
    struct rows_where w;
    struct visit v;
    int rc = take(&q, sizeof q, sizeof q, measured, "gpstiles_measure", err);
    if (rc != GPSTILES_OK || (rc = take_where(ds, where, &w, err)) != GPSTILES_OK)
        return rc;
    if (q.reserved != 0u)
        return fail(err, GPSTILES_ERR_UNSUPPORTED, 0, "gpstiles_measure.reserved isn't 0");
    if (q.sums == NULL || q.capacity == 0u)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, q.sums == NULL ? "gpstiles_measure.sums is NULL" : "gpstiles_measure.capacity is 0");
    if (((q.of != NULL || q.by != NULL) && (rc = need_values(ds, err)) != GPSTILES_OK) || (q.every != 0u && (rc = need_time(ds, err)) != GPSTILES_OK) ||
        (rc = call_begin(ds, &v, err)) != GPSTILES_OK)
        return rc;
    struct measure ask = ask_measure(&w);
    ask.of = q.of;
    ask.by = q.by;
    ask.every = q.every;
    struct measured all;
    char why[WHY] = "";
    const struct column *const names = q.by != NULL ? columns_named(measure_columns(&ds->tf, ds->m), q.by, strlen(q.by)) : NULL;
    if (names != NULL && names->category && names->names + 1u > q.capacity) /* before all the work */
        return call_end(ds, &v, fail(err, GPSTILES_ERR_ARGUMENT, 0, "gpstiles_measure.capacity is %" PRIu32 ", but there are %" PRIu32 " groups", q.capacity, names->names + 1u));
    const int st = measure(&ds->tf, ds->m, &ask, &all, why, sizeof why);
    if (st != AREA_OK)
        return call_end(ds, &v, measure_fail(err, st, &ask, why));
    if (all.groups > q.capacity) {
        rc = fail(err, GPSTILES_ERR_ARGUMENT, 0, "gpstiles_measure.capacity is %" PRIu32 ", but there are %" PRIu32 " groups", q.capacity, all.groups);
    } else {
        for (uint32_t i = 0u; i < all.groups; i++)
            q.sums[i] = tell(&all, i);
        measured->groups = all.groups;
        measured->begin = all.begin;
    }
    measured_free(&all);
    return call_end(ds, &v, rc);
}

int gpstiles_time_histogram(gpstiles_dataset *ds, const gpstiles_where *where, const int64_t *edges, uint32_t edge_count,
                            uint64_t *counts, gpstiles_error *err)
{
    if (ds == NULL || edges == NULL || counts == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0,
                    ds == NULL      ? "no dataset"
                    : edges == NULL ? "edges is NULL"
                                    : "counts is NULL");
    if (edge_count < 2u || edge_count > 4097u)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "a histogram has 2 to 4,097 edges, not %" PRIu32, edge_count);
    for (uint32_t i = 1u; i < edge_count; i++) {
        if (edges[i] <= edges[i - 1u])
            return fail(err, GPSTILES_ERR_ARGUMENT, 0, "edges[%" PRIu32 "] isn't later than the one before", i);
    }
    struct rows_where w;
    struct visit v;
    int rc = take_where(ds, where, &w, err);
    if (rc != GPSTILES_OK || (rc = need_time(ds, err)) != GPSTILES_OK || (rc = call_begin(ds, &v, err)) != GPSTILES_OK)
        return rc;
    if ((rc = no_conditions(&w, err)) != GPSTILES_OK)
        return call_end(ds, &v, rc);
    uint64_t *n = sys_malloc((edge_count - 1u) * sizeof *n);
    if (n == NULL)
        return call_end(ds, &v, no_memory(err));
    struct rows_set set;
    const char *why;
    enum area_status st = rows_find(&ds->tf, ds->m, &w, &set, &why);
    if (st == AREA_OK)
        st = rows_histogram(&set, edges, edge_count, n);
    rows_free(&set);
    if (st == AREA_OK)
        memcpy(counts, n, (edge_count - 1u) * sizeof *n);
    free(n);
    return call_end(ds, &v, st == AREA_OK ? GPSTILES_OK : area_fail(err, st, why));
}

int gpstiles_time_quantiles(gpstiles_dataset *ds, const gpstiles_where *where, const double *q, uint32_t q_count,
                            int64_t *times, uint64_t *count, gpstiles_error *err)
{
    if (ds == NULL || q == NULL || times == NULL || count == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0,
                    ds == NULL      ? "no dataset"
                    : q == NULL     ? "q is NULL"
                    : times == NULL ? "times is NULL"
                                    : "count is NULL");
    if (q_count == 0u || q_count > ROWS_MAX_SHARES)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "1 to 256 shares, not %" PRIu32, q_count);
    for (uint32_t i = 0u; i < q_count; i++) {
        if (!(q[i] >= 0.0 && q[i] <= 1.0))
            return fail(err, GPSTILES_ERR_ARGUMENT, 0, "q[%" PRIu32 "] isn't from 0 to 1", i);
    }
    struct rows_where w;
    struct visit v;
    int rc = take_where(ds, where, &w, err);
    if (rc != GPSTILES_OK || (rc = need_time(ds, err)) != GPSTILES_OK || (rc = call_begin(ds, &v, err)) != GPSTILES_OK)
        return rc;
    if ((rc = no_conditions(&w, err)) != GPSTILES_OK)
        return call_end(ds, &v, rc);
    struct rows_set set;
    const char *why;
    int64_t t[ROWS_MAX_SHARES];
    uint64_t n = 0u;
    enum area_status st = rows_find(&ds->tf, ds->m, &w, &set, &why);
    if (st == AREA_OK)
        st = rows_quantiles(&set, q, q_count, t, &n);
    rows_free(&set);
    if (st == AREA_OK) {
        *count = n;
        if (n > 0u)
            memcpy(times, t, q_count * sizeof *t);
    }
    return call_end(ds, &v, st == AREA_OK ? GPSTILES_OK : area_fail(err, st, why));
}

static int count_tile(const gpstiles_dataset *ds, const struct measure *ask, uint64_t *counts, int64_t *sums, uint64_t *total,
                      gpstiles_error *err)
{
    int owned = 0, st = AREA_OK;
    uint64_t n = 0u, *c = tilefile_counts_acquire(&owned);
    struct measured numbers = {0};
    char why[WHY] = "";
    if (c == NULL)
        return no_memory(err);
    if (ask->where == NULL && ask->of == NULL && ask->has_time && ask->t0 > ask->t1)
        memset(c, 0, 256u * 256u * sizeof *c);
    else
        st = measure_tile(&ds->tf, ds->m, ask, c, &n, &numbers, why, sizeof why);
    if (st == AREA_OK) {
        memcpy(counts, c, 256u * 256u * sizeof *c);
        *total = n;
        const uint64_t base = sums != NULL ? (uint64_t)measure_base(numbers.of) : 0u;
        for (uint32_t i = 0u; sums != NULL && i < 256u * 256u; i++) {
            const uint64_t sum = base * c[i] + numbers.sums.sum[i];
            memcpy(&sums[i], &sum, sizeof sum);
        }
        measured_free(&numbers);
    }
    tilefile_counts_release(c, owned);
    return st == AREA_OK ? GPSTILES_OK : measure_fail(err, st, ask, why);
}

/* With sums, which has to do with `of`; or both are NULL. */
static int ask_tile(gpstiles_dataset *ds, uint32_t zoom, uint32_t x, uint32_t y, const gpstiles_where *where, const char *of,
                    uint64_t *counts, int64_t *sums, uint64_t *total, gpstiles_error *err)
{
    if (ds == NULL || counts == NULL || total == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0,
                    ds == NULL       ? "no dataset"
                    : counts == NULL ? "counts is NULL"
                                     : "total is NULL");
    if (zoom > GEO_MAX_ZOOM || x >> zoom != 0u || y >> zoom != 0u)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "no such tile: zoom is 0 to 24, x and y are below 2^zoom");
    struct rows_where w;
    struct visit v;
    int rc = take_where(ds, where, &w, err);
    if (rc != GPSTILES_OK || (of != NULL && (rc = need_values(ds, err)) != GPSTILES_OK))
        return rc;
    if (w.place != ROWS_ALL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "a tile is a place already: no box or polygon");
    struct measure ask = ask_measure(&w);
    ask.box = NULL;
    ask.zoom = zoom;
    ask.x = x;
    ask.y = y;
    ask.of = of;
    rc = call_begin(ds, &v, err);
    return rc != GPSTILES_OK ? rc : call_end(ds, &v, count_tile(ds, &ask, counts, sums, total, err));
}

int gpstiles_tile_counts(gpstiles_dataset *ds, uint32_t zoom, uint32_t x, uint32_t y, const gpstiles_where *where,
                         uint64_t *counts, uint64_t *total, gpstiles_error *err)
{
    return ask_tile(ds, zoom, x, y, where, NULL, counts, NULL, total, err);
}

int gpstiles_tile_sums(gpstiles_dataset *ds, uint32_t zoom, uint32_t x, uint32_t y, const gpstiles_where *where, const char *of,
                       uint64_t *counts, int64_t *sums, uint64_t *total, gpstiles_error *err)
{
    if (of == NULL || sums == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, of == NULL ? "of is NULL" : "sums is NULL");
    return ask_tile(ds, zoom, x, y, where, of, counts, sums, total, err);
}

/* ---- Scans ---- */

/* Ends the scan for all handles, unless something else has: gives the reason that counts. */
static int scan_end(struct scan *s, const gpstiles_error *why, gpstiles_error *err)
{
    int no = 0;
    if (atomic_compare_exchange_strong(&s->ending, &no, 1)) {
        s->why = *why;
        atomic_store(&s->ended, why->code);
    }
    while (atomic_load(&s->ended) == 0)
        sched_yield();
    if (err != NULL)
        *err = s->why;
    return s->why.code;
}

static void scan_drop(struct scan *s)
{
    if (atomic_fetch_sub(&s->users, 1u) == 1u) {
        rows_plan_free(&s->plan);
        measure_tracks_end(s->walk);
        threadctx_free(s->ctx);
        pthread_mutex_destroy(&s->turn);
        dataset_drop(s->ds);
        free(s);
    }
}

static gpstiles_scan *new_handle(struct scan *s)
{
    gpstiles_scan *h = sys_calloc(1, sizeof *h);
    if (h != NULL && (h->ctx = threadctx_new()) == NULL) {
        free(h);
        h = NULL;
    }
    if (h != NULL) {
        h->all = s;
        atomic_fetch_add(&s->users, 1u);
    }
    return h;
}

/* Finds the scan's rows by their places. */
static int find_places(struct scan *s, gpstiles_error *err)
{
    const char *why = NULL;
    char text[WHY] = "";
    struct visit v;
    int rc = call_begin(s->ds, &v, err);
    if (rc != GPSTILES_OK)
        return rc;
    enum area_status st = AREA_OK;
    if (s->where.values != NULL && (rc = measure_check(&s->ds->tf, s->ds->m, &s->ask, text, sizeof text)) != AREA_OK)
        rc = measure_fail(err, rc, &s->ask, text);
    if (rc == GPSTILES_OK)
        st = rows_find(&s->ds->tf, s->ds->m, &s->where, &s->plan.set, &why);
    if (rc == GPSTILES_OK && st == AREA_OK)
        st = rows_make_plan(&s->plan);
    if (rc == GPSTILES_OK && st == AREA_OK)
        st = rows_conditions(&s->plan, s->where.values);
    atomic_store(&s->left, s->plan.rows);
    return call_end(s->ds, &v, rc != GPSTILES_OK || st == AREA_OK ? rc : area_fail(err, st, why));
}

/* The next row of tracks to the batch of the handle whose turn it is. Returns 1 when that is full. */
static int to_batch(const struct area_row *row, void *ctx)
{
    const struct scan *const s = ctx;
    const struct columns *const cs = columns_of(s->ds);
    gpstiles_batch *const b = s->batch;
    const uint32_t i = b->rows++;
    if (b->x != NULL)
        b->x[i] = row->x;
    if (b->y != NULL)
        b->y[i] = row->y;
    if (b->lon != NULL)
        b->lon[i] = geo_lon(row->x + 0.5);
    if (b->lat != NULL)
        b->lat[i] = geo_lat(row->y + 0.5);
    if (b->time != NULL)
        b->time[i] = row->time;
    if (b->row != NULL)
        b->row[i] = b->first_row + i;
    for (uint32_t k = 0u; b->values != NULL && k < cs->n; k++) {
        if (b->values[k] != NULL)
            b->values[k][i] = column_number(&cs->c[k], row->values);
    }
    return b->rows == b->capacity;
}

/* Begins a walk along the dataset's tracks. */
static int find_tracks(struct scan *s, uint64_t every, gpstiles_error *err)
{
    char text[WHY] = "";
    uint64_t rows = 0u;
    struct visit v;
    if (tracks_of(s->ds) == 0u)
        return fail(err, GPSTILES_ERR_NO_TRACKS, 0, "the points have no tracks: gpstiles build makes them with --tracks CATEGORY");
    struct threadctx *const t = threadctx_new();
    int rc = enter(&v, t, err);
    if (rc != GPSTILES_OK)
        return rc;
    s->ctx = t;
    s->list = (struct measure_list){.values = 1, .tracks = 1, .every = every, .limit = UINT64_MAX, .row = to_batch, .ctx = s};
    int st = AREA_LIMIT;
    if (s->ask.poly == NULL)
        st = measure_tracks_begin(&s->ds->tf, s->ds->m, &s->ask, &s->list, &s->walk, &rows, text, sizeof text);
    if (st == AREA_LIMIT) { /* that is what it can take at most. What it takes shows when all is gone through once; after that it can't be refused any more */
        uint64_t points;
        s->list.values = 0;
        s->list.row = NULL;
        st = measure_rows(&s->ds->tf, s->ds->m, &s->ask, &s->list, &rows, text, sizeof text);
        s->list.values = 1;
        s->list.row = to_batch;
        s->ask.most = UINT64_MAX;
        if (st == AREA_OK)
            st = measure_tracks_begin(&s->ds->tf, s->ds->m, &s->ask, &s->list, &s->walk, &points, text, sizeof text);
    }
    atomic_store(&s->left, rows);
    if (st == AREA_LIMIT)
        rc = area_fail(err, AREA_LIMIT, "the tracks need more work than allowed: a higher effort allows more, and fewer names need less");
    else if (st != AREA_OK)
        rc = measure_fail(err, st, &s->ask, text);
    (void)leave(&v);
    return rc;
}

static int open_scan(gpstiles_dataset *ds, const gpstiles_where *where, int tracks, uint64_t every, gpstiles_scan **out, uint64_t *rows_at_most, gpstiles_error *err)
{
    if (out == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "out is NULL");
    *out = NULL;
    if (ds == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "no dataset");
    struct scan *const s = sys_calloc(1, sizeof *s);
    if (s == NULL || pthread_mutex_init(&s->turn, NULL) != 0) {
        free(s);
        return no_memory(err);
    }
    atomic_fetch_add(&ds->users, 1u);
    s->ds = ds;
    atomic_store(&s->users, 1u);
    int rc = take_where(ds, where, &s->where, err);
    s->ask = ask_measure(&s->where);
    if (rc == GPSTILES_OK)
        rc = tracks ? find_tracks(s, every, err) : find_places(s, err);
    s->ask.where = s->where.values = NULL; /* the caller's */
    gpstiles_scan *const h = rc == GPSTILES_OK ? new_handle(s) : NULL;
    if (rc == GPSTILES_OK && h == NULL)
        rc = no_memory(err);
    if (rc == GPSTILES_OK && rows_at_most != NULL)
        *rows_at_most = atomic_load(&s->left);
    scan_drop(s);
    *out = h;
    return rc;
}

int gpstiles_scan_open(gpstiles_dataset *ds, const gpstiles_where *where, gpstiles_scan **out, uint64_t *rows_at_most,
                       gpstiles_error *err)
{
    return open_scan(ds, where, 0, 0u, out, rows_at_most, err);
}

int gpstiles_scan_tracks(gpstiles_dataset *ds, const gpstiles_where *where, uint64_t every, gpstiles_scan **out, uint64_t *rows_at_most,
                         gpstiles_error *err)
{
    return open_scan(ds, where, 1, every, out, rows_at_most, err);
}

int gpstiles_scan_fork(gpstiles_scan *scan, gpstiles_scan **out, gpstiles_error *err)
{
    if (out == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "out is NULL");
    *out = NULL;
    if (scan == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "no scan");
    *out = new_handle(scan->all);
    return *out != NULL ? GPSTILES_OK : no_memory(err);
}

static uint32_t value_columns(const gpstiles_scan *h)
{
    const struct columns *const cs = lib_columns(h);
    return cs != NULL ? cs->n : 0u;
}

/* Whether a batch wants to know where the points are. If not, they aren't read: count(*) and "how many each hour" are fast. */
static int wants_places(const gpstiles_batch *b)
{
    return b->x != NULL || b->y != NULL || b->lon != NULL || b->lat != NULL;
}

/* The next n rows of the block to the program's columns. */
static void give(gpstiles_scan *h, gpstiles_batch *b, uint32_t n)
{
    const struct rows_chunk *c = &h->all->plan.chunk[h->chunk - 1u];
    const struct rows_file *f = &h->all->plan.set.file[c->file];
    const uint64_t row = f->before + c->at; /* the chunk's first one */
    const uint32_t at = b->rows;
    if (at == 0u)
        b->first_row = row + h->block.place[h->at];
    for (uint32_t i = 0u; b->row != NULL && i < n; i++)
        b->row[at + i] = row + h->block.place[h->at + i];
    uint32_t x[FOR64_SUPER], y[FOR64_SUPER];
    for (uint32_t i = 0u; wants_places(b) && i < n; i++)
        geo_split(h->block.key[h->at + i], &x[i], &y[i]);
    if (b->x != NULL)
        memcpy(b->x + at, x, n * sizeof *x);
    if (b->y != NULL)
        memcpy(b->y + at, y, n * sizeof *y);
    for (uint32_t i = 0u; b->lon != NULL && i < n; i++)
        b->lon[at + i] = geo_lon(x[i] + 0.5);
    for (uint32_t i = 0u; b->lat != NULL && i < n; i++)
        b->lat[at + i] = geo_lat(y[i] + 0.5);
    for (uint32_t k = 0u; b->values != NULL && k < value_columns(h); k++) {
        if (b->values[k] != NULL)
            rows_numbers(f, k, h->value + h->at, n, b->values[k] + at);
    }
    if (b->time != NULL) {
        const struct wm_params *p = wm_get_params(tilefile_wm(f->tf));
        for (uint32_t i = 0u; i < n; i++)
            b->time[at + i] = (int64_t)((uint64_t)p->t_epoch + (uint64_t)h->block.bucket[h->at + i] * p->t_step + h->block.second[h->at + i]);
    }
    h->at += n;
    h->left -= n;
    b->rows += n;
}

/* The columns of values that a batch wants: bit i for the dataset's column i. */
static uint32_t wants_values(const gpstiles_scan *h, const gpstiles_batch *b)
{
    uint32_t want = 0u;
    for (uint32_t i = 0u; b->values != NULL && i < value_columns(h); i++)
        want |= b->values[i] != NULL ? 1u << i : 0u;
    return want;
}

/* Reads the chunk before h->chunk, and first the times of the rest of its piece if they are needed. */
static enum area_status read_chunk(gpstiles_scan *h, int want_time, int want_places, uint32_t want_values)
{
    const struct rows_plan *p = &h->all->plan;
    const size_t i = h->chunk - 1u;
    if (p->where != NULL) { /* most of the work is saved where no row meets the conditions */
        int any = 0;
        const enum area_status st = rows_meet(&h->reader, p, i, &any);
        if (st != AREA_OK || !any)
            return st;
    }
    const enum when need = want_time ? WHEN_EXACT : p->set.file[p->chunk[i].file].in.active ? WHEN_INSIDE : WHEN_UNKNOWN;
    if (h->known < need) {
        if (h->when == NULL && (h->when = sys_malloc((p->set.file[0].seconds ? 2u : 1u) * ROWS_PIECE * sizeof *h->when)) == NULL)
            return AREA_NO_MEMORY;
        const enum area_status st = rows_times(p, i, h->end, want_time, h->when);
        if (st != AREA_OK)
            return st;
        h->known = need;
        h->row = 0u;
    }
    enum area_status st = rows_read(p, i, h->known != WHEN_UNKNOWN ? h->when + h->row : NULL, want_places, &h->block);
    if (st == AREA_OK && p->where != NULL)
        rows_keep(&h->reader, &h->block);
    h->have = want_values;
    if (st != AREA_OK || want_values == 0u)
        return st;
    if (h->value == NULL && (h->value = sys_malloc(FOR64_SUPER * sizeof *h->value)) == NULL)
        return AREA_NO_MEMORY;
    return rows_values(&h->reader, p, i, want_values, &h->block, h->value);
}

static int scan_fill(gpstiles_scan *h, gpstiles_batch *b, gpstiles_error *err)
{
    struct scan *s = h->all;
    const uint32_t want = wants_values(h, b);
    while (b->rows < b->capacity) {
        if (atomic_load(&s->ended) != 0)
            return scan_end(s, NULL, err); /* gives the reason that is there */
        if (h->at == h->block.n) {
            if (h->chunk == h->end) {
                if (b->rows > 0u) /* a batch has rows of one piece, so that no other handle has any between them */
                    break;
                const size_t i = atomic_fetch_add(&s->next, 1u);
                if (i >= s->plan.pieces) {
                    atomic_fetch_sub(&s->next, 1u);
                    return GPSTILES_DONE;
                }
                h->chunk = s->plan.piece[i];
                h->end = s->plan.piece[i + 1u];
                for (size_t c = h->chunk; c < h->end; c++)
                    h->left += s->plan.chunk[c].hits;
                atomic_fetch_sub(&s->left, h->left);
                h->row = 0u;
                h->known = WHEN_UNKNOWN;
            } else {
                h->row += s->plan.chunk[h->chunk - 1u].n;
            }
            h->at = h->block.n = 0u;
            h->left -= s->plan.chunk[h->chunk++].hits; /* and its rows are added when they are here */
        } else if ((b->time == NULL || h->known == WHEN_EXACT) && (h->block.keys || !wants_places(b)) && (want & ~h->have) == 0u) {
            const uint32_t left = h->block.n - h->at, room = b->capacity - b->rows, n = left < room ? left : room;
            give(h, b, n);
            continue;
        } /* else the block is there, but not its times, places or values: once more */
        const uint32_t before = h->block.n;
        const enum area_status st = read_chunk(h, b->time != NULL, wants_places(b), want);
        h->left += h->block.n - before;
        if (st != AREA_OK) {
            gpstiles_error why;
            (void)area_fail(&why, st, NULL);
            return scan_end(s, &why, err);
        }
    }
    return GPSTILES_OK;
}

/* The next rows of tracks, for the handle whose turn it is. */
static int tracks_fill(struct scan *s, gpstiles_batch *b, gpstiles_error *err)
{
    int over = 0;
    s->batch = b;
    b->first_row = s->given;
    while (b->rows < b->capacity && !over) {
        if (atomic_load(&s->ended) != 0)
            return scan_end(s, NULL, err);
        const enum area_status st = measure_tracks_next(s->walk, &over);
        if (st != AREA_OK) {
            gpstiles_error why;
            (void)area_fail(&why, st, NULL);
            return scan_end(s, &why, err);
        }
    }
    s->given += b->rows;
    const uint64_t left = atomic_load(&s->left); /* with "every" and in damaged files it can be anything */
    atomic_store(&s->left, over || left < b->rows ? 0u : left - b->rows);
    return b->rows > 0u ? GPSTILES_OK : GPSTILES_DONE;
}

int gpstiles_scan_next(gpstiles_scan *scan, gpstiles_batch *batch, gpstiles_error *err)
{
    if (scan == NULL || batch == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, scan == NULL ? "no scan" : "batch is NULL");
    gpstiles_batch b;
    int rc = take(&b, sizeof b, FIRST_BATCH, batch, "gpstiles_batch", err);
    if (rc != GPSTILES_OK)
        return rc;
    if (b.reserved != 0u)
        return fail(err, GPSTILES_ERR_UNSUPPORTED, 0, "gpstiles_batch.reserved isn't 0");
    if (b.capacity == 0u)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "gpstiles_batch.capacity is 0");
    if (b.time != NULL && (rc = need_time(scan->all->ds, err)) != GPSTILES_OK)
        return rc;
    struct scan *const s = scan->all;
    struct visit v = {.own = s->walk != NULL ? s->ctx : scan->ctx};
    b.rows = 0u;
    if (s->walk != NULL)
        pthread_mutex_lock(&s->turn);
    if (threadctx_swap(v.own, &v.before) != 0) {
        rc = lib_scan_no_memory(scan, err);
    } else {
        v.own->last_error[0] = '\0';
        rc = s->walk != NULL ? tracks_fill(s, &b, err) : scan_fill(scan, &b, err);
        (void)leave(&v);
    }
    if (s->walk != NULL)
        pthread_mutex_unlock(&s->turn);
    if (rc == GPSTILES_OK || rc == GPSTILES_DONE)
        batch->rows = b.rows;
    if (rc == GPSTILES_OK)
        batch->first_row = b.first_row;
    return rc;
}

static void cancel(struct scan *s)
{
    gpstiles_error why;
    (void)fail(&why, GPSTILES_ERR_CANCELLED, 0, "the scan was cancelled");
    (void)scan_end(s, &why, NULL);
}

void gpstiles_scan_cancel(gpstiles_scan *scan)
{
    if (scan != NULL)
        cancel(scan->all);
}

uint32_t lib_time_step(const gpstiles_scan *scan)
{
    return has_time(scan->all->ds) ? time_step(scan->all->ds) : 0u;
}

const struct columns *lib_columns(const gpstiles_scan *scan)
{
    return columns_of(scan->all->ds);
}

int lib_rows_left(const gpstiles_scan *scan, uint64_t *most, gpstiles_error *err)
{
    struct scan *s = scan->all;
    if (atomic_load(&s->ended) != 0)
        return scan_end(s, NULL, err);
    *most = scan->left + atomic_load(&s->left); /* rows_read() gives as many as were planned, or an error, but conditions let fewer through */
    return GPSTILES_OK;
}

int lib_scan_no_memory(gpstiles_scan *scan, gpstiles_error *err)
{
    gpstiles_error why;
    (void)no_memory(&why);
    return scan_end(scan->all, &why, err);
}

void gpstiles_scan_close(gpstiles_scan *scan)
{
    if (scan == NULL)
        return;
    if (scan->chunk < scan->end || scan->at < scan->block.n)
        cancel(scan->all);
    rows_reader_end(&scan->reader); /* while the dataset is there */
    threadctx_free(scan->ctx);
    scan_drop(scan->all);
    free(scan->when);
    free(scan->value);
    free(scan);
}
