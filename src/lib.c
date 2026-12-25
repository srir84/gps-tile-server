/* lib.c: the functions of include/gpstiles.h (step 43). Checks what the program hands over, asks the same code as the
 * server, and lends each call a context (threadctx.h), so that nothing stays behind in the program's threads. */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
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
#include "rows.h"
#include "sys.h"
#include "threadctx.h"
#include "verify.h"
#include "version.h"
#include "wm.h"

#define CONTEXTS 8u /* that a dataset keeps for the next calls */

/* Part of the ABI: programs were built with these. */
_Static_assert(sizeof(gpstiles_error) == 256 && sizeof(gpstiles_options) == 32 && sizeof(gpstiles_info) == 128 &&
                   sizeof(gpstiles_where) == 72 && sizeof(gpstiles_batch) == 72,
               "a struct of the header has another size than in ABI 1");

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
    uint16_t *when;           /* ROWS_PIECE buckets, once a piece has needed them */
    struct rows_block block;  /* chunk - 1 */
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

/* For the functions of tilefile.h and manifest.h that return -1 (arguments), -2 (memory), -3 (damaged) or -4 (I/O). */
static int tile_fail(gpstiles_error *err, int rc)
{
    return area_fail(err, rc == -2 ? AREA_NO_MEMORY : rc == -4 ? AREA_IO_ERROR : AREA_DATA_ERROR, NULL);
}

/* ---- What the program hands over ---- */

/* Copies a struct of the program, whose first member is its struct_size, into *out: `known` bytes here, but the program may
 * have been built with a later header, or an earlier one. */
static int take(void *out, size_t known, const void *in, const char *name, gpstiles_error *err)
{
    uint32_t size;
    memcpy(&size, in, sizeof size);
    if (size < known || size > 4096u) /* no struct has grown yet: the first header's are the shortest */
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "%s.struct_size is %" PRIu32 ": set it to sizeof(%s)", name, size, name);
    for (size_t i = known; i < size; i++) {
        if (((const unsigned char *)in)[i] != 0u)
            return fail(err, GPSTILES_ERR_UNSUPPORTED, 0, "%s asks for something that only a newer libgpstiles knows", name);
    }
    memcpy(out, in, known);
    return GPSTILES_OK;
}

static int has_time(const gpstiles_dataset *ds)
{
    return ds->m != NULL || tilefile_has_time(&ds->tf);
}

static int need_time(const gpstiles_dataset *ds, gpstiles_error *err)
{
    return has_time(ds) ? GPSTILES_OK : fail(err, GPSTILES_ERR_NO_TIME, 0, "the points have no times");
}

static int take_where(const gpstiles_dataset *ds, const gpstiles_where *in, struct rows_where *w, gpstiles_error *err)
{
    memset(w, 0, sizeof *w);
    if (in == NULL)
        return GPSTILES_OK;
    gpstiles_where q;
    int rc = take(&q, sizeof q, in, "gpstiles_where", err);
    if (rc != GPSTILES_OK)
        return rc;
    if ((q.use & ~(uint32_t)(GPSTILES_WHERE_BBOX | GPSTILES_WHERE_POLYGON | GPSTILES_WHERE_TIME)) != 0u)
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
        return need_time(ds, err);
    }
    return GPSTILES_OK;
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
    int rc = options != NULL ? take(&o, sizeof o, options, "gpstiles_options", err) : GPSTILES_OK;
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
    const size_t size = out.struct_size == offsetof(gpstiles_info, fingerprint) ? out.struct_size : sizeof out;
    int rc = take(&out, size, info, "gpstiles_info", err);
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
        uint32_t bits;
        out.has_time = 1u;
        if ((ds->m != NULL ? manifest_time_info(ds->m, &out.time_min, &out.time_max, &out.time_step, &bits)
                           : tilefile_time_info(&ds->tf, &out.time_min, &out.time_max, &out.time_step, &bits)) != 0)
            return fail(err, GPSTILES_ERR_CORRUPT, 0, "damaged: no time range");
        struct gpt2_epoch_slot slot;
        if (ds->m == NULL && tilefile_epoch_slot_info(&ds->tf, &slot)) /* its time index begins before its first point */
            out.time_min = slot.t_data_min_q;
    }
    if (size == sizeof out) {
        uint64_t fp1, fp2;
        if (ds->m != NULL) {
            fp1 = ds->m->fp1;
            fp2 = ds->m->fp2;
        } else {
            gpt2_header_fingerprint(ds->tf.v2, &fp1, &fp2);
        }
        snprintf(out.fingerprint, sizeof out.fingerprint, "%016" PRIx64 "%016" PRIx64, fp1, fp2);
    }
    memcpy(info, &out, size);
    return GPSTILES_OK;
}

