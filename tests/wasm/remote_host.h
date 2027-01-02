/* remote_host.h: the page's part, for programs that try the browser reader's C code (wasm/gpsw.c) on this machine (step 45). It has
 * files that lie "on a server": a byte can be read only after it was asked for and delivered, and is garbage before that, so
 * reading one too early shows. And it has random questions. Used by remote_test.c and tests/fuzz/fuzz_sidecar.c. */
#ifndef REMOTE_HOST_H
#define REMOTE_HOST_H

#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GPS_ABSENT (-INT32_MAX) /* wasm/io_wasm.c */
#define MAX_FILES 260
#define MAX_SETS 4
#define MAX_WANTS 65536u
#define PLACES 512

/* ---- wasm/gpsw.c, as the page's worker sees it ---- */
struct gpsw_ds;
const unsigned char *gpsw_out_ptr(void);
uint32_t gpsw_out_len(void);
uint64_t gpsw_out_u64(int idx);
const char *gpsw_last_error(void);
struct gpsw_ds *gpsw_open(int handle, uint64_t size, const char *id, int kind);
int gpsw_manifest_filenames(const unsigned char *man_buf, uint32_t man_len);
struct gpsw_ds *gpsw_open_manifest(const unsigned char *man_buf, uint32_t man_len, const int *handles, const uint64_t *sizes,
                                   uint32_t file_count, const char *id);
struct gpsw_ds *gpsw_open_remote(const unsigned char *buf, uint32_t len, int side, const unsigned char *head, uint32_t head_len,
                                 const int *handles, uint32_t files, uint64_t size, const char *id);
int gpsw_remote_info(const unsigned char *buf, uint32_t len);
void gpsw_remote_begin(void);
uint32_t gpsw_remote_missing(void);
int gpsw_remote_damaged(void);
void gpsw_close(struct gpsw_ds *ds);
int gpsw_info_json(const struct gpsw_ds *ds);
int gpsw_ask(struct gpsw_ds *ds, const char *method, const char *target, const char *tags, const char *scheme, const char *host);
const char *gpsw_head(void);
uint32_t gpsw_zone_files(const struct gpsw_ds *ds);
int gpsw_zone_file(const struct gpsw_ds *ds, int handle, uint64_t size);
int gpsw_zone_open(struct gpsw_ds *ds, const char *name, const int *handles, const uint64_t *sizes);
#define ASK_ZONES_FIRST 1 /* gpsw_ask(): the question is about a set of zones that isn't open */

/* ---- The host: files, of which some lie "on a server" ---- */
struct host_file {
    const unsigned char *data;
    unsigned char *got; /* what was delivered; NULL: the file is here */
    uint64_t *have;     /* a bit for each byte of it */
    uint64_t size;
    uint64_t filled; /* so many of them are in `data`; from there on they are zeros */
    int is_side;     /* a sidecar */
};
struct want {
    int handle;
    uint64_t off, len;
};
static struct host_file files[MAX_FILES];
static int file_count;
static struct want wants[MAX_WANTS];
static size_t want_count;
static uint64_t delivered, waves, runs;
static int opening; /* the most waves that opening a dataset took */
static int damage;  /* some pieces come with a wrong byte */
static int lasting; /* what lies on the server is wrong itself */
static int lying;   /* and its checksums hide that */
static int steady;  /* every question starts with nothing, and all it asks for comes at once */
static uint64_t wrong_total, wrong_in_data; /* pieces that the reader called wrong; those that weren't a sidecar's */
static size_t enough; /* wants in one run */

int32_t gps_have(int32_t handle, uint64_t off, uint64_t len, int32_t ask);
int32_t gps_read(int32_t handle, void *ptr, uint32_t len, uint64_t off);
void gps_wrong(int32_t handle, uint64_t off, uint64_t len);

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

static uint64_t rng_state = 1u;

static uint64_t rnd(void)
{
    uint64_t z = (rng_state += UINT64_C(0x9e3779b97f4a7c15));
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    return z ^ (z >> 31);
}

static uint64_t below(uint64_t n)
{
    return rnd() % n;
}

static double unit(void)
{
    return (double)(rnd() >> 11) / 9007199254740992.0;
}

/* A walk asks for the same missing piece again and again. */
static void note(int handle, uint64_t off, uint64_t len)
{
    static struct {
        uint64_t run;
        struct want w;
    } seen[2u * MAX_WANTS];
    uint64_t at = (off * UINT64_C(0x9e3779b97f4a7c15) ^ len ^ (uint64_t)handle << 40) % (2u * MAX_WANTS);
    for (; seen[at].run == runs; at = (at + 1u) % (2u * MAX_WANTS))
        if (seen[at].w.handle == handle && seen[at].w.off == off && seen[at].w.len == len)
            return;
    if (want_count == MAX_WANTS)
        die("more than %u pieces wanted at once", MAX_WANTS);
    wants[want_count++] = (struct want){handle, off, len};
    seen[at].run = runs;
    seen[at].w = wants[want_count - 1u];
}

enum { AWAY, HERE, LOOK };

/* Bytes from..to-1 of a file are here from now on, or not. LOOK: are they? */
static int mark(const struct host_file *f, uint64_t from, uint64_t to, int what)
{
    for (uint64_t end = 0u; from < to; from = end) {
        end = (from / 64u + 1u) * 64u < to ? (from / 64u + 1u) * 64u : to;
        uint64_t *word = &f->have[from / 64u];
        const uint64_t mask = UINT64_MAX >> (64u - (end - from)) << from % 64u;
        if (what == LOOK && (*word & mask) != mask)
            return 0;
        *word = what == HERE ? *word | mask : what == AWAY ? *word & ~mask : *word;
    }
    return 1;
}

int32_t gps_have(int32_t handle, uint64_t off, uint64_t len, int32_t ask)
{
    const struct host_file *f = &files[handle];
    if (f->got == NULL || off > f->size || len > f->size - off || mark(f, off, off + len, LOOK))
        return 1; /* also what is past its end: reading it says so */
    if (ask != 0 && want_count >= enough)
        return -1;
    if (ask != 0)
        note(handle, off, len);
    return 0;
}

