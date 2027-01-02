/* gpsw.c: what the browser reader's WebAssembly module can do (step 36, DESIGN §9.6): open files that the host reads for it, and answer requests
 * about them as the web server does, with the same code (src/route.c, src/answer.c). The host is wasm/worker.js. */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "answer.h"
#include "area.h"
#include "build.h"
#include "cache.h"
#include "countswire.h"
#include "csv.h"
#include "gpt2.h"
#include "manifest.h"
#include "measure.h"
#include "pixels.h"
#include "remote_set.h"
#include "render.h"
#include "route.h"
#include "sys.h"
#include "tilefile.h"
#include "verify.h"
#include "ztable.h"

#define GPSW_OK 0
#define GPSW_E_BAD_ARG -1
#define GPSW_E_NOMEM -2
#define GPSW_E_CORRUPT -3
#define GPSW_E_IO -4

#define GPSW_V1_MAX_BYTES (512u * 1024u * 1024u)
#define GPSW_READ_CHUNK (16u * 1024u * 1024u)
#define GPSW_CACHE_MIB 64u
#define GPSW_MAX_CSV_BYTES (128u * 1024u * 1024u)

/* A set of zones: a table for each of the dataset's files with points. */
struct zone_set {
    struct zone_set *next; /* in the order of their names */
    char name[33];
    struct remote_set *remote; /* they lie on a server */
    uint64_t run;              /* 0, or the only run in which it can be asked, because something of it was missing or wrong */
    uint32_t files;
    struct ztable *table[MANIFEST_MAX_SEGMENTS];
};

struct gpsw_ds {
    struct dataset d; /* as a request names it */
    struct source src;
    unsigned char *v1_buf;  /* all of a .gpt */
    struct zone_set *zones; /* those that are open */
    int corrupt, mutated;
};

static unsigned char *g_out_buf = NULL;
static uint32_t g_out_len = 0u;
static uint64_t g_out_u64[4] = {0, 0, 0, 0};
static char g_last_err[ANSWER_WHY] = "";
static uint64_t render_fp1, render_fp2; /* server_render_fingerprint(), once it is known */

static void set_err(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_last_err, sizeof g_last_err, fmt, ap);
    va_end(ap);
}

static void clear_out(void)
{
    free(g_out_buf);
    g_out_buf = NULL;
    g_out_len = 0u;
    memset(g_out_u64, 0, sizeof g_out_u64);
}

static int render_known(void)
{
    if ((render_fp1 | render_fp2) != 0u || server_render_fingerprint(&render_fp1, &render_fp2) == 0)
        return 1;
    set_err("out of memory computing render fingerprint");
    return 0;
}

static int commit_text(struct text *t)
{
    if (t->failed || t->data == NULL || t->length > (size_t)UINT32_MAX) {
        free(t->data);
        t->data = NULL;
        set_err("out of memory");
        return GPSW_E_NOMEM;
    }
    g_out_buf = (unsigned char *)t->data;
    g_out_len = (uint32_t)t->length;
    t->data = NULL;
    return GPSW_OK;
}

static int valid_id(const char *s)
{
    return s != NULL && server_valid_id(s);
}

void gpsw_remote_begin(void);

/* Every question starts here. A run for a dataset on a server can end anywhere, for example because the page doesn't want the
 * answer any more. What it has noted by then isn't about any other dataset. */
static void start(const struct gpsw_ds *ds)
{
    clear_out();
    if (ds == NULL || ds->src.remote == NULL)
        gpsw_remote_begin();
}