/* ---- Questions ---- */

static int count_points(const gpstiles_dataset *ds, struct rows_where *w, uint64_t *count, gpstiles_error *err)
{
    *count = 0u;
    if (w->has_time && w->t0 > w->t1)
        return GPSTILES_OK;
    if (w->place == ROWS_POLYGON) {
        const struct area_poly_request q = {.has_time = w->has_time, .t0 = w->t0, .t1 = w->t1, .effort = w->effort};
        const char *why = NULL;
        enum area_status st;
        if (ds->m != NULL) {
            struct manifest_poly_result r;
            st = manifest_poly_query_limits(ds->m, &w->poly, &q, NULL, &r, &why);
            *count = r.total;
        } else {
            struct area_poly_result r;
            st = area_poly_query_limits(&ds->tf, &w->poly, &q, NULL, &r, &why);
            *count = r.total;
        }
        return st == AREA_OK ? GPSTILES_OK : area_fail(err, st, st != AREA_LIMIT ? why : NULL); /* not in the server's words */
    }
    if (w->place == ROWS_ALL && !w->has_time) {
        *count = ds->m != NULL ? ds->m->header.count : ds->tf.header.count;
        return GPSTILES_OK;
    }
    if (w->place == ROWS_ALL)
        w->box = (struct area_box){
            .x1 = UINT32_MAX, .y1 = UINT32_MAX, .west = -180.0, .south = -GEO_MAX_LAT, .east = 180.0, .north = GEO_MAX_LAT};
    const int st = ds->m != NULL ? manifest_area_count(ds->m, &w->box, w->has_time, w->t0, w->t1, count)
                   : w->has_time ? area_count_checked_time(&ds->tf, &w->box, w->t0, w->t1, count, NULL)
                                 : area_count_checked(&ds->tf, &w->box, count, NULL);
    return st == AREA_OK ? GPSTILES_OK : area_fail(err, (enum area_status)st, NULL);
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

static int count_tile(const gpstiles_dataset *ds, uint32_t zoom, uint32_t x, uint32_t y, const struct rows_where *w,
                      uint64_t *counts, uint64_t *total, gpstiles_error *err)
{
    int owned = 0, rc = 0;
    uint64_t n = 0u, *c = tilefile_counts_acquire(&owned);
    if (c == NULL)
        return no_memory(err);
    if (w->has_time && w->t0 > w->t1)
        memset(c, 0, 256u * 256u * sizeof *c);
    else if (ds->m != NULL)
        rc = w->has_time ? manifest_tile_counts_time(ds->m, zoom, x, y, w->t0, w->t1, c, &n)
                         : manifest_tile_counts(ds->m, zoom, x, y, c, &n);
    else
        rc = w->has_time ? tilefile_tile_counts_time(&ds->tf, zoom, x, y, w->t0, w->t1, c, &n)
                         : tilefile_tile_counts_v2(&ds->tf, zoom, x, y, c, &n);
    if (rc == 0) {
        memcpy(counts, c, 256u * 256u * sizeof *c);
        *total = n;
    }
    tilefile_counts_release(c, owned);
    return rc == 0 ? GPSTILES_OK : tile_fail(err, rc);
}

int gpstiles_tile_counts(gpstiles_dataset *ds, uint32_t zoom, uint32_t x, uint32_t y, const gpstiles_where *where,
                         uint64_t *counts, uint64_t *total, gpstiles_error *err)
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
    if (rc != GPSTILES_OK)
        return rc;
    if (w.place != ROWS_ALL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "a tile is a place already: no box or polygon");
    rc = call_begin(ds, &v, err);
    return rc != GPSTILES_OK ? rc : call_end(ds, &v, count_tile(ds, zoom, x, y, &w, counts, total, err));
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

int gpstiles_scan_open(gpstiles_dataset *ds, const gpstiles_where *where, gpstiles_scan **out, uint64_t *rows_at_most,
                       gpstiles_error *err)
{
    if (out == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "out is NULL");
    *out = NULL;
    if (ds == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "no dataset");
    struct rows_where w;
    struct visit v;
    int rc = take_where(ds, where, &w, err);
    if (rc != GPSTILES_OK || (rc = call_begin(ds, &v, err)) != GPSTILES_OK)
        return rc;
    struct scan *s = sys_calloc(1, sizeof *s);
    if (s == NULL)
        return call_end(ds, &v, no_memory(err));
    atomic_fetch_add(&ds->users, 1u);
    s->ds = ds;
    atomic_store(&s->users, 1u);
    const char *why;
    enum area_status st = rows_find(&ds->tf, ds->m, &w, &s->plan.set, &why);
    if (st == AREA_OK)
        st = rows_make_plan(&s->plan);
    rc = call_end(ds, &v, st == AREA_OK ? GPSTILES_OK : area_fail(err, st, why));
    gpstiles_scan *h = rc == GPSTILES_OK ? new_handle(s) : NULL;
    if (rc == GPSTILES_OK && h == NULL)
        rc = no_memory(err);
    atomic_store(&s->left, s->plan.rows);
    if (rc == GPSTILES_OK && rows_at_most != NULL)
        *rows_at_most = s->plan.rows;
    scan_drop(s);
    *out = h;
    return rc;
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
    if (b->time != NULL) {
        const struct wm_params *p = wm_get_params(tilefile_wm(f->tf));
        for (uint32_t i = 0u; i < n; i++)
            b->time[at + i] = (int64_t)((uint64_t)p->t_epoch + (uint64_t)h->block.bucket[h->at + i] * p->t_step);
    }
    h->at += n;
    h->left -= n;
    b->rows += n;
}

/* Reads the chunk before h->chunk, and first the times of the rest of its piece if they are needed. */
static enum area_status read_chunk(gpstiles_scan *h, int want_time, int want_places)
{
    const struct rows_plan *p = &h->all->plan;
    const size_t i = h->chunk - 1u;
    const enum when need = want_time ? WHEN_EXACT : p->set.file[p->chunk[i].file].by_time ? WHEN_INSIDE : WHEN_UNKNOWN;
    if (h->known < need) {
        if (h->when == NULL && (h->when = sys_malloc(ROWS_PIECE * sizeof *h->when)) == NULL)
            return AREA_NO_MEMORY;
        const enum area_status st = rows_times(p, i, h->end, want_time, h->when);
        if (st != AREA_OK)
            return st;
        h->known = need;
        h->row = 0u;
    }
    return rows_read(p, i, h->known != WHEN_UNKNOWN ? h->when + h->row : NULL, want_places, &h->block);
}

static int scan_fill(gpstiles_scan *h, gpstiles_batch *b, gpstiles_error *err)
{
    struct scan *s = h->all;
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
            h->chunk++;
        } else if ((b->time == NULL || h->known == WHEN_EXACT) && (h->block.keys || !wants_places(b))) {
            const uint32_t left = h->block.n - h->at, room = b->capacity - b->rows, n = left < room ? left : room;
            give(h, b, n);
            continue;
        } /* else the block is there, but not its times or places: once more */
        const enum area_status st = read_chunk(h, b->time != NULL, wants_places(b));
        if (st != AREA_OK) {
            gpstiles_error why;
            (void)area_fail(&why, st, NULL);
            return scan_end(s, &why, err);
        }
    }
    return GPSTILES_OK;
}