int32_t gps_read(int32_t handle, void *ptr, uint32_t len, uint64_t off)
{
    const struct host_file *f = &files[handle];
    if (off >= f->size)
        return 0; /* as on a disk */
    const uint64_t n = f->size - off < len ? f->size - off : len, filled = off >= f->filled ? 0u : f->filled - off < n ? f->filled - off : n;
    if (gps_have(handle, off, n, 1) != 1)
        return GPS_ABSENT;
    if (filled > 0u)
        memcpy(ptr, (f->got != NULL ? f->got : f->data) + off, (size_t)filled);
    memset((unsigned char *)ptr + filled, 0, (size_t)(n - filled));
    return (int32_t)n;
}

static uint32_t get32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t get64(const unsigned char *p)
{
    return (uint64_t)get32(p) | (uint64_t)get32(p + 4) << 32;
}

static int differs(const struct host_file *f, uint64_t off, uint64_t len)
{
    return memcmp(f->got + off, f->data + off, (size_t)len) != 0;
}

/* The same for a table of zones (docs/FORMAT.md, 9): its header, its zones' header, their names, all of its zones, a row, or a block. */
static int is_piece_of_zones(const struct host_file *f, uint64_t off, uint64_t len)
{
    const unsigned char *p = f->data;
    const uint64_t zones = get64(p + 80), rows = get64(p + 120), row = 24u + 8u * (3u + (uint64_t)get32(p + 180));
    if (!differs(f, off, len))
        return 0;
    if (off < 512u + zones)
        return off == 0u ? len == 512u : off == 512u ? len == 64u || len == zones : off == 576u && len == get32(p + 512 + 28);
    if (off >= rows)
        return len == row && (off - rows) % row == 0u;
    for (uint64_t at = rows; at < f->size; at += row)
        if (get64(p + at) == off && get32(p + at + 8u) == len)
            return 1;
    return 0;
}

/* And for the points' values (docs/FORMAT.md, 4.10), which begin at `from`: their list of columns, a page, or a block. */
static int is_piece_of_values(const struct host_file *f, uint64_t from, uint64_t off, uint64_t len)
{
    const unsigned char *const p = f->data;
    const uint64_t pages = from + get32(p + from + 8u);
    if (off < pages)
        return off == from; /* how long the list is, it says itself */
    const uint64_t blocks = get64(p + pages); /* they begin where the pages end */
    if (off < blocks)
        return (off - pages) % 4096u == 0u && len == 4096u;
    for (uint64_t page = pages; page < blocks; page += 4096u) {
        uint64_t at = get64(p + page);
        for (const unsigned char *entry = p + page + 8u; entry < p + page + 8u + 170u * 24u && at <= off; entry += 24) {
            const uint64_t size = get32(entry) & 0xFFFFu;
            if (at == off && len == size)
                return 1;
            at += size;
        }
    }
    return 0;
}

/* Whether these bytes, all of which are in the file, came wrong, and have a checksum of their own (docs/FORMAT.md, 4 and 7): only
 * then can anybody say so. */
static int is_piece(const struct host_file *f, uint64_t off, uint64_t len)
{
    const unsigned char *p = f->data;
    if (memcmp(p, "GPSSIDE1\1\0\0\0GPZT", 16u) == 0)
        return is_piece_of_zones(f, off, len);
    if (memcmp(p, "GPSSIDE1", 8u) == 0) { /* a page of one of its tables */
        const unsigned char *root = p + get64(p + 96);
        for (uint32_t i = 0u; i < 3u * get32(root); i++) {
            const unsigned char *t = root + 8 + 64u * (i / 3u) + 16u + 16u * (i % 3u);
            const uint64_t bytes = (uint64_t)get32(t) * (i % 3u == 0u ? 20u : i % 3u == 1u ? 32u : 6u) + (i % 3u == 0u ? 8u : 0u), at = get64(t + 8);
            if (len == bytes && off >= at && (off - at) % bytes == 0u && (off - at) / bytes < get32(t + 4))
                return differs(f, off, len);
        }
        return 0;
    }
    const uint64_t blocks = get64(p + 280), tiles = get64(p + 288), pyramid = get64(p + 304), dir = get64(p + 312), index = get64(p + 320);
    const uint64_t times = get64(p + 344), lines = get64(p + 24) / 448u + 1u, tables = 6u * get32(p + 376) * ((lines + 63u) / 64u);
    const int time_index = times != 0u && (off == times || off == f->size - tables); /* its header and its tables have one CRC-32 */
    if (time_index)
        return len == (off == times ? 192u : tables) && (differs(f, times, 192u) || differs(f, f->size - tables, tables));
    if (!differs(f, off, len))
        return 0;
    if (off == 0u) /* the header */
        return len == 512u;
    if (off < pyramid) { /* a block of points */
        const unsigned char *offs = p + dir + 8u * blocks;
        uint64_t lo = 0u, hi = blocks;
        while (lo + 1u < hi) {
            const uint64_t mid = (lo + hi) / 2u;
            if (get64(offs + 8u * mid) <= off)
                lo = mid;
            else
                hi = mid;
        }
        return off == get64(offs + 8u * lo) && len == get64(offs + 8u * lo + 8u) - off;
    }
    if (off < dir) { /* a tile of the pyramid */
        for (const unsigned char *t = p + index; t < p + index + 32u * tiles; t += 32)
            if (get64(t + 8) == off)
                return len == get32(t + 24);
        return 0;
    }
    if (off == dir)
        return len == index - dir;
    if (times == 0u || off < times) {
        uint64_t end = index + 32u * tiles; /* of the part before; from there on only zeros up to the next one */
        if (off < end)
            return off == index && len == 32u * tiles;
        for (const unsigned char *s = p + 408; s < p + 504 && s[0] != 0u; s += 24) {
            const uint64_t from = get64(s + 8), size = get64(s + 16);
            if (off < from)
                return off == end && len == from - end;
            if (off < from + size) /* of the points' seconds each chunk has a checksum. The reader has no use for the points by time. */
                return memcmp(s, "VALS", 4u) == 0 ? is_piece_of_values(f, from, off, len) : memcmp(s, "SECS", 4u) == 0 && (off - from) % 4096u == 0u && len == 4096u;
            end = from + size;
        }
        return times != 0u && off == end && len == times - end;
    }
    const uint64_t at = (off - times - 192u) % (64u * lines), rest = 64u * lines - at; /* in its level: 64 lines */
    return at % 4096u == 0u && len == (rest < 4096u ? rest : 4096u);
}