static int read_exact_handle(int handle, unsigned char *dst, size_t len, uint64_t off)
{
    if (off > (uint64_t)INT64_MAX || (uint64_t)len > (uint64_t)INT64_MAX - off) {
        errno = EINVAL;
        return -1;
    }
    size_t done = 0u;
    while (done < len) {
        size_t chunk = len - done;
        if (chunk > GPSW_READ_CHUNK)
            chunk = GPSW_READ_CHUNK;
        ssize_t got = sys_pread(handle, dst + done, chunk, (off_t)(off + done));
        if (got < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (got == 0 || (size_t)got > chunk) {
            errno = EIO;
            return -2;
        }
        done += (size_t)got;
    }
    return 0;
}

/* ---- Exported WASM API ---- */

void *gpsw_alloc(uint32_t size)
{
    return malloc(size == 0u ? 1u : (size_t)size);
}

void gpsw_free(void *ptr)
{
    free(ptr);
}

const unsigned char *gpsw_out_ptr(void)
{
    return g_out_buf;
}

uint32_t gpsw_out_len(void)
{
    return g_out_len;
}

uint64_t gpsw_out_u64(int idx)
{
    return (idx >= 0 && idx < 4) ? g_out_u64[idx] : 0u;
}

void gpsw_out_clear(void)
{
    clear_out();
}

const char *gpsw_last_error(void)
{
    return g_last_err;
}

const char *gpsw_zlib_version(void)
{
    return zlibVersion();
}

static struct gpsw_ds *new_ds(const char *id)
{
    struct gpsw_ds *ds = calloc(1, sizeof *ds);
    if (ds == NULL) {
        set_err("out of memory");
    } else {
        snprintf(ds->d.id, sizeof ds->d.id, "%s", id);
        ds->src = (struct source){.id = ds->d.id, .file = &ds->d.file, .render_fp1 = render_fp1, .render_fp2 = render_fp2};
    }
    return ds;
}

/* Checked pieces of all datasets, never made-up ones: a question goes through the same ones many times, and each of its runs does.
 * Without room for it, everything is only slower. */
static struct blkcache *cache;

static struct gpsw_ds *with_cache(struct gpsw_ds *ds)
{
    if (cache == NULL)
        cache = blkcache_new(GPSW_CACHE_MIB);
    if (ds->src.man != NULL)
        manifest_set_cache(ds->src.man, cache);
    else
        tilefile_set_cache(&ds->d.file, cache);
    return ds;
}

static struct gpsw_ds *open_v2(int handle, uint64_t size, const char *id)
{
    struct gpsw_ds *ds = new_ds(id);
    if (ds == NULL)
        return NULL;
    if (tilefile_open_v2_fd(handle, size, NULL, &ds->d.file) != TILEFILE_OK) {
        const char *det = tilefile_last_error();
        set_err("%s", det[0] != '\0' ? det : "invalid .gpt2 file");
        free(ds);
        return NULL;
    }
    source_version(&ds->src);
    return with_cache(ds);
}

struct gpsw_ds *gpsw_open(int handle, uint64_t size, const char *id, int kind)
{
    start(NULL);
    tilefile_clear_error();
    if (handle < 0 || !valid_id(id) || kind < 0 || kind > 2) {
        set_err("invalid open arguments");
        return NULL;
    }
    if (!render_known())
        return NULL;
    unsigned char probe[8];
    memset(probe, 0, sizeof probe);
    size_t want_probe = size < 8u ? (size_t)size : 8u;
    if (want_probe > 0u) {
        int prc = read_exact_handle(handle, probe, want_probe, 0u);
        if (prc != 0) {
            set_err(prc == -2 ? "unexpected EOF reading magic" : "read error reading magic");
            return NULL;
        }
    }

    if (want_probe == 8u && memcmp(probe, GPT2_MAGIC, 8u) == 0) {
        if (kind == 1) {
            set_err("expected v1 .gpt, got v2 .gpt2");
            return NULL;
        }
        return open_v2(handle, size, id);
    }

    if (want_probe < 8u || memcmp(probe, BUILD_MAGIC, 8u) != 0) {
        set_err("not a .gpt or .gpt2 file");
        return NULL;
    }
    if (kind == 2) {
        set_err("expected v2 .gpt2, got v1 .gpt");
        return NULL;
    }
    if (size > GPSW_V1_MAX_BYTES) {
        set_err("v1 .gpt exceeds 512 MiB browser limit; convert to .gpt2");
        return NULL;
    }
    struct gpsw_ds *ds = new_ds(id);
    if (ds == NULL)
        return NULL;
    ds->v1_buf = malloc(size == 0u ? 1u : (size_t)size);
    if (ds->v1_buf == NULL) {
        free(ds);
        set_err("out of memory loading v1 .gpt");
        return NULL;
    }
    if (size > 0u && read_exact_handle(handle, ds->v1_buf, (size_t)size, 0u) != 0) {
        free(ds->v1_buf);
        free(ds);
        set_err("read error loading v1 .gpt");
        return NULL;
    }
    enum tilefile_status st = tilefile_check(ds->v1_buf, (size_t)size, &ds->d.file);
    if (st != TILEFILE_OK) {
        free(ds->v1_buf);
        free(ds);
        set_err("invalid v1 .gpt file (status=%d)", (int)st);
        return NULL;
    }
    return ds;
}

int gpsw_manifest_filenames(const unsigned char *man_buf, uint32_t man_len)
{
    clear_out();
    struct manifest_wire w;
    char err[192];
    if (manifest_parse_buf(man_buf, (size_t)man_len, &w, err, sizeof err) != 0) {
        set_err("%s", err[0] != '\0' ? err : "invalid .gpsm manifest");
        return GPSW_E_CORRUPT;
    }
    struct text t = {0};
    text_add(&t, "[");
    for (uint32_t i = 0u; i < w.file_count; i++)
        text_add(&t, "%s\"%s\"", i > 0u ? "," : "", w.entries[i].filename);
    text_add(&t, "]");
    return commit_text(&t);
}

static struct gpsw_ds *open_manifest(const unsigned char *man_buf, uint32_t man_len, const int *handles,
                                     const uint64_t *sizes, uint32_t file_count, const char *id)
{
    tilefile_clear_error();
    if (!valid_id(id) || man_buf == NULL || handles == NULL || sizes == NULL || file_count == 0u ||
        file_count > MANIFEST_MAX_FILES) {
        set_err("invalid manifest open arguments");
        return NULL;
    }
    if (!render_known())
        return NULL;
    struct manifest *man = NULL;
    char err[192] = "";
    if (manifest_open_handles(man_buf, (size_t)man_len, handles, sizes, file_count, NULL, &man, err, sizeof err) !=
        0) {
        set_err("%s", err[0] != '\0' ? err : "failed to open manifest");
        return NULL;
    }
    struct gpsw_ds *ds = new_ds(id);
    if (ds == NULL) {
        manifest_close(man);
        return NULL;
    }
    ds->d.manifest = ds->src.man = man;
    source_version(&ds->src);
    return with_cache(ds);
}

struct gpsw_ds *gpsw_open_manifest(const unsigned char *man_buf, uint32_t man_len, const int *handles,
                                   const uint64_t *sizes, uint32_t file_count, const char *id)
{
    start(NULL);
    return open_manifest(man_buf, man_len, handles, sizes, file_count, id);
}

static void close_zones(struct zone_set *z)
{
    for (uint32_t i = 0u; i < z->files; i++)
        ztable_close(z->table[i]);
    remote_set_free(z->remote);
    free(z);
}

void gpsw_close(struct gpsw_ds *ds)
{
    if (ds == NULL)
        return;
    pixels_forget(&ds->src);
    for (struct zone_set *z = ds->zones, *next; z != NULL; z = next) {
        next = z->next;
        close_zones(z);
    }
    if (ds->src.man != NULL)
        manifest_close(ds->src.man);
    else
        tilefile_close(&ds->d.file);
    remote_set_free(ds->src.remote);
    free(ds->v1_buf);
    free(ds);
}

/* ---- Datasets on a server (step 45). The host asks a question as often as it takes: gpsw_remote_begin(), the question, and if
 * something was missing, it fetches what gps_have() and gps_read() were asked for and does it again. ---- */

void gpsw_remote_begin(void)
{
    remote_run++;
    remote_missing = remote_damaged = 0u;
    remote_enough = 0;
}

uint32_t gpsw_remote_missing(void)
{
    return remote_missing;
}

int gpsw_remote_damaged(void)
{
    return remote_damaged != 0u;
}

/* What the start of a sidecar says (at least 512 bytes): how much of it gpsw_open_remote() needs, and where the manifest is, which
 * names the files to open. */
int gpsw_remote_info(const unsigned char *buf, uint32_t len)
{
    clear_out();
    struct remote_header h;
    char err[96] = "";
    if (buf == NULL || remote_parse_header(buf, len, &h, err, sizeof err) != 0) {
        set_err("%s", err[0] != '\0' ? err : "empty sidecar");
        return GPSW_E_CORRUPT;
    }
    struct text t = {0};
    text_add(&t, "{\"root_end\":%" PRIu64 ",\"bytes\":%" PRIu64 ",\"parent_bytes\":%" PRIu64 ",\"manifest_at\":%" PRIu64
                 ",\"manifest_bytes\":%" PRIu64 "}",
             h.page.off, h.size, h.parent_size, h.mani.off, h.mani.bytes);
    return commit_text(&t);
}

/* Opens a dataset on a server: `side` is the handle of its sidecar, whose first len bytes are in buf. head: the first bytes of
 * the .gpt2 or .gpsm itself, at least 512. handles: its files, in the manifest's order. size: of the .gpt2. Without a sidecar
 * (len 0), head has to be all of a .gpsm, and whole indexes are read: it returns NULL until they are here. */
struct gpsw_ds *gpsw_open_remote(const unsigned char *buf, uint32_t len, int side, const unsigned char *head, uint32_t head_len,
                                 const int *handles, uint32_t files, uint64_t size, const char *id)
{
    clear_out();
    tilefile_clear_error();
    if (!valid_id(id) || handles == NULL || files == 0u || files > MANIFEST_MAX_FILES || (len != 0u && buf == NULL) ||
        head == NULL || head_len < REMOTE_HEADER_BYTES) {
        set_err("invalid open arguments");
        return NULL;
    }
    if (!render_known())
        return NULL;
    struct remote_header h = {0};
    char err[192] = "";
    struct remote_set *set = NULL;
    const unsigned char *man = memcmp(head, MANIFEST_MAGIC, 8) == 0 ? head : NULL;
    uint64_t man_len = man != NULL ? head_len : 0u;
    if (len == 0u) {
        set = remote_set_plain(handles, files);
    } else if (remote_parse_header(buf, len, &h, err, sizeof err) == 0) {
        set = remote_set_new(buf, len, side, head, handles, files, err, sizeof err);
        man = h.mani.bytes != 0u ? buf + h.mani.off : NULL;
        man_len = h.mani.bytes;
    }
    if (set == NULL) {
        set_err("%s", err[0] != '\0' ? err : "out of memory");
        return NULL;
    }
    struct gpsw_ds *ds = NULL;
    if (man != NULL) {
        struct manifest_wire w;
        uint64_t sizes[MANIFEST_MAX_FILES];
        if (manifest_parse_buf(man, (size_t)man_len, &w, err, sizeof err) != 0) {
            set_err("%s", err);
        } else {
            size = 0u; /* the manifest's own sum is without its rollup */
            for (uint32_t i = 0u; i < files; i++) {
                sizes[i] = w.entries[i].file_size;
                size += sizes[i];
            }
            ds = open_manifest(man, (uint32_t)man_len, handles, sizes, files, id);
        }
    } else if (files == 1u) {
        ds = open_v2(handles[0], size, id);
    } else {
        set_err("there is no manifest");
    }
    if (ds != NULL && len != 0u &&
        (ds->src.fp1 != h.fp1 || ds->src.fp2 != h.fp2 || size != h.parent_size ||
         (ds->src.man != NULL ? ds->src.man->header.count : ds->d.file.header.count) != h.count)) {
        gpsw_close(ds);
        ds = NULL;
        set_err("the sidecar belongs to another file");
    }
    if (ds != NULL && remote_noted() != 0u) { /* what was read of its index is partly made up */
        gpsw_close(ds);
        ds = NULL;
        set_err("not all of its index is here yet");
    }
    if (ds == NULL)
        remote_set_free(set);
    else
        ds->src.remote = set;
    return ds;
}

int gpsw_is_bad(const struct gpsw_ds *ds)
{
    if (ds == NULL)
        return 1;
    if (ds->corrupt)
        return 1;
    if (ds->mutated)
        return 2;
    return 0;
}

void gpsw_latch_mutated(struct gpsw_ds *ds)
{
    if (ds != NULL)
        ds->mutated = 1;
}

int gpsw_verify_handle(int handle, uint64_t size)
{
    start(NULL);
    tilefile_clear_error();
    if (handle < 0) {
        set_err("invalid handle");
        return GPSW_E_BAD_ARG;
    }
    struct verify_result vr;
    enum verify_status st = tilefile_verify_fd(handle, size, &vr);
    if (st != VERIFY_OK) {
        set_err("%s: %s", vr.section[0] != '\0' ? vr.section : "file",
                vr.message[0] != '\0' ? vr.message : "verification failed");
        return st == VERIFY_NO_MEMORY ? GPSW_E_NOMEM : st == VERIFY_IO_ERROR ? GPSW_E_IO : GPSW_E_CORRUPT;
    }
    struct text t = {0};
    text_add(&t, "{\"status\":\"ok\",\"format\":%d,\"points\":%" PRIu64 ",\"bytes\":%" PRIu64
                 ",\"superblocks\":%" PRIu64 ",\"pyramid_tiles\":%" PRIu64 ",\"has_time\":%s}",
             vr.format, vr.count, vr.file_size, vr.superblocks, vr.pyramid_tiles, vr.has_time ? "true" : "false");
    return commit_text(&t);
}

int gpsw_verify_counts_wire(const unsigned char *buf, uint32_t len, int return_cells)
{
    clear_out();
    if (buf == NULL || len == 0u) {
        set_err("empty counts wire buffer");
        return GPSW_E_BAD_ARG;
    }
    struct countswire_header hdr;
    uint64_t *cells = NULL;
    if (return_cells) {
        cells = malloc(COUNTSWIRE_PIXELS * sizeof *cells);
        if (cells == NULL) {
            set_err("out of memory");
            return GPSW_E_NOMEM;
        }
    }
    int rc = counts_wire_decode(buf, (size_t)len, &hdr, cells);
    if (rc != 0) {
        free(cells);
        set_err(rc == -2 ? "out of memory" : "invalid GPSCNT1 wire payload");
        return rc == -2 ? GPSW_E_NOMEM : GPSW_E_CORRUPT;
    }
    g_out_u64[0] = hdr.points;
    g_out_u64[1] = hdr.max_cell;
    g_out_u64[2] = ((uint64_t)hdr.z) | ((uint64_t)hdr.codec << 8) | ((uint64_t)hdr.flags << 16) |
                   ((uint64_t)hdr.x << 32);
    g_out_u64[3] = ((uint64_t)hdr.y) | ((uint64_t)hdr.raw_len << 32);
    if (return_cells) {
        /* Return 65,536 little-endian u64 cells (wasm32 is little-endian). */
        g_out_buf = (unsigned char *)cells;
        g_out_len = COUNTSWIRE_PIXELS * (uint32_t)sizeof(uint64_t);
        return GPSW_OK;
    }
    struct text t = {0};
    text_add(&t, "{\"z\":%u,\"x\":%" PRIu32 ",\"y\":%" PRIu32 ",\"codec\":%u,\"flags\":%u,\"t0\":%" PRId64
                 ",\"t1\":%" PRId64 ",\"points\":%" PRIu64 ",\"max_cell\":%" PRIu64 ",\"raw_len\":%" PRIu32
                 ",\"body_len\":%" PRIu32 "}",
             (unsigned)hdr.z, hdr.x, hdr.y, (unsigned)hdr.codec, (unsigned)hdr.flags, hdr.t0, hdr.t1, hdr.points,
             hdr.max_cell, hdr.raw_len, hdr.body_len);
    return commit_text(&t);
}

/* The dataset's description, which its answers are made of. */
int gpsw_info_json(const struct gpsw_ds *ds)
{
    start(ds);
    if (ds == NULL) {
        set_err("null dataset handle");
        return GPSW_E_BAD_ARG;
    }
    struct text t = {0};
    source_describe(&ds->src, &t);
    return commit_text(&t);
}

/* ---- Tables of zones (step 48) ---- */

/* How many tables a set of zones has: 0 if the dataset can't have any. */
uint32_t gpsw_zone_files(const struct gpsw_ds *ds)
{
    return ds == NULL ? 0u : ds->src.man != NULL ? ds->src.man->seg_count : ds->src.v[0] != '\0';
}

static struct zones_file file_of(const struct gpsw_ds *ds, uint32_t i)
{
    const struct manifest_seg *const s = ds->src.man != NULL ? &ds->src.man->segs[i] : NULL;
    return s != NULL ? (struct zones_file){s->filename, s->fp1, s->fp2, &s->tf} : (struct zones_file){ds->d.id, ds->src.fp1, ds->src.fp2, &ds->d.file};
}

/* Which of the dataset's files this table was made from, from 0 on. -1: none of them, or it isn't a table. */
int gpsw_zone_file(const struct gpsw_ds *ds, int handle, uint64_t size)
{
    start(NULL);
    struct ztable *t = NULL;
    if (ztable_open(handle, size, 0, &t) != ZTABLE_OK)
        return -1;
    int found = -1;
    for (uint32_t i = 0u; i < gpsw_zone_files(ds) && found < 0; i++) {
        const struct zones_file file = file_of(ds, i);
        found = ztable_unfit(t, &file, t) == NULL ? (int)i : -1;
    }
    ztable_close(t);
    return found;
}

/* What is wrong with the i-th table of the set, or NULL. */
static const char *unfit(const struct gpsw_ds *ds, const struct zone_set *z, uint32_t i)
{
    const struct ztable *const t = z->table[i], *const first = z->table[0] != NULL ? z->table[0] : t;
    for (uint32_t k = 0u; z->remote != NULL && k < ds->src.remote->zone_sets; k++) {
        const struct remote_zones said = remote_zones_of(ds->src.remote, k);
        if (strcmp(said.name, z->name) == 0 && (said.fp1 != t->zones.fp1 || said.fp2 != t->zones.fp2 || said.count != t->zones.zones || said.bytes != t->zones_bytes))
            return "was made from other zones than the data's sidecar says: tools/site.py makes that again";
    }
    const struct zones_file file = file_of(ds, i);
    return ztable_unfit(t, &file, first);
}

/* Opens a set of zones, in place of an older one of this name. handles, sizes: a table for each file, in the files' order. sizes NULL: they lie on
 * a server. If something was missing or wrong then, the set can be asked in this run only, and is to be opened again in the next one. Returns 0, or the
 * HTTP status of what is wrong; gpsw_out_u64(0) says then which table it is about. */
int gpsw_zone_open(struct gpsw_ds *ds, const char *name, const int *handles, const uint64_t *sizes)
{
    start(ds);
    const uint32_t files = gpsw_zone_files(ds);
    if (files == 0u || files > MANIFEST_MAX_SEGMENTS || !valid_id(name)) {
        set_err("this dataset can't have zones");
        return 404;
    }
    struct zone_set *z = calloc(1, sizeof *z);
    const char *why = "out of memory";
    int status = 500;
    if (z == NULL)
        goto failed;
    snprintf(z->name, sizeof z->name, "%s", name);
    if (sizes == NULL && (z->remote = remote_set_plain(handles, files)) == NULL)
        goto failed;
    uint32_t absent = 0u;
    for (uint32_t i = 0u; i < files; i++) {
        const enum ztable_status opened = ztable_open(handles[i], sizes != NULL ? sizes[i] : 0u, i == 0u, &z->table[i]);
        z->files = i + 1u;
        g_out_u64[0] = i;
        if (opened == ZTABLE_IO_ERROR && remote_missing != 0u) {
            absent++; /* it will come together with the starts of the others */
            continue;
        }
        why = opened == ZTABLE_OK          ? unfit(ds, z, i)
              : opened == ZTABLE_NOT_ONE   ? "isn't a table that this program can read"
              : opened == ZTABLE_NO_MEMORY ? "out of memory"
                                           : "can't be read";
        status = opened == ZTABLE_OK || opened == ZTABLE_NOT_ONE ? 404 : 500;
        if (why != NULL)
            goto failed;
    }
    why = "isn't here yet";
    if (absent != 0u)
        goto failed;
    z->run = remote_noted() != 0u ? remote_run : 0u;
    struct zone_set **at = &ds->zones;
    while (*at != NULL && strcmp((*at)->name, name) < 0)
        at = &(*at)->next;
    z->next = *at;
    if (*at != NULL && strcmp((*at)->name, name) == 0) {
        z->next = (*at)->next;
        close_zones(*at);
    }
    *at = z;
    return 0;
failed:
    set_err("%s", why);
    if (z != NULL)
        close_zones(z);
    return status;
}

/* ---- What a sidecar, and tiles that are here already, tell about data on a server (pixels.c) ---- */

int remote_bins(const struct source *src, const struct route *r, struct area_histogram *h)
{
    /* The whole world: to count it would take most of the time index, so the sidecar has it. */
    if (src->remote->hist == NULL || r->box.x0 != 0u || r->box.y0 != 0u || r->box.x1 != UINT32_MAX || r->box.y1 != UINT32_MAX)
        return REMOTE_ASK;
    const int rc = src->man != NULL ? manifest_histogram_bins(src->man, r->hist_bins, h) : area_histogram_bins(src->file, r->hist_bins, h);
    h->total = remote_hist(src->remote, r->hist_bins, h->counts);
    return rc;
}

static int spots_tile(void *ctx, unsigned z, uint32_t x, uint32_t y, int has_time, int64_t t0, int64_t t1, uint64_t counts[RENDER_PIXELS])
{
    uint64_t unused = 0u;
    return remote_tile(ctx, &(struct measure){.zoom = z, .x = x, .y = y, .has_time = has_time, .t0 = t0, .t1 = t1}, counts, &unused);
}

static int spots_count(void *ctx, const struct area_box *box, int has_time, int64_t t0, int64_t t1, uint64_t *points)
{
    const struct source *const src = ctx;
    const struct measure ask = {.box = box, .has_time = has_time, .t0 = t0, .t1 = t1};
    char why[ANSWER_WHY];
    const int rc = remote_count(src, &ask, points);
    return rc == REMOTE_ASK ? measure_points(src->file, src->man, &ask, points, why, sizeof why) : rc;
}

int remote_spots(const struct source *src, const struct route *r, struct area_hotspots_result *spots)
{
    const struct area_hotspot_ops ops = {.tile_counts = spots_tile, .box_count = spots_count, .ctx = (void *)src};
    return area_hotspots_with_ops(src->man != NULL ? src->man->header.count : src->file->header.count, src->man != NULL || tilefile_has_time(src->file), &r->box, r->has_time,
                                  r->t0, r->t1, r->has_diff, r->t0b, r->t1b, r->hotspot_k, &ops, spots);
}

/* ---- Requests ---- */

/* What gpsw_ask() returns instead of an HTTP status. */
#define ASK_HOST 0        /* the request is about all datasets, or the program: only the host knows them */
#define ASK_ZONES_FIRST 1 /* the set of zones whose name gpsw_last_error() is isn't open. The host opens it, if there is one */

static char head[640];

/* The lines of the last answer's head, each with its end. Server-Timing says only how it was found: the host has the clock. */
const char *gpsw_head(void)
{
    return head;
}

static int refuse(int status, const char *why)
{
    set_err("%s", why);
    return status;
}

/* What went wrong with the points. A dataset that turned out damaged stays closed. Not so on a server: its pieces can be fetched again. And while
 * some are missing, an error says nothing. */
static int failed(struct gpsw_ds *ds, int status, int rc, const char *why)
{
    if (rc == AREA_DATA_ERROR || rc == AREA_IO_ERROR) {
        if (ds->src.remote == NULL)
            *(rc == AREA_DATA_ERROR ? &ds->corrupt : &ds->mutated) = 1;
        else if (remote_missing == 0u)
            remote_damaged++;
        if (ds->src.remote != NULL && tilefile_last_error()[0] != '\0')
            why = tilefile_last_error(); /* the host tells it in its own words */
    }
    return refuse(status, why);
}

/* An export's lines. */
struct lines {
    struct text text;
    const struct csv_form *form;
};

static int add_row(const struct area_row *row, void *ctx)
{
    struct lines *const out = ctx;
    char line[4096]; /* the longest one: 8 names of 200 quotation marks */
    if (row != NULL && remote_missing != 0u)
        return 0; /* nobody will read these rows */
    const size_t n = csv_line(out->form, row, line, sizeof line);
    if (n == 0u || out->text.length + n > GPSW_MAX_CSV_BYTES)
        out->text.failed = 1;
    else
        text_put(&out->text, line, n);
    return out->text.failed;
}

/* any: the client takes any answer for the one that it has. */
static int ask_rows(struct gpsw_ds *ds, const struct route *r, int only_head, int any)
{
    struct answer_rows rows;
    struct lines out = {.form = &rows.form};
    char text[ANSWER_WHY];
    const char *why = text;
    int rc = answer_rows_begin(&ds->src, r, &rows, text);
    if (rc == AREA_OK && remote_missing == 0u && !only_head && !any) /* else how many rows to look for isn't known yet */
        rc = answer_rows_give(&ds->src, &rows, add_row, &out);
    int status = answer_status(rc, &why);
    if (status == 200 && out.text.failed) {
        status = 422;
        why = "the export takes more memory than a browser has for it: pass a smaller limit";
    }
    if (status != 200) {
        free(out.text.data);
        status = failed(ds, status, rc, why);
    } else if (any) {
        status = 304;
        snprintf(head, sizeof head, "Cache-Control: no-store\r\n");
    } else {
        const int n = snprintf(head, sizeof head, "Content-Type: " ANSWER_CSV "\r\n");
        answer_rows_head(&ds->src, &rows, head + n, sizeof head - (size_t)n);
        if (out.text.data != NULL)
            (void)commit_text(&out.text);
    }
    answer_rows_end(&rows);
    return status;
}

static int ask_zones(const struct gpsw_ds *ds, const struct route *r, struct answer *a)
{
    const struct remote_set *const remote = ds->src.remote;
    const struct zone_set *z = ds->zones;
    if (r->zones[0] == '\0') { /* all sets: on a server those that the sidecar names, open or not */
        a->type = ANSWER_JSON;
        text_add(&a->body, "{\"id\":\"%s\",\"zones\":[", ds->d.id);
        for (uint32_t i = 0u; remote != NULL && i < remote->zone_sets; i++) {
            const struct remote_zones said = remote_zones_of(remote, i);
            answer_add_set(&a->body, said.name, said.fp1, said.fp2, said.count, said.bytes);
        }
        for (; remote == NULL && z != NULL; z = z->next)
            answer_add_set(&a->body, z->name, z->table[0]->zones.fp1, z->table[0]->zones.fp2, z->table[0]->zones.zones, z->table[0]->zones_bytes);
        text_add(&a->body, "]}\n");
        answer_end(a, 200, "");
        return 0;
    }
    while (z != NULL && (strcmp(z->name, r->zones) != 0 || (z->run != 0u && z->run != remote_run)))
        z = z->next;
    if (z != NULL)
        answer_zones(&ds->src, r, (const struct ztable *const *)z->table, z->files, a);
    else if (gpsw_zone_files(ds) == 0u)
        answer_end(a, 404, "this dataset can't have zones");
    else
        return refuse(ASK_ZONES_FIRST, r->zones);
    return 0;
}

/* Answers one request like the web server (src/server.c): returns the HTTP status, or one of the two above. gpsw_out_ptr() is the body then, unless
 * the method is HEAD, and gpsw_head() the lines about it; or gpsw_last_error() says what is wrong. ds: the dataset that the target names, or NULL if there
 * is none of this name. tags: the If-None-Match header, or "". */
int gpsw_ask(struct gpsw_ds *ds, const char *method, const char *target, const char *tags, const char *scheme, const char *host)
{
    static const char NONE[] = "\" \""; /* no list of tags can have this one, so only * means it */
    static char texts[SERVER_TEXTS];
    const size_t size = strlen(tags);
    start(ds);
    head[0] = '\0';
    tilefile_clear_error();
    tilefile_explain_reset();
    const struct route r = server_route(method, target, ds != NULL ? &ds->d : NULL, ds != NULL ? 1u : 0u, texts);
    if (r.message != NULL)
        return refuse(r.kind == ROUTE_NOT_FOUND ? 404 : r.kind == ROUTE_BAD_METHOD ? 405 : 400, r.message);
    if (r.dataset == NULL)
        return ASK_HOST;
    if (ds->corrupt || ds->mutated)
        return refuse(500, ds->corrupt ? "corrupt dataset" : "mutated dataset");
    struct answer a = {0};
    if (source_moved_on(&ds->src, &r, a.why, sizeof a.why))
        return refuse(409, a.why);
    const int only_head = strcmp(method, "HEAD") == 0;
    if (r.kind == ROUTE_EXPORT)
        return ask_rows(ds, &r, only_head, server_etag_matches(tags, size, NONE));

    const char *found = "q";
    if (r.kind == ROUTE_TILE && source_tile_tag(&ds->src, &r, a.etag, NULL, NULL) && server_etag_matches(tags, size, a.etag) && !server_etag_matches(tags, size, NONE)) {
        found = "inline";
        a.fixed = r.has_v && strcmp(r.v_tag, ds->src.v) == 0;
        a.status = 200;
    } else if (r.kind == ROUTE_DATASET || r.kind == ROUTE_TILEJSON) {
        found = "";
        a.type = ANSWER_JSON;
        if (r.kind == ROUTE_TILEJSON)
            source_tilejson(&ds->src, scheme, host, strlen(host), &a.body);
        else
            source_describe(&ds->src, &a.body);
        if (r.kind == ROUTE_DATASET)
            text_add(&a.body, "\n");
        answer_end(&a, 200, "");
    } else if (r.kind != ROUTE_ZONAL) {
        answer_question(&ds->src, &r, &a);
    } else if (ask_zones(ds, &r, &a) != 0) {
        return ASK_ZONES_FIRST;
    }
    if (a.status != 200)
        return failed(ds, a.status, a.rc, a.why);

    const int known = server_etag_matches(tags, size, a.etag);
    int n = snprintf(head, sizeof head, "ETag: %s\r\nCache-Control: %s\r\n", a.etag, a.fixed ? "private, max-age=31536000, immutable" : "private, no-cache");
    if (found[0] != '\0')
        n += snprintf(head + n, sizeof head - (size_t)n, "Server-Timing: %s\r\n", found);
    if (found[0] != '\0' && ds->src.v[0] != '\0')
        n += snprintf(head + n, sizeof head - (size_t)n, "X-Snapshot: %s\r\n", ds->src.v);
    if (!known)
        snprintf(head + n, sizeof head - (size_t)n, "Content-Type: %s\r\n%s", a.type, a.about);
    if (known || only_head || a.body.data == NULL)
        free(a.body.data);
    else
        (void)commit_text(&a.body);
    return known ? 304 : 200;
}

int gpsw_explain_json(void)
{
    struct tilefile_explain ex;
    tilefile_explain_get(&ex);
    struct blkcache_stats cs = {0};
    if (cache != NULL)
        blkcache_stats_snapshot(cache, &cs);
    clear_out();
    struct text t = {0};
    text_add(&t, "{\"chunk_reads\":%" PRIu64 ",\"cache_hits\":%" PRIu64 ",\"bytes_crc\":%" PRIu64
                 ",\"ranks\":%" PRIu64 ",\"intervals\":%" PRIu64 ",\"edges\":%" PRIu64 ",\"wm_extracts\":%" PRIu64
                 ",\"cache\":[%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "]}",
             ex.chunk_reads, ex.cache_hits, ex.bytes_crc, ex.ranks, ex.intervals, ex.edges, ex.wm_extracts, cs.used_bytes, cs.capacity_bytes,
             cs.hits, cs.misses);
    return commit_text(&t);
}