int gpstiles_scan_next(gpstiles_scan *scan, gpstiles_batch *batch, gpstiles_error *err)
{
    if (scan == NULL || batch == NULL)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, scan == NULL ? "no scan" : "batch is NULL");
    gpstiles_batch b;
    int rc = take(&b, sizeof b, batch, "gpstiles_batch", err);
    if (rc != GPSTILES_OK)
        return rc;
    if (b.reserved != 0u)
        return fail(err, GPSTILES_ERR_UNSUPPORTED, 0, "gpstiles_batch.reserved isn't 0");
    if (b.capacity == 0u)
        return fail(err, GPSTILES_ERR_ARGUMENT, 0, "gpstiles_batch.capacity is 0");
    if (b.time != NULL && (rc = need_time(scan->all->ds, err)) != GPSTILES_OK)
        return rc;
    struct visit v = {.own = scan->ctx};
    if (threadctx_swap(scan->ctx, &v.before) != 0)
        return lib_scan_no_memory(scan, err);
    scan->ctx->last_error[0] = '\0';
    b.rows = 0u;
    rc = scan_fill(scan, &b, err);
    (void)leave(&v);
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
    const gpstiles_dataset *ds = scan->all->ds;
    return !has_time(ds) ? 0u : ds->m != NULL ? ds->m->grid_step : wm_get_params(tilefile_wm(&ds->tf))->t_step;
}

int lib_rows_left(const gpstiles_scan *scan, uint64_t *most, gpstiles_error *err)
{
    struct scan *s = scan->all;
    if (atomic_load(&s->ended) != 0)
        return scan_end(s, NULL, err);
    *most = scan->left + atomic_load(&s->left); /* rows_read() gives as many as were planned, or an error */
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
    threadctx_free(scan->ctx);
    scan_drop(scan->all);
    free(scan->when);
    free(scan);
}