/* The reader says that these bytes are wrong. Then they have to come again. */
void gps_wrong(int32_t handle, uint64_t off, uint64_t len)
{
    struct host_file *f = &files[handle];
    wrong_total++;
    wrong_in_data += !f->is_side;
    if (lasting && (off > f->size || len > f->size - off))
        return; /* the file ends too early */
    if (f->got == NULL || off > f->size || len > f->size - off || (!lasting && !is_piece(f, off, len)))
        die("the reader calls %" PRIu64 " bytes at %" PRIu64 " of file %d wrong, but they are right, or have no checksum of their own", len, off, (int)handle);
    mark(f, off, off + len, AWAY);
    memset(f->got + off, 0xa5, (size_t)len);
}

static void begin(void)
{
    enough = !steady && below(3u) == 0u ? 1u + (size_t)below(500u) : MAX_WANTS;
    runs++;
    want_count = 0u;
    gpsw_remote_begin();
}

/* A file, from now on `data`. remote: it lies on a server, and nothing of it is here yet. */
static int add_bytes(const unsigned char *data, uint64_t size, int remote)
{
    if (file_count == MAX_FILES)
        die("more than %d files", MAX_FILES);
    struct host_file *f = &files[file_count];
    *f = (struct host_file){.data = data, .size = size, .filled = size};
    if (remote) {
        f->got = malloc((size_t)size + 1u);
        f->have = calloc((size_t)(size / 64u) + 1u, sizeof *f->have);
        if (f->got == NULL || f->have == NULL)
            die("out of memory");
        memset(f->got, 0xa5, (size_t)size);
    }
    return file_count++;
}

static void forget(void)
{
    for (int i = 0; i < file_count; i++) {
        if (files[i].got != NULL) {
            memset(files[i].got, 0xa5, (size_t)files[i].size);
            mark(&files[i], 0u, files[i].size, AWAY);
        }
    }
}

/* Brings what was asked for, or only some of it, with some bytes around it. */
static void deliver(void)
{
    const int all = steady || below(4u) != 0u;
    const uint64_t around = !steady && below(3u) == 0u ? below(20000u) : 0u;
    if (want_count == 0u)
        return; /* only something wrong, which the next run asks for */
    const size_t at_least = (size_t)below(want_count);
    waves++;
    for (size_t i = 0u; i < want_count; i++) {
        struct host_file *f = &files[wants[i].handle];
        if (!all && i != at_least && below(2u) == 0u)
            continue;
        const uint64_t from = wants[i].off - (wants[i].off < around ? wants[i].off : around);
        const uint64_t end = wants[i].off + wants[i].len + around, to = end < f->size ? end : f->size;
        memcpy(f->got + from, f->data + from, (size_t)(to - from));
        mark(f, from, to, HERE);
        delivered += to - from;
        if (damage && below(want_count < 4u ? 4u : want_count) == 0u) {
            const unsigned char bit = (unsigned char)(1u << below(8u)); /* one draw after the other: C doesn't say which operand comes first */
            f->got[from + below(to - from)] ^= bit;
        }
    }
}

/* ---- Datasets ---- */
struct zones { /* a set of zones: a table for each file with points, once here and once on the server */
    char name[33], id[16][65]; /* id: of some of its zones */
    int here[MAX_FILES / 2], there[MAX_FILES / 2], ids;
    uint64_t sizes[MAX_FILES / 2];
    int open; /* there: nothing of their beginnings is missing any more */
};
struct asked_column { /* of the points' values: names, or numbers with some decimals */
    char name[33], names[8][40];
    int is_names, decimals, count; /* count: of the names below that are known */
    double low, high;
};
struct data {
    struct gpsw_ds *here, *there;
    const unsigned char *head; /* the .gpsm, or the start of the .gpt2 */
    uint64_t size;             /* of the .gpsm or the .gpt2 */
    uint32_t head_len, parts, start; /* start: how much of the sidecar the reader opens it with */
    int handles[MAX_FILES / 2], side; /* on the server. side: -1 without a sidecar */
    double box[4]; /* west, south, east, north */
    struct {
        double lon, lat;
        int64_t ts;
    } place[PLACES]; /* of points in the file */
    int places, has_time, exact; /* exact: it knows the points' seconds */
    char v[17]; /* its version */
    struct asked_column columns[8];
    int column_count, tracks; /* tracks: those of its points, which the reader leaves out on a server */
    int64_t t_min, t_max, t_step, grid; /* grid: where its first time step begins */
    struct zones zones[MAX_SETS];
    int sets;
    int no_pages; /* only what the sidecar says at its start is used, as after one of its pages was wrong */
};

/* The reader gets the first `len` bytes of the sidecar in memory of exactly that size, and only while it opens the dataset: so ASan
 * sees a read past their end, or after that. */
static struct gpsw_ds *open_with(const struct data *d, uint32_t len, uint32_t parts)
{
    unsigned char *const start = len != 0u ? malloc(len) : NULL;
    if (len != 0u && start == NULL)
        die("out of memory");
    if (len != 0u)
        memcpy(start, files[d->side].data, len);
    struct gpsw_ds *const ds = gpsw_open_remote(start, len, d->no_pages ? -1 : d->side, d->head, d->head_len, d->handles, parts, d->size, "x");
    free(start);
    return ds;
}

/* Opens it on the server, as often as it takes. NULL if it could, else why not. (With a wrong sidecar the page would then open the
 * dataset without one: that is another --plain here.) */
static const char *open_there(struct data *d)
{
    const struct host_file *side = d->side < 0 ? NULL : &files[d->side];
    if (d->there != NULL)
        gpsw_close(d->there);
    d->there = NULL;
    for (int i = 0; i < d->sets; i++)
        d->zones[i].open = 0;
    uint32_t len = 0u;
    if (side != NULL) {
        uint64_t root_end = 0u, bytes = 0u;
        if (gpsw_remote_info(side->data, (uint32_t)(side->size < 65536u ? side->size : 65536u)) != 0)
            return gpsw_last_error();
        if (sscanf((const char *)gpsw_out_ptr(), "{\"root_end\":%" SCNu64 ",\"bytes\":%" SCNu64, &root_end, &bytes) != 2)
            die("%s", (const char *)gpsw_out_ptr());
        if (root_end > side->size || (bytes != side->size && !lasting))
            return "the sidecar ends too early";
        len = d->start = (uint32_t)root_end;
    }
    const uint64_t wrong_before = wrong_total;
    for (int tries = 0;; tries++) {
        const uint64_t wrong = wrong_total;
        begin();
        d->there = open_with(d, len, d->parts);
        const int done = d->there != NULL, missing = gpsw_remote_missing() != 0u, damaged = gpsw_remote_damaged();
        if (done && (missing || damaged))
            die("a dataset is open although its index isn't all here, and right");
        if (done || (!missing && !damaged) || (lasting && wrong_total - wrong_before >= 3u)) {
            opening = tries > opening ? tries : opening;
            return done ? NULL : gpsw_last_error();
        }
        if (want_count == 0u && wrong_total == wrong)
            die("a dataset doesn't open, and the reader doesn't say what is missing or wrong: %s", gpsw_last_error());
        if (tries == 5000)
            die("a dataset isn't open after %d tries", tries);
        deliver();
    }
}

static double number_after(const char *text, const char *name, int index)
{
    const char *p = strstr(text, name);
    if (p == NULL)
        die("%s isn't in %s", name, text);
    p += strlen(name);
    while (index-- > 0)
        p = strchr(p, ',') + 1;
    return strtod(p, NULL);
}

/* 2008-02-02T15:36:08Z in a line of CSV -> seconds since 1970 */
static int64_t time_in(const char *line)
{
    int y = 1970, mo = 1, day = 1, h = 0, mi = 0, s = 0;
    const char *t = strchr(line, 'T');
    while (t != NULL && t > line && t[-1] != ',')
        t--;
    if (t == NULL || sscanf(t, "%d-%d-%dT%d:%d:%d", &y, &mo, &day, &h, &mi, &s) != 6)
        die("no time in %.60s", line);
    const int64_t of_year = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + day - 1, year = y - (mo <= 2);
    return (year * 365 + year / 4 - year / 100 + year / 400 + of_year - 719468) * 86400 + h * 3600 + mi * 60 + s;
}

/* The reader's answer as a text of its own, with a zero at its end. */
static char *answer_text(void)
{
    const uint32_t n = gpsw_out_len();
    char *const text = malloc((size_t)n + 1u);
    if (text == NULL)
        die("out of memory");
    if (n != 0u)
        memcpy(text, gpsw_out_ptr(), n);
    text[n] = '\0';
    return text;
}

/* What the dataset says about itself. */
static void describe(struct data *d, struct gpsw_ds *ds)
{
    if (gpsw_info_json(ds) != 0)
        die("%s", gpsw_last_error());
    char *const info = answer_text();
    const int empty = strstr(info, "\"bounds\":null") != NULL;
    for (int i = 0; i < 4; i++)
        d->box[i] = empty ? (i % 2 == 0 ? 180.0 : 85.0) * (i < 2 ? -1.0 : 1.0) : number_after(info, "\"bounds\":[", i);
    const char *const v = strstr(info, "\"v\":\"");
    snprintf(d->v, sizeof d->v, "%s", v != NULL ? v + 5 : "");
    d->has_time = strstr(info, "\"time\":") != NULL;
    if (d->has_time) {
        d->t_min = (int64_t)number_after(info, "\"time\":{\"min\":", 0);
        d->t_max = (int64_t)number_after(info, "\"max\":", 0);
        d->t_step = (int64_t)number_after(info, "\"step\":", 0);
        d->exact = strstr(info, "\"grid\":") != NULL;
        d->grid = d->exact ? (int64_t)number_after(info, "\"grid\":", 0) : d->t_min;
    }
    d->column_count = 0;
    for (const char *at = strstr(info, "\"columns\":["); at != NULL && (at = strstr(at, "{\"name\":\"")) != NULL && d->column_count < 8; at++) {
        struct asked_column *const c = &d->columns[d->column_count++];
        const char *const end = at + strcspn(at, "}"), *const names = strstr(at, "\"names\":");
        *c = (struct asked_column){.is_names = names != NULL && names < end};
        snprintf(c->name, sizeof c->name, "%.*s", (int)strcspn(at + 9, "\""), at + 9);
        if (!c->is_names) {
            c->decimals = (int)number_after(at, "\"decimals\":", 0);
            c->low = number_after(at, "\"from\":", 0);
            c->high = number_after(at, "\"to\":", 0);
        }
    }
    free(info);
}

/* Texts between quotes behind `name` in a JSON answer, but none that has anything to escape. */
static int texts_after(const char *name, char *out, size_t size, int most)
{
    char *const text = answer_text();
    int found = 0;
    for (const char *at = text; found < most && (at = strstr(at, name)) != NULL;) {
        at += strlen(name);
        const size_t n = strcspn(at, "\"\\");
        if (at[n] == '"' && n > 0u && n < size)
            snprintf(out + size * (size_t)found++, size, "%.*s", (int)n, at);
    }
    free(text);
    return found;
}

/* A question about the dataset that is here, whose answer is needed for others. */
static int ask_here(const struct data *d, const char *target)
{
    return gpsw_ask(d->here, "GET", target, "", "https", "maps.example") == 200;
}

/* Questions that aren't about nothing need places and times of points. This takes some from a box. */
static void add_places(struct data *d, const char *box, int upto, uint32_t rows)
{
    char target[400];
    const int n = snprintf(target, sizeof target, "/api/datasets/x/export.csv?bbox=%s&limit=%" PRIu32 "%s", box, rows, d->has_time ? "&include_time=1" : "");
    if (n < 0 || (size_t)n >= sizeof target || !ask_here(d, target))
        return;
    char *const text = answer_text();
    const char *line = text;
    while ((line = strchr(line, '\n')) != NULL && line[1] != '\0' && d->places < upto) {
        d->place[d->places].lon = number_after(line, "\n", 0);
        d->place[d->places].lat = number_after(line, "\n", 1);
        d->place[d->places++].ts = d->has_time ? time_in(line + 1) : 0;
        line++;
    }
    free(text);
}

/* Which names the points have in columns of names. */
static void find_names(struct data *d)
{
    for (int i = 0; i < d->column_count; i++) {
        char target[100];
        snprintf(target, sizeof target, "/api/datasets/x/values?by=%s", d->columns[i].name);
        if (d->columns[i].is_names && ask_here(d, target))
            d->columns[i].count = texts_after("{\"name\":\"", d->columns[i].names[0], sizeof d->columns[i].names[0], 8);
    }
}

/* Opens the tables that are here, and finds out which zones they have. NULL if it could, else why not. */
static const char *open_zones(struct data *d, struct gpsw_ds *ds)
{
    for (int i = 0; i < d->sets; i++) {
        struct zones *z = &d->zones[i];
        char target[100];
        snprintf(target, sizeof target, "/api/datasets/x/zonal?zones=%s", z->name);
        z->ids = 0;
        if (gpsw_zone_open(ds, z->name, z->here, z->sizes) != 0 || gpsw_ask(ds, "GET", target, "", "https", "maps.example") != 200)
            return gpsw_last_error();
        z->ids = texts_after("{\"id\":\"", z->id[0], sizeof z->id[0], 16);
    }
    return NULL;
}

/* ---- Questions ---- */
enum kind { TILE, COUNT, HISTOGRAM, HOTSPOTS, EXPORT, ZONAL, VALUES, DESCRIPTION, TILEJSON };
struct question {
    enum kind kind;
    int png, poly, has_time, has_diff, include_time, include_values, set, version; /* version: 1 the right one, 2 another */
    unsigned z;
    uint32_t x, y, bins, limit, k, max;
    int64_t t0, t1, t0b, t1b;
    uint64_t every;
    const char *format;
    char shape[2048], zone[200], where[600], of[33], by[33];
    const char *method;
    char tags[80]; /* the answer that the client has already */
    char target[4096];
};

/* One more parameter: a ? comes before the first one, an & before the others. */
static void add(struct question *q, const char *format, ...)
{
    const size_t n = strlen(q->target);
    va_list ap;
    q->target[n] = strchr(q->target, '?') == NULL ? '?' : '&';
    va_start(ap, format);
    const int more = vsnprintf(q->target + n + 1u, sizeof q->target - n - 1u, format, ap);
    va_end(ap);
    if (more < 0 || (size_t)more >= sizeof q->target - n - 1u)
        die("a question is too long");
}

/* The question as a request. */
static void write_down(const struct data *d, struct question *q)
{
    static const char *const PATH[] = {"", "/count", "/histogram", "/hotspots", "/export.csv", "/zonal", "/values", "", "/tilejson.json"};
    const int times = q->has_time && q->kind != HISTOGRAM && q->kind != DESCRIPTION && q->kind != TILEJSON;
    if (q->kind == TILE)
        snprintf(q->target, sizeof q->target, "/tiles/x/%u/%" PRIu32 "/%" PRIu32 ".%s", q->z, q->x, q->y, q->png ? "png" : "counts");
    else
        snprintf(q->target, sizeof q->target, "/api/datasets/x%s", PATH[q->kind]);
    if (q->shape[0] != '\0')
        add(q, "%s=%s", q->poly ? "poly" : "bbox", q->shape);
    if (q->kind == ZONAL)
        add(q, "zones=%s", d->zones[q->set].name);
    if (q->zone[0] != '\0')
        add(q, "zone=%s", q->zone);
    if (times)
        add(q, "t0=%" PRId64 "&t1=%" PRId64, q->t0, q->t1);
    if (times && q->has_diff && (q->kind == HOTSPOTS || (q->kind == TILE && q->png)))
        add(q, "t0b=%" PRId64 "&t1b=%" PRId64, q->t0b, q->t1b);
    if (q->bins != 0u)
        add(q, "bins=%" PRIu32, q->bins);
    if (q->limit != 0u)
        add(q, "limit=%" PRIu32, q->limit);
    if (q->k != 0u)
        add(q, "k=%" PRIu32, q->k);
    if (q->max != 0u)
        add(q, "max=%" PRIu32, q->max);
    if (q->include_time)
        add(q, "include_time=1");
    if (q->include_values)
        add(q, "include_values=1");
    if (q->every != 0u)
        add(q, "every=%" PRIu64, q->every);
    if (q->of[0] != '\0')
        add(q, "of=%s", q->of);
    if (q->by[0] != '\0')
        add(q, "by=%s", q->by);
    if (q->where[0] != '\0')
        add(q, "where=%s", q->where);
    if (q->format != NULL)
        add(q, "format=%s", q->format);
    if (q->version != 0 && q->kind != DESCRIPTION && q->kind != TILEJSON && q->kind != HOTSPOTS)
        add(q, "%s=%s", q->kind == TILE ? "v" : "snapshot", q->version == 1 ? d->v : "0123456789abcdef");
}

static int64_t near_ts; /* of the point that the question is about */

static void random_place(const struct data *d, double *lon, double *lat)
{
    near_ts = d->t_min + (int64_t)below((uint64_t)(d->t_max - d->t_min) + 1u);
    if (d->places > 0 && below(8u) != 0u) {
        const int i = (int)below((uint64_t)d->places);
        const double spread = below(2u) == 0u ? 0.0 : pow(10.0, -1.0 - 5.0 * unit());
        *lon = d->place[i].lon + spread * (unit() - 0.5);
        *lat = d->place[i].lat + spread * (unit() - 0.5);
        near_ts = d->place[i].ts;
    } else {
        *lon = d->box[0] + unit() * (d->box[2] - d->box[0]);
        *lat = d->box[1] + unit() * (d->box[3] - d->box[1]);
    }
    *lon = fmin(fmax(*lon, -180.0), 180.0);
    *lat = fmin(fmax(*lat, -85.05), 85.05);
}

static void random_times(const struct data *d, int64_t *t0, int64_t *t1)
{
    const int64_t span = d->t_max - d->t_min + 1;
    const uint64_t length = (uint64_t)((double)span * pow(10.0, -4.0 * unit()));
    switch (below(10u)) {
    case 0u:
        *t0 = INT64_MIN;
        *t1 = INT64_MAX;
        return;
    case 1u: /* one second */
        *t0 = *t1 = near_ts;
        return;
    case 2u: /* nothing */
        *t0 = d->t_max + d->t_step + 5;
        *t1 = *t0 + 100;
        return;
    case 3u:
        *t0 = d->t_min - 7;
        *t1 = near_ts;
        return;
    case 4u:
        *t0 = near_ts;
        *t1 = d->t_max + 7;
        return;
    case 5u:
        *t0 = d->t_min + (int64_t)below((uint64_t)span);
        *t1 = *t0 + (int64_t)length;
        return;
    default:
        *t0 = near_ts - (int64_t)below(length + 1u);
        *t1 = *t0 + (int64_t)length;
    }
}

static const double PI = 3.14159265358979323846;

/* As www/app.js asks about its view, and about the pixel under the mouse: from the middle of the first unit to that of the last. */
static void random_view(double lon, double lat, char *out, size_t cap)
{
    const double world = 4294967296.0, z = (double)below(22u), pixel = ldexp(1.0, 24 - (int)z), across = ldexp(1.0, 8 + (int)z);
    const double w = below(4u) == 0u ? 1.0 : 1.0 + (double)below(1600u), h = w == 1.0 ? 1.0 : 1.0 + (double)below(1000u);
    const double x = floor((lon + 180.0) / 360.0 * across), y = floor((1.0 - asinh(tan(lat * PI / 180.0)) / PI) / 2.0 * across);
    const double x0 = fmax(0.0, x - floor(unit() * w)), y0 = fmax(0.0, y - floor(unit() * h));
    const double x1 = fmin(across, x0 + w) * pixel - 0.5, y1 = fmin(across, y0 + h) * pixel - 0.5;
    snprintf(out, cap, "%.9f,%.9f,%.9f,%.9f", (x0 * pixel + 0.5) / world * 360.0 - 180.0,
             atan(sinh(PI * (1.0 - 2.0 * y1 / world))) * 180.0 / PI, x1 / world * 360.0 - 180.0,
             atan(sinh(PI * (1.0 - 2.0 * (y0 * pixel + 0.5) / world))) * 180.0 / PI);
}

static void random_box(const struct data *d, double lon, double lat, char *out, size_t cap)
{
    const double w = 360.0 * pow(10.0, -6.0 * unit()), h = w * (0.2 + unit());
    if (below(3u) == 0u)
        random_view(lon, lat, out, cap);
    else if (below(16u) == 0u) /* the page asks for the times of all points like this */
        snprintf(out, cap, "-180,-85.05112877980659,180,85.05112877980659");
    else if (below(16u) == 0u)
        snprintf(out, cap, "%.9f,%.9f,%.9f,%.9f", d->box[0], d->box[1], d->box[2], d->box[3]);
    else {
        const double west = w * unit(), south = h * unit(), east = w * unit(), north = h * unit(); /* nor which argument: so all compilers ask about the same boxes */
        snprintf(out, cap, "%.6f,%.6f,%.6f,%.6f", fmax(-180.0, lon - west), fmax(-85.05, lat - south), fmin(180.0, lon + east), fmin(85.05, lat + north));
    }
}

/* A text as part of a parameter's value. */
static void escaped(char *out, size_t size, const char *text)
{
    size_t n = strlen(out);
    for (; *text != '\0' && n + 4u < size; text++)
        n += (size_t)snprintf(out + n, size - n, strchr("-_.", *text) != NULL || (*text >= '0' && *text <= '9') || (*text >= 'a' && *text <= 'z') ? "%c" : "%%%02X",
                              (unsigned char)*text);
}

static void random_zones(const struct data *d, struct question *q)
{
    const struct zones *z = &d->zones[q->set = (int)below((uint64_t)d->sets)];
    const uint64_t steps = d->has_time ? (uint64_t)((d->t_max - d->t_min) / d->t_step) + 1u : 1u;
    q->format = below(10u) == 0u ? "gpzone" : below(2u) == 0u ? "json" : "csv";
    if (below(3u) == 0u && z->ids > 0)
        escaped(q->zone, sizeof q->zone, below(20u) == 0u ? "nobody" : z->id[below((uint64_t)z->ids)]);
    if (below(3u) != 0u) /* from a few numbers for each zone to more than there may be */
        q->every = d->has_time ? (uint64_t)d->t_step * (1u + steps / (1u + below(below(9u) == 0u ? steps : 100u))) : below(3u);
    if (below(30u) == 0u)
        q->every++;
    if (d->exact && q->has_time && below(4u) != 0u) { /* a table refuses windows that cut a time step: most of these don't */
        q->t0 -= q->t0 > d->grid && q->t0 <= d->t_max ? (q->t0 - d->grid) % d->t_step : 0;
        q->t1 += q->t1 > d->grid && q->t1 <= d->t_max ? d->t_step - 1 - (q->t1 - d->grid) % d->t_step : 0;
    }
}

/* One or two conditions on the points' values: some names, or numbers from one to another. */
static void random_conditions(const struct data *d, struct question *q)
{
    const int first = (int)below((uint64_t)d->column_count), n = d->column_count > 1 && below(3u) == 0u ? 2 : 1;
    char text[400] = "";
    for (int i = 0; i < n; i++) {
        const struct asked_column *c = &d->columns[(first + i) % d->column_count];
        size_t at = strlen(text);
        at += (size_t)snprintf(text + at, sizeof text - at, "%s%s:", i > 0 ? ";" : "", c->name);
        if (below(12u) == 0u) {
            snprintf(text + at, sizeof text - at, "%s", c->is_names || below(2u) == 0u ? "" : "any"); /* those without a value, or with any */
        } else if (c->is_names && c->count > 0) {
            for (int left = 1 + (int)below(3u), k = (int)below((uint64_t)c->count); left > 0 && k < c->count; left--, k += 1 + (int)below(3u)) {
                for (const char *s = c->names[k]; *s != '\0' && at + 5u < sizeof text; s++) /* in this language, too, %XX is a byte of a name */
                    at += (size_t)snprintf(text + at, sizeof text - at, strchr(",;:%.", *s) != NULL ? "%%%02X" : "%c", (unsigned char)*s);
                at += (size_t)snprintf(text + at, sizeof text - at, ",");
            }
            text[at - 1u] = '\0'; /* the last comma */
        } else if (!c->is_names) {
            const double from = c->low + pow(unit(), 3.0) * (c->high - c->low), to = from + pow(unit(), 2.0) * (c->high - from);
            if (below(4u) != 0u)
                at += (size_t)snprintf(text + at, sizeof text - at, "%.*f", c->decimals, from);
            at += (size_t)snprintf(text + at, sizeof text - at, "..");
            if (below(4u) != 0u)
                snprintf(text + at, sizeof text - at, "%.*f", c->decimals, to);
        }
    }
    escaped(q->where, sizeof q->where, text);
}

static void random_values(const struct data *d, struct question *q)
{
    for (int tries = 0; tries < 3 && q->of[0] == '\0'; tries++) {
        const struct asked_column *c = &d->columns[below((uint64_t)d->column_count)];
        snprintf(c->is_names && below(2u) == 0u ? q->by : q->of, sizeof q->of, "%s", c->name); /* of a column of names: how many different ones */
    }
    if (q->by[0] != '\0' && below(3u) == 0u)
        q->limit = 1u + (uint32_t)below(9u);
    if (q->by[0] == '\0' && below(2u) == 0u) /* up to more spans of time than there may be */
        q->every = 1u + (uint64_t)((double)(d->t_max - d->t_min + 1) * pow(10.0, -5.5 * unit()));
    q->format = below(3u) == 0u ? "csv" : NULL;
}

static void random_question(const struct data *d, struct question *q)
{
    static const uint32_t BINS[3] = {64u, 128u, 256u};
    static const enum kind KIND[20] = {TILE, TILE, TILE, TILE, TILE, TILE, TILE, TILE, TILE, COUNT, COUNT, COUNT, HISTOGRAM, HOTSPOTS, HOTSPOTS, EXPORT, COUNT, COUNT, HISTOGRAM, EXPORT};
    const int which = (int)below(20u);
    memset(q, 0, sizeof *q);
    q->kind = d->sets > 0 && below(5u) == 0u ? ZONAL : d->column_count > 0 && below(6u) == 0u ? VALUES : below(100u) == 0u ? (below(2u) == 0u ? DESCRIPTION : TILEJSON) : KIND[which];
    q->method = below(25u) == 0u ? "HEAD" : "GET";
    q->version = d->v[0] == '\0' || below(8u) != 0u ? 0 : below(8u) == 0u ? 2 : 1;
    double lon, lat;
    random_place(d, &lon, &lat);
    q->has_time = d->has_time && below(3u) != 0u;
    if (q->has_time)
        random_times(d, &q->t0, &q->t1);
    q->has_diff = q->has_time && below(4u) == 0u;
    if (q->has_diff)
        random_times(d, &q->t0b, &q->t1b);
    if (q->kind == TILE) {
        q->z = (unsigned)below(25u);
        const double n = (double)(UINT32_C(1) << q->z), rad = lat * PI / 180.0;
        q->x = (uint32_t)fmin(n - 1.0, fmax(0.0, (lon + 180.0) / 360.0 * n));
        q->y = (uint32_t)fmin(n - 1.0, fmax(0.0, (1.0 - log(tan(rad) + 1.0 / cos(rad)) / PI) / 2.0 * n));
        q->png = which >= 5;
        q->max = q->png && below(3u) == 0u ? 1u + (uint32_t)below(1000u) : 0u;
        if (!q->png && d->column_count > 0 && below(3u) == 0u)
            for (int i = 0; i < d->column_count; i++)
                if ((!d->columns[i].is_names || below(3u) == 0u) && q->of[0] == '\0')
                    snprintf(q->of, sizeof q->of, "%s", d->columns[i].name);
    }
    if (d->column_count > 0 && below(q->kind == VALUES ? 2u : 5u) == 0u && (q->kind == TILE || q->kind == COUNT || q->kind == EXPORT || q->kind == VALUES))
        random_conditions(d, q);
    if (q->kind == ZONAL)
        random_zones(d, q);
    if (q->kind == VALUES)
        random_values(d, q);
    if (q->kind == TILE || q->kind == ZONAL || q->kind == DESCRIPTION || q->kind == TILEJSON || (q->kind == VALUES && below(4u) == 0u))
        return;
    q->poly = q->kind == VALUES ? below(3u) == 0u : which >= 16;
    random_box(d, lon, lat, q->shape, sizeof q->shape);
    q->bins = q->kind == HISTOGRAM ? BINS[below(3u)] : 0u;
    q->k = q->kind == HOTSPOTS ? 1u + (uint32_t)below(8u) : 0u;
    if (q->kind == EXPORT)
        q->limit = 1u + (uint32_t)below(below(4u) == 0u ? 20000u : 200u);
    q->include_time = q->kind == EXPORT && d->has_time && below(2u) == 0u;
    q->include_values = q->kind == EXPORT && d->column_count > 0 && below(2u) == 0u;
    if (q->poly) { /* a star, whose rays never cross */
        const double r = 60.0 * pow(10.0, -5.0 * unit());
        const int corners = 3 + (int)below(9u);
        size_t at = 0u;
        for (int i = 0; i < corners; i++) {
            const double angle = 2.0 * PI * (i + 0.8 * unit()) / corners, ray = r * (0.3 + unit());
            at += (size_t)snprintf(q->shape + at, sizeof q->shape - at, "%s%.6f,%.6f", i > 0 ? "," : "",
                                   fmin(180.0, fmax(-180.0, lon + ray * cos(angle))), fmin(85.05, fmax(-85.05, lat + ray * sin(angle))));
        }
    }
}

/* The question before, about another time: as a page asks when somebody drags one end of its timeline. */
static void next_question(const struct data *d, struct question *q)
{
    if (q->target[0] == '\0' || !d->has_time || q->kind == HISTOGRAM || q->kind == DESCRIPTION || q->kind == TILEJSON || below(3u) != 0u) {
        random_question(d, q);
        write_down(d, q);
        return;
    }
    const struct question was = *q;
    random_times(d, &q->t0, &q->t1);
    q->tags[0] = '\0';
    q->has_time = 1;
    if (was.has_time && below(4u) == 0u)
        q->has_time = q->has_diff = 0;
    else if (was.has_time && below(2u) == 0u)
        q->t0 = was.t0 < q->t1 ? was.t0 : q->t1;
    else if (was.has_time)
        q->t1 = was.t1 > q->t0 ? was.t1 : q->t0;
    write_down(d, q);
}

#define WRONG_TABLE (-99)

static int request(struct gpsw_ds *ds, const struct question *q)
{
    return gpsw_ask(ds, q->method, q->target, q->tags, "https", "maps.example");
}

/* As the page's worker does it: the first question about a set of zones on the server opens its tables, in each of its runs, until nothing of
 * their beginnings is missing. */
static int ask(struct data *d, struct gpsw_ds *ds, const struct question *q)
{
    const int status = request(ds, q);
    if (status != ASK_ZONES_FIRST || ds != d->there)
        return status;
    const struct zones *z = &d->zones[q->set];
    if (strcmp(gpsw_last_error(), z->name) != 0)
        die("%s: the reader wants the zones '%s'", q->target, gpsw_last_error());
    const int rc = gpsw_zone_open(ds, z->name, z->there, NULL);
    if (rc != 0 && gpsw_remote_missing() == 0u && !gpsw_remote_damaged())
        return WRONG_TABLE;
    return rc == 0 ? request(ds, q) : ASK_ZONES_FIRST;
}

struct answer {
    int status;
    uint32_t len;
    char *bytes;
    char head[640], error[330]; /* the lines about it, or what was wrong */
};

/* The reader leaves out the tracks of a file on a server: that is the only thing in which the two describe themselves differently. Returns 1 if there were any. */
static int tracks_left_out; /* by the dataset that is asked: then its descriptions have different ETags, too */

static int leave_out_tracks(char *text)
{
    static const char KEY[] = ",\"tracks\":\"";
    char *const at = strstr(text, KEY);
    if (at == NULL)
        return 0;
    const char *const end = strchr(at + sizeof KEY - 1u, '"') + 1;
    memmove(at, end, strlen(end) + 1u);
    return 1;
}

static void take_answer(struct answer *a, const struct question *q, int status)
{
    const int is_error = status != 200 && status != 304;
    a->status = status;
    a->len = gpsw_out_len();
    a->bytes = answer_text();
    snprintf(a->head, sizeof a->head, "%s", gpsw_head());
    if (tracks_left_out && (q->kind == DESCRIPTION || q->kind == TILEJSON)) {
        char *const tag = strstr(a->head, "ETag: ");
        if (tag != NULL)
            memmove(tag, tag + strcspn(tag, "\n") + 1u, strlen(tag + strcspn(tag, "\n") + 1u) + 1u);
        if (a->len != 0u && leave_out_tracks(a->bytes))
            a->len = (uint32_t)strlen(a->bytes);
    }
    snprintf(a->error, sizeof a->error, "%s", is_error ? gpsw_last_error() : "");
    if ((a->len != 0u) != (status == 200 && strcmp(q->method, "HEAD") != 0) || (a->head[0] == '\0') != is_error || (is_error && ((status < 400 && status != ASK_ZONES_FIRST) || a->error[0] == '\0')))
        die("%s %s: %d with %" PRIu32 " bytes, '%s', '%s'", q->method, q->target, status, a->len, a->head, a->error);
}

static const char *text_of(const struct answer *a)
{
    return a->bytes[0] >= ' ' && a->bytes[0] < 127 ? a->bytes : "(not text)";
}

static int same_answer(const struct answer *a, const struct answer *b)
{
    return a->status == b->status && a->len == b->len && memcmp(a->bytes, b->bytes, a->len) == 0 && strcmp(a->head, b->head) == 0 &&
           strcmp(a->error, b->error) == 0;
}

static void must_be_the_same(const char *data, const struct question *q, const struct answer *here, const struct answer *there)
{
    if (!same_answer(here, there))
        die("%s: %s %s %s: other answers\nhere:  %d, %" PRIu32 " bytes %s%s%.300s\nthere: %d, %" PRIu32 " bytes %s%s%.300s", data, q->method, q->target, q->tags,
            here->status, here->len, here->head, here->error, text_of(here), there->status, there->len, there->head, there->error, text_of(there));
}

enum outcome { ANSWERED, SPOILED, GIVEN_UP };

/* Asks the dataset on the server as often as it takes. SPOILED: it says that something is wrong, and that stays so. GIVEN_UP: the
 * page doesn't want the answer any more. Whatever the last run left behind then must not matter to the next question. */
static enum outcome ask_there(struct data *d, const struct question *q, struct answer *got, uint64_t *rounds)
{
    const uint64_t wrong_before = wrong_total;
    for (uint64_t round = 0u;; round++) {
        const uint64_t wrong = wrong_total;
        begin();
        const int rc = ask(d, d->there, q);
        *rounds = round;
        if (gpsw_remote_missing() == 0u && !gpsw_remote_damaged()) {
            if (rc == WRONG_TABLE && lasting)
                return SPOILED;
            if (rc == WRONG_TABLE)
                die("%s: %s", q->target, gpsw_last_error());
            take_answer(got, q, rc);
            return ANSWERED;
        }
        if (gpsw_remote_damaged() && wrong_total == wrong) {
            if (lying)
                return SPOILED;
            die("%s: something is wrong, but the reader doesn't say what: %s", q->target, gpsw_last_error());
        }
        if (want_count == 0u && wrong_total == wrong)
            die("%s: something is missing, but nothing is asked for", q->target);
        if (lasting && wrong_total - wrong_before >= 3u)
            return SPOILED;
        if (below(50u) == 0u)
            return GIVEN_UP;
        if (round == 5000u)
            die("%s: no answer after %" PRIu64 " rounds", q->target, round);
        deliver();
    }
}

#endif
