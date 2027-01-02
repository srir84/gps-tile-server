/* fault_values.c: points with values (step 50), also name by name (step 51), while memory, a read, a write or a temporary file is refused, one after the other: their
 * import, a build and a merge of two files, questions, checks and manifests. Each run gives what is right, or an error that fits; and nothing is lost, open or left behind.
 * And the server's questions of each kind, which end because they take too long and are asked once more (step 52).
 * catches: numbers added up from a block that was never read; a list of names that is used, freed twice or forgotten after its join failed; a full disk that
 * nobody hears of; a question that goes wrong because the one before it failed, or was broken off. */
#undef free /* what this test takes for itself doesn't count as the program's */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../include/gpstiles.h"
#include "../zone_bytes.h"
#include "answer.h"
#include "arrow_abi.h"
#include "build.h"
#include "cache.h"
#include "columns.h"
#include "fault_inject.h"
#include "geo.h"
#include "gpt2.h"
#include "import.h"
#include "manifest.h"
#include "measure.h"
#include "pts.h"
#include "radix.h"
#include "sweeps.h"
#include "sys.h"
#include "threadctx.h"
#include "tilefile.h"
#include "values.h"
#include "verify.h"
#include "zones.h"
#include "ztable.h"

enum { PARTS = 2, ROWS = 6000, NAMES = 420, STEP = 60, ANCHOR = 1699999980, START = 1700000040 };

/* ---- Every fault, one after the other */

struct job {
    int (*run)(void *with); /* 1: it worked, and all is right; 0: it was refused, for a reason that fits. Anything else ends the test there */
    void *with;
    int worked;
};

static struct {
    const char *what;
    uint64_t n;
    int sticky;
    enum fi_class cls;
    enum fi_action act;
} now;

static void wrong(const char *how)
{
    char text[400];
    snprintf(text, sizeof text, "%s (kind of call %d, kind of fault %d)", how, (int)now.cls, (int)now.act);
    failf(now.what, now.n, now.sticky, text);
}

/* In a thread of its own: what a thread keeps for the next question goes when it ends. */
static void *run_job(void *arg)
{
    struct job *const j = arg;
    j->worked = j->run(j->with);
    return NULL;
}

/* Each of the first and each of the last calls fails once, and some of those between them: thousands of rows are written one like the other. */
static uint64_t next_call(uint64_t n, uint64_t calls)
{
    enum { EACH = 50 };
    const uint64_t far = calls / EACH;
    return n < EACH || calls <= 3u * EACH || n + far > calls - EACH ? n + 1u : n + far;
}

/* STREAMS: it reads its input as a stream, where a short read is an error; WHOLE: and that can't tell an early end from the right one. FEW: only the
 * usual faults. THREADS: several threads work on it, and one of them, or each, may be refused. */
enum { STREAMS = 1, WHOLE = 2, FEW = 4, THREADS = 8 };

static void sweep(const char *what, int (*run)(void *with), void *with, unsigned how)
{
    static const struct {
        enum fi_class cls;
        enum fi_action act;
        int sticky, copes; /* copes: such a thing happens, and the program goes on */
    } mode[] = {{FI_ALLOC, FI_ACT_ENOMEM, 0, 0}, {FI_PREAD, FI_ACT_EIO, 0, 0},   {FI_WRITE, FI_ACT_ENOSPC, 0, 0}, {FI_TMPFILE, FI_ACT_ENOSPC, 0, 0}, {FI_ALLOC, FI_ACT_ENOMEM, 1, 0},
                {FI_PREAD, FI_ACT_EOF, 0, 0},     {FI_PREAD, FI_ACT_SHORT, 0, 1}, {FI_PREAD, FI_ACT_EINTR, 0, 1},  {FI_WRITE, FI_ACT_ONCE, 0, 0},
                {FI_THREAD, FI_ACT_EIO, 0, 1},    {FI_THREAD, FI_ACT_EIO, 1, 1}};
    const int helped = (how & THREADS) != 0u && radix_processors(NULL) >= 4u; /* with fewer a question has no thread but its own (parallel.c) */
    uint64_t calls[FI_CLASS_N] = {0};
    for (size_t m = 0u; m < ((how & FEW) != 0u ? 4u : sizeof mode / sizeof mode[0]); m++) {
        if ((mode[m].act == FI_ACT_EOF && (how & WHOLE) != 0u) || (mode[m].copes && (how & STREAMS) != 0u) || (mode[m].cls == FI_THREAD && (how & THREADS) == 0u))
            continue;
        for (uint64_t n = m == 0u ? 0u : 1u;; n = next_call(n, calls[mode[m].cls])) { /* 0: nothing fails */
            struct job j = {.run = run, .with = with};
            pthread_t t;
            now.what = what, now.n = n, now.sticky = mode[m].sticky, now.cls = mode[m].cls, now.act = mode[m].act;
            const int fds = fi_open_fds();
            fi_reset_all();
            fi_set_force_single_thread((how & THREADS) == 0u);
            fi_watch_memory();
            if (n > 0u)
                fi_arm(mode[m].cls, n, mode[m].sticky, mode[m].act);
            if (pthread_create(&t, NULL, run_job, &j) != 0 || pthread_join(t, NULL) != 0)
                wrong("no thread");
            const uint64_t injected = fi_injected(mode[m].cls);
            const int64_t held = fi_still_held();
            for (int c = 0; c < FI_CLASS_N && n == 0u; c++)
                calls[c] = fi_calls((enum fi_class)c);
            fi_disarm();
            g_total_sweeps++;
            g_total_faults_injected += injected;
            if (held != 0) {
                char lost[64];
                snprintf(lost, sizeof lost, "%" PRId64 " bytes of memory aren't given back", held);
                wrong(lost);
            }
            if (fi_open_fds() != fds)
                wrong("a file stays open");
            if (!j.worked && (injected == 0u || mode[m].copes))
                wrong(injected == 0u ? "refused, though nothing failed" : "refused because of a short or interrupted read, or of a thread that can't be made");
            if (n == 0u && helped != (calls[FI_THREAD] != 0u))
                wrong("not as many threads as it should have");
            if (n > 0u && injected == 0u)
                break;
        }
    }
}

/* The error that belongs to what was refused. EOF: whoever reads is told nothing at all, and may say anything but that memory is missing. */
static int fits(int memory, int file, int error)
{
    if (now.cls == FI_ALLOC ? !memory : now.act == FI_ACT_EOF ? memory : !file) {
        char text[80];
        snprintf(text, sizeof text, "error %d isn't the one that happened", error);
        wrong(text);
    }
    return 0;
}

static int says(const char *error)
{
    if (error[0] == '\0' || (now.cls == FI_ALLOC) != (strstr(error, "memory") != NULL)) {
        char text[320];
        snprintf(text, sizeof text, "it says \"%s\"", error);
        wrong(text);
    }
    return 0;
}

static FILE *own_file(void)
{
    FILE *const f = tmpfile();
    if (f == NULL)
        wrong("no temporary file");
    return f;
}

/* What a run has written against what it should have; the first run says what that is. */
struct bytes {
    unsigned char *data;
    size_t size;
};

static void same(FILE *f, struct bytes *want)
{
    struct bytes got = {NULL, 0u};
    if (fflush(f) != 0 || (got.data = read_stream_all(f, &got.size)) == NULL)
        wrong("the result can't be read");
    if (want->data == NULL) {
        *want = got;
        return;
    }
    if (got.size != want->size || memcmp(got.data, want->data, got.size) != 0)
        wrong("it says that all is well, but the result is another one");
    free(got.data);
}

/* ---- Import */

struct part {
    FILE *text, *points;
    struct bytes want;
    FILE *raw, *names; /* the same rows as raw records, whose names stand in a list of their own */
};

static int name_of(uint32_t i, char *out, size_t size)
{
    int n = snprintf(out, size, "%03u ", (unsigned)(i * 7u % 1000u));
    for (; n < 170 + (int)(i % 30u); n++)
        out[n] = (char)('a' + (i + (uint32_t)n) % 26u);
    out[n] = '\0';
    return n;
}

/* Rows of text: a place, a time, a speed (some have none) and one of 280 names; the two files have 140 of them in common. */
static void write_text(struct part *p, uint32_t file)
{
    p->text = own_file();
    for (uint32_t i = file; i < ROWS; i += PARTS) {
        char name[COLUMN_TEXT + 1u], speed[16] = "";
        (void)name_of(i / PARTS * 11u % 280u + file * 140u, name, sizeof name);
        if (i % 9u != 0u)
            snprintf(speed, sizeof speed, "%u.%u", (unsigned)(i * 7u % 102u), (unsigned)(i % 10u));
        if (fprintf(p->text, "%.5f,%.5f,%" PRId64 ",%s,%s\n", 5.0 + (i * 37u % 1000u) / 500.0, 50.0 + (i * 91u % 1000u) / 700.0, START + (int64_t)(file * 3600u + i * 13u % 3600u), speed, name) < 0)
            wrong("no room for the rows");
    }
    if (fflush(p->text) != 0)
        wrong("no room for the rows");
}

/* The rows of write_text() with a double for each number: field 4 is the name's, field 6 the speed. The names are numbered as they come, as an import does it. */
static void write_raw(struct part *p)
{
    static char seen[ROWS][COLUMN_TEXT + 1u];
    char line[400];
    uint32_t names = 0u;
    p->raw = own_file();
    p->names = own_file();
    rewind(p->text);
    while (fgets(line, sizeof line, p->text) != NULL) {
        double field[6] = {0.0, 0.0, 0.0, 0.0, 1e99, 0.0};
        unsigned char rec[sizeof field];
        char *at = line;
        for (int i = 0; i < 4; i++) {
            char *end = NULL;
            field[i == 3 ? 5 : i] = strtod(at, &end);
            if (i == 3 && end == at)
                field[5] = strtod("nan", NULL);
            at = end + 1;
        }
        at[strcspn(at, "\n")] = '\0';
        uint32_t k = 0u;
        while (k < names && strcmp(seen[k], at) != 0)
            k++;
        if (k == names) {
            snprintf(seen[names++], sizeof seen[0], "%s", at);
            if (fprintf(p->names, "%s\n", at) < 0)
                wrong("no room for the names");
        }
        field[3] = k + 1.0;
        for (unsigned i = 0u; i < 6u; i++) {
            uint64_t bits = 0u;
            memcpy(&bits, &field[i], sizeof bits);
            bits = i == 2u ? (uint64_t)(int64_t)field[2] : bits;
            for (unsigned b = 0u; b < 8u; b++)
                rec[8u * i + b] = (unsigned char)(bits >> 8u * b);
        }
        if (fwrite(rec, 1u, sizeof rec, p->raw) != sizeof rec)
            wrong("no room for the records");
    }
    if (names != 280u || fflush(p->raw) != 0 || fflush(p->names) != 0)
        wrong("no room for the records");
}

static int import_rows(struct part *p, int raw)
{
    static const struct import_options rows = {.lon_col = 1u, .lat_col = 2u, .delim = ',', .time_col = 3u}, records = {.raw_bytes = 48u};
    static const unsigned char room[PTS_HEAD];
    struct import_values v = {.columns = {.n = 2u, .c = {{.name = "speed", .decimals = 1u, .most = 1023u}, {.name = "type", .category = 1, .lowest = 1, .most = 1000u}}}, .col = {raw ? 6u : 4u, raw ? 4u : 5u}};
    struct import_counts counts = {0};
    struct import_diag diag = {0};
    FILE *const out = own_file(), *const in = raw ? p->raw : p->text;
    char why[200] = "";
    (void)columns_lay_out(&v.columns);
    rewind(in);
    errno = 0;
    int rc = sys_fwrite(room, 1u, sizeof room, out) == sizeof room ? import_stream_values(in, out, raw ? &records : &rows, &v, &counts, &diag) : -1;
    if (rc == 0 && raw) {
        rewind(p->names);
        if (import_read_names(p->names, &v, why, sizeof why) != 0) {
            import_values_free(&v);
            (void)sys_fclose(out);
            return says(why);
        }
    }
    if (rc == 0) {
        struct pts_head h = {.points = counts.imported, .first = v.first, .last = v.last};
        import_values_end(&v);
        errno = 0;
        rc = pts_finish(out, &h, &v.columns);
        rc = rc == 0 && sys_fflush(out) != 0 ? -1 : rc;
    }
    const int error = errno;
    import_values_free(&v);
    if (rc == 0 && (counts.imported != ROWS / PARTS || v.full != NULL))
        wrong("rows are missing");
    if (rc == 0)
        same(out, &p->want);
    (void)sys_fclose(out);
    return rc == 0 ? 1 : fits(rc == -2 || (rc == -1 && error == ENOMEM), rc == -1 && error != 0 && error != ENOMEM, rc);
}

static int import_job(void *with)
{
    return import_rows(with, 0);
}

static int import_raw_job(void *with)
{
    return import_rows(with, 1);
}

/* ---- Build */

struct building {
    struct part *part; /* [PARTS] */
    size_t from, parts;
    struct build_finish_opts opts;
    size_t chunk;
    struct bytes want;
};

static int build_job(void *with)
{
    struct building *const k = with;
    struct columns its[PARTS] = {{0}}, all = {0};
    struct columns_map map[PARTS] = {{{0}}};
    struct pts_head head[PARTS] = {{0}};
    const struct columns *each[PARTS];
    enum build_status st = BUILD_OK;
    int64_t first = INT64_MAX, last = INT64_MIN;
    size_t other = 0u, used = 0u;
    for (size_t i = 0u; i < k->parts && st == BUILD_OK; i++) {
        struct part *const p = &k->part[k->from + i];
        rewind(p->points);
        errno = 0;
        const int rc = pts_decode_head(p->want.data, p->want.size, &head[i]) != 0 ? -3 : pts_read_columns(fileno(p->points), &head[i], &its[i]);
        st = rc == 0 ? BUILD_OK : rc == -2 ? BUILD_NO_MEMORY : BUILD_READ_ERROR;
        if (rc == -3)
            wrong("a list of columns that was cut isn't broken: it can't be read");
        each[i] = &its[i];
        first = head[i].first < first ? head[i].first : first;
        last = head[i].last > last ? head[i].last : last;
    }
    if (st == BUILD_OK && columns_join(each, k->parts, &all, map, &other) != 0)
        st = BUILD_NO_MEMORY;
    FILE *const runs = st == BUILD_OK ? sys_tmpfile() : NULL, *const out = own_file();
    struct build *const b = runs != NULL ? build_start(k->chunk, runs) : NULL;
    struct build_header h;
    st = st != BUILD_OK ? st : runs == NULL ? BUILD_TEMP_ERROR : b == NULL ? BUILD_NO_MEMORY : build_set_values(b, &all, first, last, &k->opts);
    for (size_t i = 0u; i < k->parts && st == BUILD_OK; i++)
        st = build_add_values(b, k->part[k->from + i].points, k->part[k->from + i].want.size, &its[i], &map[i]);
    if (st == BUILD_OK)
        st = build_finish_opts(b, out, &k->opts, &h, &used);
    if (st == BUILD_OK && sys_fflush(out) != 0)
        st = BUILD_WRITE_ERROR;
    build_free(b);
    for (size_t i = 0u; i < k->parts; i++) {
        columns_free(&its[i]);
        columns_map_free(&map[i]);
    }
    if (st == BUILD_OK && (h.count != ROWS / PARTS * k->parts || used < 3u || all.c[1].names != (k->parts == 1u ? 280u : NAMES)))
        wrong("points, runs or names are missing");
    columns_free(&all);
    if (st == BUILD_OK)
        same(out, &k->want);
    (void)sys_fclose(out);
    if (runs != NULL)
        (void)sys_fclose(runs);
    return st == BUILD_OK ? 1 : fits(st == BUILD_NO_MEMORY, st == BUILD_READ_ERROR || st == BUILD_TEMP_ERROR || st == BUILD_WRITE_ERROR || st == BUILD_BAD_INPUT, (int)st);
}

static void must_verify(const char *path, int tracks)
{
    struct verify_result r = {.status = VERIFY_OK};
    if (tilefile_verify_path(path, &r) != VERIFY_OK || r.columns != 2u || r.has_tracks != tracks) {
        fprintf(stderr, "%s: %s: %s\n", path, r.section, r.message);
        wrong("the file isn't right");
    }
}

/* ---- Merge */

struct merging {
    const char *in[PARTS], *out, *dir;
    struct manifest_merge_opts opts;
    const struct bytes *want;
};

static int merge_job(void *with)
{
    struct merging *const k = with;
    uint64_t points = 0u, size = 0u;
    char err[256] = "";
    (void)unlink(k->out);
    const int rc = manifest_cmd_merge_to_gpt2(k->in, PARTS, k->out, &k->opts, &points, &size, err, sizeof err);
    fi_assert_no_tmp(k->dir, now.what, now.n);
    FILE *const f = fopen(k->out, "rb");
    if ((rc == 0) != (f != NULL))
        wrong(rc == 0 ? "there is no result" : "a refused merge leaves a file behind");
    if (f != NULL) {
        struct bytes want = *k->want;
        same(f, &want);
        fclose(f);
    }
    return rc == 0 ? 1 : says(err);
}

/* ---- Questions */

struct answers {
    uint64_t points[2][NAMES + 1], with[2][NAMES + 1], sum[2][NAMES + 1], pass[2], values[2];
    uint32_t least[2][NAMES + 1], most[2][NAMES + 1];
};

struct asking {
    const char *path;
    int cached;
    struct answers want;
    int known;
};

/* Adds up, by name, the speeds of the points that some names and speeds let through, and then reads what each point has. 0, or an error of the cursor. */
static enum gpt2_err_code ask(const struct tilefile *tf, struct answers *a)
{
    static const char some[] = "speed:3..77.7;type:any";
    const struct columns *const cs = &gpt2_values(tf->v2)->columns;
    enum gpt2_err_code code = GPT2_OK;
    memset(a, 0, sizeof *a);
    memset(a->least, 0xff, sizeof a->least);
    for (unsigned order = 0u; order < 2u && code == GPT2_OK; order++) {
        struct conditions where = {0};
        char why[128];
        const char *unknown = NULL;
        struct gpt2_cursor *const c = gpt2_cursor_new(tf->v2);
        const int rc = conditions_read(cs, some, &where, &unknown, why, sizeof why);
        if (rc == -1)
            wrong(why);
        if (c == NULL || rc != 0)
            code = GPT2_E_NOMEM;
        struct values_ask sums = {.c = c, .order = order, .where = &where, .of = &cs->c[0], .by = &cs->c[1],
                                  .sums = {.points = a->points[order], .with = a->with[order], .sum = a->sum[order], .least = a->least[order], .most = a->most[order]}};
        struct values_ask pass = {.c = c, .order = order, .where = &where}, read = {.c = c, .order = order};
        for (uint64_t b = 0u, blocks = code == GPT2_OK ? gpt2_values(tf->v2)->blocks[order] : 0u; b < blocks && code == GPT2_OK; b++) {
            static unsigned char let[VALUES_BLOCK];
            static uint64_t value[VALUES_BLOCK];
            const uint32_t n = gpt2_block_points(tf->v2, order, b);
            struct wm_run run[VALUES_BLOCK / 100u + 1u];
            size_t runs = 0u;
            for (uint32_t i = 0u; i < n; i += 100u) /* not all of a frame */
                run[runs++] = (struct wm_run){b * VALUES_BLOCK + i, n - i < 70u ? n - i : 70u, 0u};
            if (values_add(&sums, run, runs) != 0 || values_pass(&pass, b * VALUES_BLOCK, n, let) != 0 || values_read(&read, 3u, b * VALUES_BLOCK, n, value) != 0)
                code = gpt2_cursor_error(c)->code;
            for (uint32_t i = 0u; i < n && code == GPT2_OK; i++) {
                a->pass[order] = a->pass[order] * 31u + let[i];
                a->values[order] = a->values[order] * 31u + value[i];
            }
        }
        values_done(&sums);
        values_done(&pass);
        values_done(&read);
        conditions_free(&where);
        gpt2_cursor_free(c);
    }
    return code;
}

static int ask_job(void *with)
{
    static struct answers got;
    struct asking *const k = with;
    struct tilefile tf;
    const enum tilefile_status st = tilefile_open(k->path, &tf);
    if (st != TILEFILE_OK)
        return fits(st == TILEFILE_NO_MEMORY, st == TILEFILE_OPEN_ERROR || st == TILEFILE_CORRUPT, (int)st);
    struct blkcache *const cache = k->cached ? blkcache_new(16u) : NULL;
    if (cache != NULL)
        tilefile_set_cache(&tf, cache);
    enum gpt2_err_code code = ask(&tf, &got);
    if (code != GPT2_OK) { /* the file isn't to blame: asked once more, it answers */
        (void)fits(code == GPT2_E_NOMEM, code == GPT2_E_IO, (int)code);
        fi_disarm();
        if (ask(&tf, &got) != GPT2_OK)
            wrong("a question goes wrong because the one before it did");
    }
    if (!k->known)
        k->want = got;
    k->known = 1;
    if (memcmp(&got, &k->want, sizeof got) != 0)
        wrong("another answer");
    tilefile_set_cache(&tf, NULL);
    tilefile_close(&tf);
    blkcache_free(cache);
    return code == GPT2_OK;
}

struct checking {
    const char *path;
    int tracks;
};

static int verify_job(void *with)
{
    const struct checking *const k = with;
    struct verify_result r = {.status = VERIFY_OK};
    const enum verify_status st = tilefile_verify_path(k->path, &r);
    if (st == VERIFY_OK && (r.count != ROWS || r.columns != 2u || r.has_tracks != k->tracks))
        wrong("it verified something else");
    return st == VERIFY_OK ? 1 : fits(st == VERIFY_NO_MEMORY, st == VERIFY_IO_ERROR || st == VERIFY_CORRUPT || st == VERIFY_NOT_REGULAR, (int)st);
}

/* ---- Manifests */

struct managing {
    enum { OPEN, ADD, COMPACT, ROLLUP } op;
    const char *base, *dir, *more; /* base: the folder with the manifest before; dir: a copy of it, in which it is done; more: the segment to add */
};

/* How many segments the manifest has, whose points have both columns and all their names. */
static uint32_t segments_of(const char *path, int *rollup, enum fi_class cls)
{
    struct manifest *m = NULL;
    char err[256] = "";
    if (manifest_open(path, NULL, &m, err, sizeof err) != 0) {
        if (cls == FI_CLASS_N)
            wrong(err);
        return (uint32_t)says(err);
    }
    const uint32_t n = m->seg_count;
    uint64_t points = 0u;
    for (uint32_t i = 0u; i < n; i++) {
        points += m->segs[i].count;
        for (uint32_t k = 1u; k <= gpt2_values(m->segs[i].tf.v2)->columns.c[1].names; k++) {
            size_t a = 0u, b = 0u;
            const char *const its = column_text(&gpt2_values(m->segs[i].tf.v2)->columns.c[1], k, &a), *const ours = column_text(&m->columns.c[1], m->names[i].to[1][k], &b);
            if (a != b || memcmp(its, ours, a) != 0)
                wrong("a segment's name became another one");
        }
    }
    if (m->columns.n != 2u || (points != ROWS && points != ROWS / PARTS) || m->columns.c[1].names != (points == ROWS ? NAMES : 280u))
        wrong("the manifest has other points or names");
    *rollup = m->file_count > n;
    manifest_close(m);
    return n;
}

/* What a refused command must leave as it was. */
static void unchanged(const char *path, const char *before)
{
    struct bytes a = {NULL, 0u}, b = {NULL, 0u};
    a.data = fi_read_file_bytes(path, &a.size);
    b.data = fi_read_file_bytes(before, &b.size);
    if (a.data == NULL || b.data == NULL || a.size != b.size || memcmp(a.data, b.data, a.size) != 0)
        wrong("a refused command has changed the manifest");
    free(a.data);
    free(b.data);
}

/* The folder `to`, anew, with the files of `from`. The program never writes into a file that is there, so links do. */
static void copy_folder(const char *from, const char *to)
{
    DIR *const d = opendir(from);
    fi_rm_tree_shallow(to);
    if (d == NULL || mkdir(to, 0700) != 0)
        wrong("no folder");
    for (const struct dirent *e; (e = readdir(d)) != NULL;) {
        char a[512], b[512];
        snprintf(a, sizeof a, "%s/%s", from, e->d_name);
        snprintf(b, sizeof b, "%s/%s", to, e->d_name);
        if (e->d_name[0] != '.' && link(a, b) != 0)
            wrong("no copy of a file");
    }
    closedir(d);
}

static int manage_job(void *with)
{
    static const struct manifest_merge_opts opts = {.mem_bytes = 1u << 20};
    const struct managing *const k = with;
    char path[96], before[96], err[256] = "";
    struct manifest_commit_info info = {0};
    uint32_t segments = 0u;
    int rollup = 0, rc = -1;
    snprintf(before, sizeof before, "%s/m.gpsm", k->base);
    if (k->op == OPEN)
        return segments_of(before, &rollup, now.cls) != 0u;
    copy_folder(k->base, k->dir);
    snprintf(path, sizeof path, "%s/m.gpsm", k->dir);
    if (k->op == ADD)
        rc = manifest_cmd_add(path, &k->more, 1u, &info, err, sizeof err);
    else if (k->op == COMPACT)
        rc = manifest_cmd_merge_compact(path, NULL, &opts, &info, &segments, err, sizeof err);
    else
        rc = manifest_cmd_rollup(path, &opts, &info, err, sizeof err);
    fi_disarm();
    fi_assert_no_tmp(k->dir, now.what, now.n);
    if (rc != 0)
        unchanged(path, before);
    segments = segments_of(path, &rollup, FI_CLASS_N);
    if (segments != (k->op == COMPACT ? (rc == 0 ? 1u : 2u) : k->op == ADD ? (rc == 0 ? 2u : 1u) : 2u) || rollup != (rc == 0 && k->op == ROLLUP))
        wrong("the manifest has other files");
    return rc == 0 ? 1 : says(err);
}

/* ---- Questions as the server and the command line ask them */

struct rows {
    uint64_t n, sum;
};

enum { ASKED = 6 };
struct asked {
    uint64_t points, tiled;
    struct rows rows;
    char said[ASKED][200000];
    uint64_t tracked; /* the rows name by name, if the file has them so */
};

struct measuring {
    const char *path; /* a file, or a manifest */
    unsigned shares;  /* 1: no question is cut into shares; 0: nearly each one is, see SHARE_NS in the Makefile */
    int way;          /* 3: whatever can be asked name by name is */
    struct asked want;
    int known;
};

static uint64_t mix(uint64_t sum, uint64_t v)
{
    return (sum ^ v) * UINT64_C(0x9E3779B97F4A7C15) + (sum >> 29);
}

static int add_row(const struct area_row *row, void *ctx)
{
    struct rows *const all = ctx;
    all->n++;
    all->sum = mix(mix(mix(mix(all->sum, row->x), row->y), (uint64_t)row->time), row->values);
    return 0;
}

/* Only the first ones of each name in ten minutes; and before anybody gets a row, how many there will be. */
static int ask_tracks(const struct tilefile *tf, const struct manifest *m, const struct measure *q, struct asked *a, char *why, size_t size)
{
    struct rows got = {0};
    for (unsigned i = 0u; i < 3u; i++) {
        const struct measure_list list = {.times = 1, .values = 1, .tracks = 1, .every = i == 0u ? 0u : 600u, .limit = 900u, .row = i == 1u ? NULL : add_row, .ctx = &got};
        uint64_t n = 0u;
        const uint64_t before = got.n;
        const int rc = measure_rows(tf, m, q, &list, &n, why, size);
        if (rc != AREA_OK)
            return rc;
        if (list.row != NULL && got.n - before != n)
            wrong("other rows than it says");
        a->tracked = mix(mix(a->tracked, n), got.sum);
    }
    return AREA_OK;
}

static int ask_measure(const struct tilefile *tf, const struct manifest *m, struct asked *a, char *why, size_t size)
{
    static uint64_t counts[65536];
    static const double corners[] = {5.1, 50.1, 6.7, 50.3, 6.3, 51.3, 5.3, 51.0}, sides[4] = {5.2, 50.1, 6.4, 51.2};
    struct area_box box;
    struct area_polygon poly;
    const char *no = NULL;
    if (area_make_bbox(sides, &box, &no) != 0 || area_make_poly(corners, 4u, &poly, &no) != AREA_OK)
        wrong(no);
    const struct measure ask[ASKED] = {{.box = &box, .where = "speed:3..77.7;type:any", .of = "speed", .by = "type"},
                                       {.poly = &poly, .has_time = 1, .t0 = START + 61, .t1 = START + 6000, .of = "speed", .every = 600u},
                                       {.box = &box, .has_time = 1, .t0 = START + 60, .t1 = START + 6119, .where = "speed:..50", .of = "speed"},
                                       {.poly = &poly, .every = 420u},
                                       {.box = &box, .where = "speed:3..", .of = "type", .every = 1200u}, /* how many different ones */
                                       {.poly = &poly, .where = "speed:3..", .of = "speed", .by = "type", .largest = 7u}},
                         tile = {.zoom = 5u, .x = 16u, .y = 10u, .where = "speed:3..77.7", .of = "speed"};
    const struct measure_list list = {.times = 1, .values = 1, .limit = 900u, .row = add_row, .ctx = &a->rows};
    struct measured numbers = {0};
    int rc = AREA_OK;
    memset(a, 0, sizeof *a);
    for (unsigned i = 0u; rc == AREA_OK && i < ASKED; i++) {
        struct text said = {0};
        rc = measure_answer(tf, m, "ships", &ask[i], i == 1u, &said, why, size);
        if (rc == AREA_OK && said.length >= sizeof a->said[i])
            wrong("a very long answer");
        if (rc == AREA_OK)
            memcpy(a->said[i], said.data, said.length);
        fi_free(said.data); /* the program has taken it */
    }
    for (unsigned i = 0u; rc == AREA_OK && i < 4u; i++) { /* without conditions, too */
        uint64_t n = 0u, bytes = 0u;
        struct measure q = ask[i];
        if (measure_tracks(tf, m, &bytes) != NULL)
            rc = ask_tracks(tf, m, &q, a, why, size);
        if (rc != AREA_OK)
            break;
        q.of = q.by = NULL;
        q.every = 0u;
        rc = measure_points(tf, m, &q, &n, why, size);
        a->points = mix(a->points, n);
        if (rc == AREA_OK)
            rc = measure_rows(tf, m, &q, &list, &n, why, size);
        a->points = mix(a->points, n);
    }
    if (rc == AREA_OK)
        rc = measure_tile(tf, m, &tile, counts, &a->tiled, &numbers, why, size);
    for (size_t i = 0u; rc == AREA_OK && i < 65536u; i++)
        a->rows.sum = mix(mix(a->rows.sum, counts[i]), numbers.sums.sum[i]);
    measured_free(&numbers);
    return rc;
}

static int measure_job(void *with)
{
    static struct asked got;
    struct measuring *const k = with;
    struct tilefile tf = {0};
    struct manifest *m = NULL;
    char why[256] = "";
    const int several = strstr(k->path, ".gpsm") != NULL;
    measure_set_shares_for_test(k->shares);
    gpt2_set_way_for_test(k->way);
    if (several && manifest_open(k->path, NULL, &m, why, sizeof why) != 0)
        return says(why);
    const enum tilefile_status st = several ? TILEFILE_OK : tilefile_open(k->path, &tf);
    if (st != TILEFILE_OK)
        return fits(st == TILEFILE_NO_MEMORY, st == TILEFILE_OPEN_ERROR || st == TILEFILE_CORRUPT, (int)st);
    const int rc = ask_measure(several ? NULL : &tf, m, &got, why, sizeof why);
    if (rc != AREA_OK) { /* the file isn't to blame: asked once more, it answers */
        (void)fits(rc == AREA_NO_MEMORY, rc == AREA_IO_ERROR || rc == AREA_DATA_ERROR, rc);
        fi_disarm();
        if (ask_measure(several ? NULL : &tf, m, &got, why, sizeof why) != AREA_OK)
            wrong("a question goes wrong because the one before it did");
    } else if (tilefile_last_error()[0] != '\0') { /* or the next one that fails would be told to have failed for that reason */
        wrong("an answer leaves an error behind");
    }
    if (!k->known && (got.rows.n < 1000u || got.tiled < 1000u || strstr(got.said[1], "2023-11-14T22:15:01Z,") == NULL || got.said[3][0] != '{'))
        wrong("the questions are too few or too small");
    if (!k->known)
        k->want = got;
    k->known = 1;
    if (memcmp(&got, &k->want, sizeof got) != 0)
        wrong("another answer");
    manifest_close(m);
    if (!several)
        tilefile_close(&tf);
    return rc == AREA_OK;
}

/* ---- Questions that take too long (step 52) */

/* One of each kind that the server's workers answer */
static const char *const KIND[] = {
    "/tiles/ships/5/16/10.png",
    "/tiles/ships/5/16/10.counts?t0=1700000101&t1=1700006039",
    "/tiles/ships/5/16/10.png?t0=1700000100&t1=1700003099&t0b=1700004000&t1b=1700006999",
    "/tiles/ships/5/16/10.counts?of=speed&where=speed:3..77.7;type:any",
    "/tiles/ships/5/16/10.counts?of=type&t0=1700000100&t1=1700006039",
    "/api/datasets/ships/count?bbox=5.2,50.1,6.4,51.2",
    "/api/datasets/ships/count?bbox=5.2,50.1,6.4,51.2&t0=1700000101&t1=1700006039",
    "/api/datasets/ships/count?poly=5.1,50.1,6.7,50.3,6.3,51.3,5.3,51.0&t0=1700000101&t1=1700006039",
    "/api/datasets/ships/histogram?bbox=5.2,50.1,6.4,51.2&bins=64",
    "/api/datasets/ships/histogram?poly=5.1,50.1,6.7,50.3,6.3,51.3,5.3,51.0&bins=128",
    "/api/datasets/ships/hotspots?k=5",
    "/api/datasets/ships/hotspots?bbox=5.2,50.1,6.4,51.2&t0=1700000100&t1=1700003099&t0b=1700004000&t1b=1700006999",
    "/api/datasets/ships/values?of=speed&by=type&limit=9",
    "/api/datasets/ships/values?of=speed&every=600&where=speed:3..77.7&bbox=5.2,50.1,6.4,51.2",
    "/api/datasets/ships/values?of=type&every=1200&poly=5.1,50.1,6.7,50.3,6.3,51.3,5.3,51.0&t0=1700000101&t1=1700006039",
    "/api/datasets/ships/zonal?zones=halves",
    "/api/datasets/ships/zonal?zones=halves&every=600&t0=1700000100&t1=1700006039&format=csv",
};

struct too_long {
    const char *path; /* a file, or a manifest */
    int cached;
};

/* A dataset as the server has it open */
struct opened {
    struct dataset d;
    struct source src;
    int dir_fd; /* of its folder, where the tables of its zones are */
    size_t n;
    struct zones_file files[MANIFEST_MAX_SEGMENTS];
};

static void open_dataset(const char *path, struct blkcache *cache, struct opened *o)
{
    char why[256] = "the file can't be opened", dir[96];
    const char *const base = strrchr(path, '/') + 1;
    memset(o, 0, sizeof *o);
    snprintf(o->d.id, sizeof o->d.id, "ships");
    snprintf(dir, sizeof dir, "%.*s", (int)(base - path), path);
    o->dir_fd = open(dir, O_RDONLY | O_DIRECTORY);
    if (o->dir_fd < 0 || (strstr(path, ".gpsm") != NULL ? manifest_open(path, cache, &o->d.manifest, why, sizeof why) != 0 : tilefile_open(path, &o->d.file) != TILEFILE_OK))
        wrong(why);
    if (o->d.manifest == NULL)
        tilefile_set_cache(&o->d.file, cache);
    o->src = (struct source){.id = o->d.id, .file = &o->d.file, .man = o->d.manifest};
    source_version(&o->src);
    if (o->d.manifest != NULL) {
        o->n = manifest_zones_files(o->d.manifest, o->files);
    } else {
        o->files[0] = (struct zones_file){base, o->src.fp1, o->src.fp2, &o->d.file};
        o->n = 1u;
    }
}

static void close_dataset(struct opened *o)
{
    if (o->d.manifest == NULL)
        tilefile_close(&o->d.file);
    manifest_close(o->d.manifest);
    close(o->dir_fd);
}

static const char *half(uint32_t z)
{
    return z == 0u ? "west" : "east";
}

/* Two zones, and a border between them that goes down through the points. */
static void make_halves(const char *path)
{
    unsigned char bytes[1024];
    struct corner c[8];
    for (uint32_t i = 0u; i < 8u; i++) {
        const uint32_t right = i % 4u == 1u || i % 4u == 2u, zone = i / 4u;
        c[i] = (struct corner){zone, 0u, 0u, geo_world_x(4.0 + 1.8 * (zone + right)), geo_world_y(i % 4u < 2u ? 52.0 : 49.0)};
    }
    static struct opened o;
    struct zones_result counted;
    struct text made = {0};
    char err[256] = "";
    const char *why = "";
    now.what = "values_setup";
    open_dataset(path, NULL, &o);
    struct zones *const z = zones_read(bytes, zone_bytes(c, 8u, 2u, half, half, bytes), UINT64_MAX, &why);
    if (z == NULL || zones_make(z, "halves", o.dir_fd, o.files, o.n, UINT64_C(1) << 30, &made, &counted, err, sizeof err) != o.n || zones_place(o.dir_fd, &made, err, sizeof err) != 0)
        wrong(z == NULL ? why : err);
    zones_end(o.dir_fd, &made, 1);
    zones_free(z);
    close_dataset(&o);
}

static void ask_server(const struct opened *o, const struct route *r, struct answer *a)
{
    if (r->kind != ROUTE_ZONAL) {
        answer_question(&o->src, r, a);
        return;
    }
    struct zones_set *const z = zones_open_set(o->dir_fd, r->zones, 1, o->files, o->n, &a->status, a->why, sizeof a->why);
    if (z != NULL)
        answer_zones(&o->src, r, (const struct ztable *const *)z->table, o->n, a);
    zones_close_set(z);
}

static int nobody_may(void *ended)
{
    *(int *)ended = 1;
    return 0;
}

static int same_answer(const struct answer *a, const struct answer *b)
{
    return a->status == b->status && a->rc == b->rc && a->body.length == b->body.length && memcmp(a->body.data, b->body.data, b->body.length) == 0 && strcmp(a->etag, b->etag) == 0 &&
           strcmp(a->about, b->about) == 0;
}

/* The time is up at each look at the clock, one after the other. Then the answer ends, as it would with a broken disk; and asked once more, with the same open files and the same cache, it is
 * the right one. */
static void *end_questions(void *with)
{
    static char texts[SERVER_TEXTS];
    static struct opened o;
    const struct too_long *const k = with;
    struct blkcache *const cache = k->cached ? blkcache_new(4u) : NULL;
    uint64_t all = 0u;
    now.what = "values_too_long";
    open_dataset(k->path, cache, &o);
    for (size_t i = 0u; i < sizeof KIND / sizeof KIND[0]; i++) {
        const struct route r = server_route("GET", KIND[i], &o.d, 1u, texts);
        const int zones = r.kind == ROUTE_ZONAL;
        struct answer want = {0};
        uint64_t looks = 0u;
        now.what = KIND[i], now.n = 0u;
        ask_server(&o, &r, &want);
        if (want.status != 200 || want.body.length == 0u)
            wrong(want.why);
        for (uint64_t n = 0u;; n = next_call(n, looks)) { /* 0: it may take as long as it likes */
            struct answer a = {0}, again = {0};
            int ended = 0;
            now.n = n;
            fi_arm(FI_CLOCK, n > 0u ? n + 1u : 0u, 0, FI_ACT_LATE); /* the first look only tells when it began */
            tilefile_clear_error();
            threadctx_ask_later(INT64_C(1800000000000), nobody_may, &ended);
            ask_server(&o, &r, &a);
            const uint64_t late = fi_injected(FI_CLOCK);
            looks = n == 0u ? fi_calls(FI_CLOCK) - 1u : looks;
            g_total_sweeps++;
            g_total_faults_injected += late;
            threadctx_ask_later(0, NULL, NULL);
            fi_disarm();
            if (ended != (late != 0u))
                wrong(ended ? "it ends, though its time isn't up" : "it goes on, though its time is up");
            if (ended ? a.rc == AREA_DATA_ERROR || a.rc == AREA_NO_MEMORY || (zones && a.status != 200 && strstr(a.why, "can't be read") == NULL && strstr(a.why, strerror(ECANCELED)) == NULL) : a.status != 200)
                wrong("the file, or the memory, is to blame");
            if (a.status == 200 && !same_answer(&a, &want))
                wrong("another answer");
            fi_free(a.body.data);
            if (ended) {
                tilefile_clear_error();
                ask_server(&o, &r, &again);
                if (!same_answer(&again, &want))
                    wrong("another answer, because the one before it was broken off");
                fi_free(again.body.data);
            }
            if (n > 0u && !ended) /* (the first time some parts of the file are checked that are known to be right from then on) */
                break;
        }
        if (looks == 0u && (!k->cached || zones)) /* (the cache has nothing of a table of zones) */
            wrong("it never looks at the clock");
        all += looks;
        fi_free(want.body.data);
    }
    if (all < 200u)
        wrong("if all is in the cache, nobody looks at the clock");
    close_dataset(&o);
    blkcache_free(cache);
    return NULL;
}

static void questions_that_take_too_long(const char *path)
{
    make_halves(path);
    for (int cached = 0; cached < 2; cached++) {
        struct too_long k = {path, cached};
        pthread_t t;
        const int fds = fi_open_fds();
        fi_reset_all();
        fi_set_force_single_thread(1);
        fi_watch_memory();
        if (pthread_create(&t, NULL, end_questions, &k) != 0 || pthread_join(t, NULL) != 0)
            wrong("no thread");
        if (fi_still_held() != 0 || fi_open_fds() != fds)
            wrong("memory isn't given back, or a file stays open");
    }
}

/* ---- The library */

struct told {
    uint64_t names, points, tiled, tile, rows, read, streamed, arrow, tracked[2], in_order[2]; /* and rows of tracks, if there are any */
    int64_t different;
    uint32_t groups[2];
    gpstiles_sums by[NAMES + 1], every[40];
};

struct library {
    const char *path;
    int tracks;
    struct told want;
    int known;
};

/* Both handles of a scan, one batch of each in turn; the sum doesn't depend on their order. */
static int read_scan(gpstiles_dataset *ds, const gpstiles_where *where, struct told *a, gpstiles_error *e)
{
    enum { MOST = 700 };
    static uint32_t x[MOST], speed[MOST], type[MOST];
    static uint64_t row[MOST];
    uint32_t *const values[2] = {speed, type};
    gpstiles_scan *s[2] = {NULL};
    int rc = gpstiles_scan_open(ds, where, &s[0], NULL, e), done[2] = {0};
    if (rc == 0)
        rc = gpstiles_scan_fork(s[0], &s[1], e);
    for (int i = 0; rc == 0 && done[0] + done[1] < 2; i ^= 1) {
        gpstiles_batch b = {.struct_size = sizeof b, .capacity = MOST, .x = x, .row = row, .values = values};
        const int got = gpstiles_scan_next(s[i], &b, e);
        done[i] |= got == GPSTILES_DONE;
        rc = got < 0 ? got : 0;
        for (uint32_t k = 0u; got == 0 && k < b.rows; k++)
            a->read += mix(mix(mix(mix(7u, row[k]), x[k]), speed[k]), type[k]);
        a->rows += got == 0 ? b.rows : 0u;
    }
    gpstiles_scan_close(s[0]);
    gpstiles_scan_close(s[1]);
    return rc;
}

/* The same points name by name, or the first one of each name in each span: they come in one order. */
static int read_tracks(gpstiles_dataset *ds, const gpstiles_where *where, uint64_t every, uint64_t *rows, uint64_t *sum, gpstiles_error *e)
{
    enum { MOST = 700 };
    static uint32_t x[MOST], type[MOST];
    static int64_t when[MOST];
    uint32_t *const values[2] = {NULL, type};
    gpstiles_scan *s = NULL;
    int rc = gpstiles_scan_tracks(ds, where, every, &s, NULL, e);
    while (rc == 0) {
        gpstiles_batch b = {.struct_size = sizeof b, .capacity = MOST, .x = x, .time = when, .values = values};
        rc = gpstiles_scan_next(s, &b, e);
        for (uint32_t k = 0u; rc == 0 && k < b.rows; k++)
            *sum = mix(mix(mix(*sum, x[k]), (uint64_t)when[k]), type[k]);
        *rows += rc == 0 ? b.rows : 0u;
    }
    gpstiles_scan_close(s);
    return rc == GPSTILES_DONE ? 0 : rc;
}

/* The same points as an Arrow stream of everything that there is. Its errors are errnos: the code is guessed. */
static int read_stream(gpstiles_dataset *ds, const gpstiles_where *where, struct told *a, gpstiles_error *e)
{
    gpstiles_scan *s = NULL;
    struct ArrowArrayStream in = {.release = NULL};
    struct ArrowSchema schema = {.release = NULL};
    int rc = gpstiles_scan_open(ds, where, &s, NULL, e), error = 0;
    if (rc == 0 && (rc = gpstiles_scan_to_arrow(s, 127u | GPSTILES_COLUMN_VALUES | GPSTILES_COLUMN_VALUES << 1, 500u, &in, e)) != 0)
        gpstiles_scan_close(s);
    if (rc != 0)
        return rc;
    error = in.get_schema(&in, &schema);
    for (int more = 1; error == 0 && more;) {
        struct ArrowArray batch = {.release = NULL};
        error = in.get_next(&in, &batch);
        more = error == 0 && batch.release != NULL;
        if (!more)
            break;
        const struct ArrowArray *const speed = batch.children[7], *const type = batch.children[8];
        for (int64_t i = 0; i < batch.length; i++) {
            uint64_t bits = 0u;
            memcpy(&bits, (const double *)speed->buffers[1] + i, sizeof bits);
            a->arrow = mix(mix(a->arrow, bits), (uint64_t)((const int32_t *)type->buffers[1])[i]);
        }
        a->arrow = mix(a->arrow, (uint64_t)(speed->null_count + type->null_count + type->dictionary->length));
        a->streamed += (uint64_t)batch.length;
        batch.release(&batch);
    }
    if (error != 0) {
        const char *const why = in.get_last_error(&in);
        snprintf(e->message, sizeof e->message, "%s", why != NULL ? why : "");
        rc = e->code = error == ENOMEM ? GPSTILES_ERR_MEMORY : GPSTILES_ERR_IO;
    }
    if (schema.release != NULL)
        schema.release(&schema);
    in.release(&in);
    return rc;
}

static int ask_library(gpstiles_dataset *ds, struct told *a, gpstiles_error *e)
{
    static uint64_t counts[65536];
    static int64_t sums[65536];
    const gpstiles_where where = {.struct_size = sizeof where, .use = GPSTILES_WHERE_BBOX | GPSTILES_WHERE_TIME | GPSTILES_WHERE_VALUES, .west = 5.2, .south = 50.1, .east = 6.4, .north = 51.2,
                                  .t0 = START + 60 * STEP - 60, .t1 = START + 90 * STEP - 61, .values = "speed:3..77.7;type:any"},
                         when = {.struct_size = sizeof when, .use = GPSTILES_WHERE_VALUES, .values = "speed:3..77.7;type:any"};
    gpstiles_info info = {.struct_size = sizeof info};
    memset(a, 0, sizeof *a);
    int rc = gpstiles_get_info(ds, &info, e);
    for (uint32_t c = 0u; rc == 0 && c < info.columns; c++) {
        gpstiles_column column = {.struct_size = sizeof column};
        rc = gpstiles_get_column(ds, c, &column, e);
        for (uint32_t k = 1u; rc == 0 && k <= column.names; k++) {
            const char *name = NULL;
            uint32_t size = 0u;
            rc = gpstiles_get_name(ds, c, k, &name, &size, e);
            a->names = rc == 0 ? mix(mix(a->names, size), (unsigned char)name[1]) : 0u;
        }
    }
    if (rc == 0)
        rc = gpstiles_count(ds, &where, &a->points, e);
    if (rc == 0)
        rc = gpstiles_tile_sums(ds, 5u, 16u, 10u, &when, "speed", counts, sums, &a->tiled, e);
    for (size_t i = 0u; rc == 0 && i < 65536u; i++)
        a->tile = mix(mix(a->tile, counts[i]), (uint64_t)sums[i]);
    gpstiles_measure by = {.struct_size = sizeof by, .capacity = NAMES + 1u, .of = "speed", .by = "type", .sums = a->by},
                     every = {.struct_size = sizeof every, .capacity = 40u, .of = "speed", .every = 7u * STEP, .sums = a->every};
    if (rc == 0)
        rc = gpstiles_measure_points(ds, &where, &by, e);
    if (rc == 0)
        rc = gpstiles_measure_points(ds, &when, &every, e);
    a->groups[0] = by.groups;
    a->groups[1] = every.groups;
    gpstiles_sums types;
    gpstiles_measure names = {.struct_size = sizeof names, .capacity = 1u, .of = "type", .sums = &types};
    if (rc == 0)
        rc = gpstiles_measure_points(ds, &where, &names, e);
    a->different = rc == 0 ? types.sum : 0;
    for (int i = 0; rc == 0 && info.tracks != 0u && i < 2; i++)
        rc = read_tracks(ds, &where, i == 0 ? 0u : 3600u, &a->tracked[i], &a->in_order[i], e);
    if (rc == 0)
        rc = read_scan(ds, &where, a, e);
    return rc == 0 ? read_stream(ds, &where, a, e) : rc;
}

static int library_job(void *with)
{
    static struct told got;
    struct library *const k = with;
    gpstiles_dataset *ds = NULL;
    gpstiles_error e = {0};
    int rc = gpstiles_open(k->path, NULL, &ds, &e);
    const int opened = rc == 0;
    if (opened)
        rc = ask_library(ds, &got, &e);
    if (rc != 0) {
        if (e.code != rc || e.message[0] == '\0')
            wrong("an error without its code or its text");
        (void)fits(rc == GPSTILES_ERR_MEMORY, rc == GPSTILES_ERR_IO || rc == GPSTILES_ERR_CORRUPT, rc);
        fi_disarm();
        if (opened && ask_library(ds, &got, &e) != 0) /* the file isn't to blame: asked once more, it answers */
            wrong("a question goes wrong because the one before it did");
    }
    gpstiles_close(ds);
    if (!opened)
        return 0;
    if (!k->known) {
        k->want = got;
        k->known = 1;
        if (got.points < 100u || got.rows != got.points || got.streamed != got.points || got.tiled < got.points || got.groups[0] != NAMES + 1u || got.groups[1] < 10u)
            wrong("the questions are too few or too small");
        if (got.different < 20 || got.tracked[0] != (k->tracks ? got.points : 0u) || (k->tracks && (got.tracked[1] < (uint64_t)got.different || got.tracked[1] >= got.points)))
            wrong("the tracks are others");
    }
    if (memcmp(&got, &k->want, sizeof got) != 0)
        wrong("another answer");
    return rc == 0;
}

/* ---- Too much work */

enum { PAIRS = 33500, EAST = 0x4A000001, NORTH = 0x52000000 };

/* Two neighbors each second, each pair a row further south, in both orders. If a border goes down between the two, the points beside it lie in as many pieces of the file as there
 * are pairs. */
static void write_pairs(const char *path)
{
    unsigned char head[IMPORT_TIMED_HEADER_SIZE], rec[16];
    const struct build_finish_opts opts = {.format = BUILD_FORMAT_V2, .pyr_thresh = GPT2_MIN_PYR_THRESH, .time_step = 1u, .by_time = 1};
    struct build_header h;
    size_t used = 0u;
    FILE *const in = own_file(), *const runs = own_file(), *const out = fopen(path, "w+b");
    import_encode_timed_header(head, 2u * PAIRS);
    int good = out != NULL && fwrite(head, 1u, sizeof head, in) == sizeof head;
    for (uint32_t i = 0u; i < 2u * PAIRS; i++) {
        const uint64_t code = geo_code(EAST - 1u + i % 2u, NORTH + i / 2u), when = START + i / 2u;
        for (unsigned b = 0u; b < 8u; b++) {
            rec[b] = (unsigned char)(code >> 8u * b);
            rec[8u + b] = (unsigned char)(when >> 8u * b);
        }
        good = good && fwrite(rec, 1u, sizeof rec, in) == sizeof rec;
    }
    struct build *const b = build_start(2u * PAIRS, runs);
    good = good && fflush(in) == 0 && fseeko(in, 0, SEEK_SET) == 0 && b != NULL && build_add_mode(b, in, 2) == BUILD_OK && build_finish_opts(b, out, &opts, &h, &used) == BUILD_OK;
    build_free(b);
    fclose(in);
    fclose(runs);
    if (!good || fclose(out) != 0)
        wrong("no pairs of neighbors");
}

/* A question that is more work than usual is refused, unless whoever asks allows more: so many times as much. The limits are lower here (INTERVALS_MOST and MEASURE_MOST in the
 * Makefile): a box may cut the points into 12,000 pieces, and in the order of time a question may be about some 20,000 seconds. */
static void too_much_work(const char *path)
{
    static const struct {
        int poly, by_time; /* the points are found in the order of time */
        int seconds;
        uint32_t effort;
        uint64_t most;
        int enough;
    } ask[] = {{0, 0, PAIRS - 1, 0u, 0u, 0},
               {0, 0, PAIRS - 1, 1u, 0u, 0},
               {0, 0, PAIRS - 1, 2u, 0u, 0},
               {0, 0, PAIRS - 1, 3u, 0u, 1},
               {0, 0, PAIRS - 1, 1000u, 0u, 1},
               {0, 0, PAIRS - 1, 0u, UINT64_MAX, 1},
               {0, 0, PAIRS - 1, 0u, UINT64_MAX - 1u, 0},
               {0, 1, 1000, 0u, 0u, 1},
               {0, 1, 30000, 0u, 0u, 0},
               {0, 1, 30000, 1u, MEASURE_MOST, 0},
               {0, 1, 30000, 2u, 0u, 1},
               {0, 1, 33000, 2u, MEASURE_MOST / 4u * 3u, 0},
               {0, 1, 33000, 3u, MEASURE_MOST / 4u * 3u, 1},
               {0, 1, 30000, 0u, MEASURE_MOST * UINT64_C(2), 1},
               {0, 1, PAIRS - 1, 0u, UINT64_MAX, 1},
               {1, 0, PAIRS - 1, 0u, UINT64_MAX, 0}, /* a polygon by place has limits of its own */
               {1, 0, PAIRS - 1, 2u, 0u, 0},
               {1, 0, PAIRS - 1, 3u, 0u, 1},
               {1, 1, 1000, 0u, 0u, 1},
               {1, 1, 30000, 0u, 0u, 0},
               {1, 1, PAIRS - 1, 0u, UINT64_MAX, 1}};
    const struct area_box box = {.x0 = EAST - 500u, .x1 = EAST - 1u, .y1 = UINT32_MAX};
    const struct area_polygon poly = {.v = {{EAST - 500u, NORTH - 100u}, {EAST - 1u, NORTH - 100u}, {EAST - 1u, NORTH + PAIRS}, {EAST - 500u, NORTH + PAIRS}},
                                      .n = 4u,
                                      .bounds = {.x0 = EAST - 500u, .x1 = EAST - 1u, .y0 = NORTH - 100u, .y1 = NORTH + PAIRS}};
    struct tilefile tf = {0};
    char why[256];
    now.what = "values_too_much_work";
    write_pairs(path);
    if (tilefile_open(path, &tf) != TILEFILE_OK)
        wrong("the pairs can't be opened");
    for (size_t i = 0u; i < sizeof ask / sizeof *ask; i++) {
        const struct measure q = {.box = ask[i].poly ? NULL : &box, .poly = ask[i].poly ? &poly : NULL, .has_time = 1, .t0 = START, .t1 = START + ask[i].seconds - 1,
                                  .effort = ask[i].effort, .most = ask[i].most};
        struct measured got;
        gpt2_set_way_for_test(ask[i].by_time ? 2 : 1);
        const int rc = measure(&tf, NULL, &q, &got, why, sizeof why);
        gpt2_set_way_for_test(0);
        if (rc != (ask[i].enough ? AREA_OK : AREA_LIMIT) || (rc == AREA_OK && got.sums.points[0] != (uint64_t)ask[i].seconds)) {
            char text[320];
            snprintf(text, sizeof text, "question %zu: %d %s, %" PRIu64 " points, work %" PRIu64, i, rc, rc == AREA_OK ? "" : why, rc == AREA_OK ? got.sums.points[0] : 0u, got.work);
            wrong(text);
        }
        if (rc == AREA_OK)
            measured_free(&got);
    }
    /* As the program chooses: by place that polygon is too much, and so is the box, so their points are found by time. */
    struct measured got;
    for (int shape = 0; shape < 2; shape++) {
        const struct measure either = {.box = shape ? NULL : &box, .poly = shape ? &poly : NULL, .has_time = 1, .t0 = START, .t1 = START + PAIRS - 2, .every = shape ? 0u : 1000u,
                                       .most = shape ? UINT64_MAX : UINT64_MAX - 1u};
        uint64_t points = 0u;
        const int rc = measure(&tf, NULL, &either, &got, why, sizeof why);
        for (uint32_t i = 0u; rc == AREA_OK && i < got.groups; i++)
            points += got.sums.points[i];
        if (rc != AREA_OK || got.groups != (shape ? 1u : (PAIRS - 2u) / 1000u + 1u) || points != PAIRS - 1u)
            wrong(shape ? "a polygon that could be asked by time is refused" : "a box that could be asked by time is refused");
        measured_free(&got);
    }
    /* What it takes to read the times of all points in a box is known from the start: if that is too much, none is read. For a map tile it turns out on the way. */
    for (int tile = 0; tile < 2; tile++) {
        const struct area_box all = {.x1 = UINT32_MAX, .y1 = UINT32_MAX};
        struct measure q = {.box = tile ? NULL : &all, .has_time = 1, .t0 = START, .t1 = START + PAIRS / 2, .most = UINT64_MAX};
        struct tilefile_explain told;
        uint64_t points = 0u;
        gpt2_set_way_for_test(1);
        const int rc = measure(&tf, NULL, &q, &got, why, sizeof why);
        for (uint32_t i = 0u; rc == AREA_OK && i < got.groups; i++)
            points += got.sums.points[i];
        if (rc != AREA_OK || points != 2u * (PAIRS / 2u + 1u))
            wrong("half of the pairs aren't found by place");
        measured_free(&got);
        q.most = got.work / 2u;
        tilefile_explain_reset();
        if (measure(&tf, NULL, &q, &got, why, sizeof why) != AREA_LIMIT)
            wrong("half of the pairs are no more work than half of them");
        tilefile_explain_get(&told);
        if ((told.wm_extracts != 0u) != tile)
            wrong(tile ? "a tile's times aren't read piece by piece" : "times are read for a question that will be refused");
        gpt2_set_way_for_test(0);
    }
    tilefile_close(&tf);

    gpstiles_dataset *ds = NULL;
    gpstiles_error e = {0};
    gpstiles_sums sums[3];
    if (gpstiles_open(path, NULL, &ds, &e) != 0)
        wrong(e.message);
    for (uint32_t effort = 0u; effort < 4u; effort++) {
        const gpstiles_where where = {.struct_size = sizeof where, .use = GPSTILES_WHERE_BBOX, .west = geo_lon(EAST - 500 + 0.5), .south = -85.0, .east = geo_lon(EAST - 1 + 0.5), .north = 85.0,
                                      .effort = effort};
        gpstiles_measure m = {.struct_size = sizeof m, .capacity = 3u, .sums = sums};
        if (effort < 3u && (gpstiles_measure_points(ds, &where, &m, &e) != GPSTILES_ERR_LIMIT ||
                            strcmp(e.message, "the question needs more work than allowed: a higher effort allows more, and a smaller area needs less") != 0))
            wrong("what is said about a box is about something else");
        m.every = 20000u;
        const int rc = gpstiles_measure_points(ds, &where, &m, &e);
        if (effort < 2u ? rc != GPSTILES_ERR_LIMIT || e.code != rc || strstr(e.message, "needs more work than allowed") == NULL
                        : rc != 0 || m.groups < 2u || sums[0].points + sums[1].points + (m.groups > 2u ? sums[2].points : 0u) != PAIRS)
            wrong(e.message[0] != '\0' ? e.message : "the library's answer is another one");
    }
    gpstiles_close(ds);
    if (unlink(path) != 0)
        wrong("the pairs are gone");
}

static FILE *no_file(void *ctx)
{
    (void)ctx;
    return tmpfile();
}

/* `n` points, of each of the names one in each second. */
static void names_in_seconds(const char *path, uint32_t n, uint32_t names, struct tilefile *tf)
{
    static const unsigned char *some[] = {(const unsigned char *)"\1a", (const unsigned char *)"\1b", (const unsigned char *)"\1c", (const unsigned char *)"\1d",
                                          (const unsigned char *)"\1e", (const unsigned char *)"\1f", (const unsigned char *)"\1g", (const unsigned char *)"\1h"};
    static const struct wm_tmp_factory tmp = {.open = no_file};
    struct columns cs = {.n = 1u, .c = {{.name = "v", .category = 1, .lowest = 1, .most = names, .names = names, .name_at = some}}};
    FILE *const f = fopen(path, "w+b");
    struct wm_params p;
    struct mapstats_count s;
    struct build_header h = {0};
    struct gpt2_writer *w = NULL;
    now.what = "values_too_many_pairs";
    if (f == NULL || wm_choose_params(START, START + (n - 1u) / names, 1u, &p, NULL) != 0 || mapstats_count_start(&s) != 0)
        wrong("no file");
    (void)columns_lay_out(&cs);
    enum build_status st = gpt2_writer_start_timed(f, n, 0u, &p, &tmp, 0u, &w);
    if (st == BUILD_OK)
        st = gpt2_writer_set_values(w, &cs);
    for (uint32_t i = 0u; st == BUILD_OK && i < n; i++) {
        mapstats_count_point(&s, &h, i);
        st = gpt2_writer_push_values(w, i, START + (int64_t)(i / names), i % names + 1u);
    }
    mapstats_count_end(&s, &h);
    if (st == BUILD_OK)
        st = gpt2_writer_finish(w, &h);
    gpt2_writer_free(w);
    if (fclose(f) != 0 || st != BUILD_OK || tilefile_open(path, tf) != TILEFILE_OK)
        wrong("no file");
}

/* One name in each of 60,001 seconds is one pair more than allowed here (PAIRS_MOST in the Makefile): refused, unless whoever asks allows twice as many, or any number.
 * And of eight times as many a refused question doesn't have all in memory: 7.5 MB in all instead of 13. */
static void too_many_pairs(const char *path)
{
    const uint32_t n = PAIRS_MOST + 1u;
    struct tilefile tf;
    names_in_seconds(path, n, 1u, &tf);
    const struct area_box all = {.x1 = UINT32_MAX, .y1 = UINT32_MAX};
    for (uint32_t k = 0u; k < 8u; k++) {
        const struct measure q = {.box = &all, .of = "v", .every = 1u, .has_time = 1, .t0 = START, .t1 = START + (int64_t)n - 1 - (k % 2u), .effort = k / 2u % 3u, .most = k / 2u == 3u ? UINT64_MAX : 0u};
        const int enough = k % 2u != 0u || k / 2u > 1u;
        struct measured got;
        char why[256];
        const int rc = measure(&tf, NULL, &q, &got, why, sizeof why);
        if (rc != (enough ? AREA_OK : AREA_LIMIT) || (enough && (got.groups != n - k % 2u || got.sums.sum[got.groups - 1u] != 1u))) {
            char text[400];
            snprintf(text, sizeof text, "question %u: %d %s, %u groups", (unsigned)k, rc, rc == AREA_OK ? "" : why, rc == AREA_OK ? (unsigned)got.groups : 0u);
            wrong(text);
        }
        if (rc == AREA_OK)
            measured_free(&got);
    }
    tilefile_close(&tf);
    names_in_seconds(path, 8u * PAIRS_MOST, 8u, &tf);
    for (int whole = 0; whole < 2; whole++) { /* much work is allowed, but not so many pairs */
        const struct measure q = {.box = &all, .of = "v", .every = 1u, .most = whole ? UINT64_MAX : UINT64_C(1) << 50};
        struct measured got;
        char why[256];
        fi_reset_all();
        fi_set_force_single_thread(1);
        fi_watch_memory();
        const int rc = measure(&tf, NULL, &q, &got, why, sizeof why);
        if (rc == AREA_OK)
            measured_free(&got);
        const size_t held = fi_most_held();
        fi_reset_all();
        if (rc != (whole ? AREA_OK : AREA_LIMIT) || (!whole && held > UINT32_C(10) << 20)) {
            char text[200];
            snprintf(text, sizeof text, "many more pairs: %d, %zu bytes in memory", rc, held);
            wrong(text);
        }
    }
    tilefile_close(&tf);
    if (unlink(path) != 0)
        wrong("the file is gone");
}

/* The points of two ships, each a block of 64 frames. All frames of `a` but the last 28 have a speed that is asked for. In these, and in all of `b`, there are only 0 and 65534: so each
 * has to be compared with all odd numbers in between, 2^21 numbers, and has none of them. */
enum { FRAME = 64, BLOCK = 64 * FRAME, DEAR = 28, ODD = 65536 / 2 };

static void write_ships(const char *path)
{
    static const struct import_options form = {.lon_col = 1u, .lat_col = 2u, .delim = ',', .time_col = 3u};
    static const unsigned char room[PTS_HEAD];
    const struct build_finish_opts opts = {.format = BUILD_FORMAT_V2, .pyr_thresh = GPT2_MIN_PYR_THRESH, .time_step = STEP, .seconds = 1, .tracks = 2u};
    struct import_values v = {.columns = {.n = 2u, .c = {{.name = "speed", .most = 65535u}, {.name = "ship", .category = 1, .lowest = 1, .most = 1000u}}}, .col = {4u, 5u}};
    struct import_counts counts = {0};
    struct import_diag diag = {0};
    struct columns its = {0}, all = {0};
    const struct columns *const each = &its;
    struct columns_map map = {{0}};
    struct build_header h;
    size_t used = 0u, other = 0u;
    FILE *const text = own_file(), *const points = own_file(), *const runs = own_file(), *const out = fopen(path, "w+b");
    int good = out != NULL && fwrite(room, 1u, sizeof room, points) == sizeof room;
    for (int i = 0; good && i < 2 * BLOCK; i++)
        good = fprintf(text, "%d.5,%d.5,%d,%d,%c\n", i % 50, i % 70, START + i, i / FRAME < BLOCK / FRAME - DEAR ? 1 : i % 2 * 65534, "ab"[i / BLOCK]) > 0;
    rewind(text);
    (void)columns_lay_out(&v.columns);
    good = good && import_stream_values(text, points, &form, &v, &counts, &diag) == 0;
    struct pts_head head = {.points = counts.imported, .first = v.first, .last = v.last};
    import_values_end(&v);
    good = good && pts_finish(points, &head, &v.columns) == 0 && fflush(points) == 0 && pts_read_columns(fileno(points), &head, &its) == 0 &&
           columns_join(&each, 1u, &all, &map, &other) == 0;
    import_values_free(&v);
    struct build *const b = build_start(2u * BLOCK, runs);
    good = good && b != NULL && build_set_values(b, &all, head.first, head.last, &opts) == BUILD_OK && fseeko(points, 0, SEEK_END) == 0;
    const off_t size = ftello(points);
    rewind(points);
    good = good && build_add_values(b, points, (uint64_t)size, &its, &map) == BUILD_OK && build_finish_opts(b, out, &opts, &h, &used) == BUILD_OK && h.count == 2u * BLOCK;
    build_free(b);
    columns_free(&its);
    columns_free(&all);
    columns_map_free(&map);
    (void)fclose(text);
    (void)fclose(points);
    (void)fclose(runs);
    if (!good || fclose(out) != 0)
        wrong("no ships");
}

/* A scan along the tracks that is too much work says so when it is opened. One that has begun gives all its rows. Here it may look at 2^27 numbers (MEASURE_MOST in the Makefile): these
 * are 64 of the frames that have to be compared. */
static void rows_to_the_last_one(const char *path)
{
    static char odd[8 * ODD], of_a[sizeof odd + 8u];
    static const double around[] = {-10.0, -10.0, 60.0, -10.0, 60.0, 80.0, -10.0, 80.0};
    static const struct {
        int a, poly;
        uint32_t effort;
        int enough; /* 2: whatever its points may take, so nobody goes through them beforehand to see how many rows there are */
    } ask[] = {{1, 0, 0u, 1}, {1, 0, 1u, 1}, {1, 1, 1u, 1}, {0, 0, 0u, 0}, {0, 0, 1u, 0}, {0, 1, 1u, 0}, {0, 0, 2u, 1}, {0, 1, 2u, 1}, {0, 0, 1000u, 2}};
    now.what = "values_rows_to_the_last_one";
    size_t at = (size_t)snprintf(odd, sizeof odd, "speed:");
    for (int i = 1; i < 65534; i += 2)
        at += (size_t)snprintf(odd + at, sizeof odd - at, "%d,", i);
    odd[at - 1u] = '\0';
    snprintf(of_a, sizeof of_a, "ship:a;%s", odd);
    write_ships(path);
    gpstiles_dataset *ds = NULL;
    gpstiles_error e = {0};
    if (gpstiles_open(path, NULL, &ds, &e) != 0)
        wrong(e.message);
    for (size_t i = 0u; i < sizeof ask / sizeof *ask; i++) {
        const gpstiles_where where = {.struct_size = sizeof where, .use = GPSTILES_WHERE_VALUES | (ask[i].poly ? GPSTILES_WHERE_POLYGON : 0u), .effort = ask[i].effort, .values = ask[i].a ? of_a : odd,
                                      .corners = around, .corner_count = 4u};
        gpstiles_scan *s = NULL;
        uint64_t most = 0u, rows = 0u;
        char text[400];
        int rc = gpstiles_scan_tracks(ds, &where, 0u, &s, &most, &e);
        const int began = rc == 0;
        while (rc == 0) {
            int64_t when[700];
            gpstiles_batch b = {.struct_size = sizeof b, .capacity = 700u, .time = when};
            rc = gpstiles_scan_next(s, &b, &e);
            for (uint32_t k = 0u; rc == 0 && k < b.rows; k++, rows++) {
                if (when[k] != START + (int64_t)rows)
                    wrong("another row");
            }
        }
        gpstiles_scan_close(s);
        if (began != (ask[i].enough != 0) || rc != (began ? GPSTILES_DONE : GPSTILES_ERR_LIMIT) || rows != (began ? (64u - DEAR) * FRAME : 0u) || (began && most != (ask[i].enough == 2 ? 2u * BLOCK : rows)) ||
            (!began && strcmp(e.message, "the tracks need more work than allowed: a higher effort allows more, and fewer names need less") != 0)) {
            snprintf(text, sizeof text, "scan %zu: %d %s, %" PRIu64 " of at most %" PRIu64 " rows", i, rc, rc == GPSTILES_DONE ? "" : e.message, rows, most);
            wrong(text);
        }
    }
    gpstiles_close(ds);
    if (unlink(path) != 0)
        wrong("the ships are gone");
}

/* If threads find that different shares of a question are damaged, the answer says what is wrong with the first one, whoever has found it and when. Here a share is four seconds,
 * and the last one is damaged in all shares but the first. All reads but the first two take a millisecond: so the thread that has the first share is done before the others are, and
 * goes wrong in a later one than they do. */
static void the_first_wrong_share(const char *path)
{
    enum { SHARES = 64, SECONDS = 4 * SHARES };
    const struct area_box box = {.x0 = EAST - 500u, .x1 = EAST - 1u, .y1 = UINT32_MAX};
    const struct measure q = {.box = &box, .has_time = 1, .t0 = START, .t1 = START + SECONDS - 1};
    unsigned char head[512], at[8 * (SECONDS + 1)];
    uint64_t off = 0u, size = 0u;
    struct tilefile tf = {0};
    char why[256] = "", first[256] = "";
    now.what = "values_first_wrong_share";
    write_pairs(path);
    FILE *const f = fopen(path, "r+b");
    if (f == NULL || fread(head, 1u, sizeof head, f) != sizeof head)
        wrong("no pairs");
    for (unsigned s = 0u; s < 4u; s++) {
        for (unsigned b = 8u; b-- > 0u && memcmp(head + 408u + 24u * s, "TORD", 4u) == 0;) {
            off = off << 8 | head[408u + 24u * s + 8u + b];
            size = size << 8 | head[408u + 24u * s + 16u + b];
        }
    }
    /* Each pair is a block. Behind them: their first keys, where they begin, their checksums, and how many points there are up to each second (FORMAT.md, 4.8). */
    if (size <= PAIRS * 28u + 8u || fseeko(f, (off_t)(off + size - PAIRS * 20u - 8u), SEEK_SET) != 0 || fread(at, 1u, sizeof at, f) != sizeof at)
        wrong("the pairs aren't there in the order of time");
    for (unsigned second = 7u; second < SECONDS; second += 4u) {
        uint64_t begin = 0u;
        for (unsigned b = 8u; b-- > 0u;)
            begin = begin << 8 | at[8u * second + b];
        const int was = begin >= off && begin < off + size && fseeko(f, (off_t)begin, SEEK_SET) == 0 ? getc(f) : EOF;
        if (was == EOF || fseeko(f, (off_t)begin, SEEK_SET) != 0 || putc(was ^ 1, f) == EOF)
            wrong("a pair can't be damaged");
    }
    if (fclose(f) != 0 || tilefile_open(path, &tf) != TILEFILE_OK)
        wrong("the damaged pairs can't be opened");
    gpt2_set_way_for_test(2);
    for (unsigned turn = 0u; turn < 100u; turn++) {
        struct measured got;
        measure_set_shares_for_test(turn == 0u ? 1u : SHARES);
        tilefile_clear_error();
        fi_arm(FI_PREAD, 3u, 1, FI_ACT_SLOW);
        const int rc = measure(&tf, NULL, &q, &got, why, sizeof why);
        fi_disarm();
        if (turn == 0u)
            snprintf(first, sizeof first, "%s", tilefile_last_error());
        if (rc != AREA_DATA_ERROR || first[0] == '\0' || strcmp(first, tilefile_last_error()) != 0) {
            char text[640];
            snprintf(text, sizeof text, "turn %u: %d \"%s\" instead of \"%s\"", turn, rc, tilefile_last_error(), first);
            wrong(text);
        }
    }
    gpt2_set_way_for_test(0);
    measure_set_shares_for_test(0u);
    tilefile_close(&tf);
    if (unlink(path) != 0)
        wrong("the pairs are gone");
}

/* ---- All of it */

static void keep(const char *path, const struct bytes *b)
{
    fi_write_file_bytes(path, b->data, b->size);
}

void sweep_values(void)
{
    char dir[] = "/tmp/gpstiles_fi_values_XXXXXX", name[12][64];
    static const char *const NAME[12] = {"a.gpt2", "b.gpt2", "all.gpt2", "exact.gpt2", "merged.gpt2", "one", "two", "work", "tracks.gpt2", "ta.gpt2", "tb.gpt2", "three"};
    static struct part part[PARTS];
    static struct asking ask_plain, ask_cached;
    const struct build_finish_opts plain = {.format = BUILD_FORMAT_V2, .pyr_thresh = GPT2_MIN_PYR_THRESH, .time_step = STEP},
                                   grid = {.format = BUILD_FORMAT_V2, .has_grid = 1, .grid_anchor = ANCHOR, .time_step = STEP, .by_time = 1};
    struct build_finish_opts exact = grid, tracked = grid;
    exact.pyr_thresh = GPT2_MIN_PYR_THRESH;
    exact.seconds = tracked.seconds = 1;
    tracked.tracks = 2u; /* by the second column, the names */
    now.what = "values_setup";
    if (mkdtemp(dir) == NULL)
        wrong("no folder");
    for (size_t i = 0u; i < 12u; i++)
        snprintf(name[i], sizeof name[i], "%s/%s", dir, NAME[i]);
    too_much_work(name[0]);
    too_many_pairs(name[0]);
    rows_to_the_last_one(name[0]);
    the_first_wrong_share(name[0]);
    for (uint32_t f = 0u; f < PARTS; f++) {
        write_text(&part[f], f);
        sweep("values_import", import_job, &part[f], STREAMS | WHOLE | (f > 0u ? FEW : 0u));
        write_raw(&part[f]); /* and gives the same bytes */
        sweep("values_import_raw", import_raw_job, &part[f], STREAMS | WHOLE | (f > 0u ? FEW : 0u));
        part[f].points = own_file();
        if (fwrite(part[f].want.data, 1u, part[f].want.size, part[f].points) != part[f].want.size || fflush(part[f].points) != 0)
            wrong("no room for the points");
    }

    struct building of[5] = {{.part = part, .parts = PARTS, .opts = plain, .chunk = 1100u}, {.part = part, .parts = PARTS, .opts = exact, .chunk = 1100u},
                             {.part = part, .parts = 1u, .opts = grid, .chunk = 900u},      {.part = part, .from = 1u, .parts = 1u, .opts = grid, .chunk = 900u},
                             {.part = part, .parts = PARTS, .opts = grid, .chunk = 1100u}};
    sweep("values_build", build_job, &of[0], STREAMS);
    sweep("values_build_exact", build_job, &of[1], STREAMS);
    for (int i = 2; i < 5; i++) { /* the files for what follows */
        now.what = "values_setup";
        if (build_job(&of[i]) != 1)
            wrong("a build failed");
        keep(name[i - 2], &of[i].want);
        must_verify(name[i - 2], 0);
    }
    keep(name[3], &of[1].want);
    must_verify(name[3], 0);

    struct building by_name[4] = {{.part = part, .parts = PARTS, .opts = tracked, .chunk = 1100u},       /* sorted in runs, see TRACKS_LEAST in the Makefile */
                                  {.part = part, .parts = 1u, .opts = tracked, .chunk = 900u},           {.part = part, .from = 1u, .parts = 1u, .opts = tracked, .chunk = 900u},
                                  {.part = part, .from = 1u, .parts = 1u, .opts = tracked, .chunk = 900u}};
    by_name[3].opts.tracks = 0u;
    sweep("values_build_tracks", build_job, &by_name[0], STREAMS);
    for (int i = 0; i < 4; i++) {
        now.what = "values_setup";
        if (build_job(&by_name[i]) != 1)
            wrong("a build failed");
        keep(name[i == 3 ? 4 : 8 + i], &by_name[i].want);
        must_verify(name[i == 3 ? 4 : 8 + i], i < 3);
    }
    /* One input has tracks, the other gets them. */
    struct merging merge_tracks = {.in = {name[9], name[4]}, .out = name[7], .dir = dir, .want = &by_name[0].want,
                                   .opts = {.mem_bytes = 1u << 17, .has_grid = 1, .grid_anchor = ANCHOR, .grid_step = STEP, .tracks = "type"}};
    sweep("values_merge_tracks", merge_job, &merge_tracks, STREAMS);
    (void)unlink(name[4]);
    (void)unlink(name[7]);
    struct checking tracks_right = {.path = name[8], .tracks = 1}, right = {.path = name[3]};
    sweep("values_verify_tracks", verify_job, &tracks_right, 0u);

    struct merging merge = {.in = {name[0], name[1]}, .out = name[4], .dir = dir, .want = &of[4].want,
                            .opts = {.mem_bytes = 1u << 20, .has_grid = 1, .grid_anchor = ANCHOR, .grid_step = STEP}};
    sweep("values_merge", merge_job, &merge, STREAMS); /* its temporary files */
    ask_plain.path = ask_cached.path = name[3];
    ask_cached.cached = 1;
    sweep("values_ask", ask_job, &ask_plain, 0u);
    sweep("values_ask_cached", ask_job, &ask_cached, 0u);
    if (memcmp(&ask_plain.want, &ask_cached.want, sizeof ask_plain.want) != 0 || ask_plain.want.pass[0] == 0u || ask_plain.want.points[0][1] == 0u)
        wrong("the answers with a cache are others");
    sweep("values_verify", verify_job, &right, 0u);

    now.what = "values_setup";
    const char *const segment[PARTS] = {name[0], name[1]};
    for (int i = 0; i < 2; i++) { /* folders: `one` with a manifest of the first part, `two` with one of both */
        char path[96], err[256] = "";
        struct manifest_commit_info info;
        snprintf(path, sizeof path, "%s/m.gpsm", name[5 + i]);
        if (mkdir(name[5 + i], 0700) != 0 || manifest_cmd_add(path, segment, (size_t)i + 1u, &info, err, sizeof err) != 0)
            wrong(err);
    }
    struct managing job = {.op = OPEN, .base = name[6], .dir = name[7], .more = name[1]};
    sweep("values_manifest_open", manage_job, &job, 0u);
    job.op = COMPACT;
    sweep("values_manifest_compact", manage_job, &job, FEW);
    job.op = ROLLUP;
    sweep("values_manifest_rollup", manage_job, &job, FEW);

    char path[96];
    static struct library one, several;
    static struct measuring alone = {.shares = 1u}, together = {.shares = 1u};
    snprintf(path, sizeof path, "%s/m.gpsm", name[7]); /* with the rollup */
    now.what = "values_setup";
    if (manage_job(&job) != 1)
        wrong("no rollup");
    alone.path = one.path = name[3];
    together.path = several.path = path;
    sweep("values_measure", measure_job, &alone, 0u);
    sweep("values_measure_manifest", measure_job, &together, FEW);
    alone.shares = together.shares = 0u; /* the answers must be the same */
    sweep("values_measure_shares", measure_job, &alone, 0u);
    sweep("values_measure_threads", measure_job, &alone, THREADS);
    together.shares = 3u; /* its files are too small for more than one of their own accord */
    sweep("values_measure_manifest_threads", measure_job, &together, FEW | THREADS);

    /* The same questions, answered name by name; and the rows in that order */
    static struct measuring tracks = {.shares = 1u, .way = 3}, both = {.shares = 1u, .way = 3};
    char path3[96], err[256] = "";
    const char *const by_names[PARTS] = {name[9], name[10]};
    struct manifest_commit_info info;
    now.what = "values_setup";
    snprintf(path3, sizeof path3, "%s/m.gpsm", name[11]);
    if (mkdir(name[11], 0700) != 0 || manifest_cmd_add(path3, by_names, PARTS, &info, err, sizeof err) != 0)
        wrong(err);
    tracks.path = name[8];
    both.path = path3;
    sweep("values_measure_tracks", measure_job, &tracks, 0u);
    sweep("values_measure_tracks_manifest", measure_job, &both, FEW);
    now.what = "values_measure_tracks";
    if (tracks.want.tracked == 0u || memcmp(&tracks.want, &alone.want, offsetof(struct asked, tracked)) != 0 || memcmp(&tracks.want, &both.want, sizeof both.want) != 0)
        wrong("other answers than by place");
    tracks.shares = 0u;
    both.shares = 3u;
    sweep("values_measure_tracks_threads", measure_job, &tracks, THREADS);
    sweep("values_measure_tracks_manifest_threads", measure_job, &both, FEW | THREADS);
    gpt2_set_way_for_test(0);
    questions_that_take_too_long(name[3]);
    questions_that_take_too_long(name[8]);
    questions_that_take_too_long(path3);
    sweep("values_library", library_job, &one, 0u);
    sweep("values_library_manifest", library_job, &several, FEW);
    static struct library with_tracks = {.tracks = 1}, tracks_in_two = {.tracks = 1};
    with_tracks.path = name[8];
    tracks_in_two.path = path3;
    sweep("values_library_tracks", library_job, &with_tracks, FEW);
    sweep("values_library_tracks_manifest", library_job, &tracks_in_two, FEW);

    job.op = ADD;
    job.base = name[5];
    sweep("values_manifest_add", manage_job, &job, FEW);

    for (int i = 5; i < 8; i++)
        fi_rm_tree_shallow(name[i]);
    fi_rm_tree_shallow(name[11]);
    fi_rm_tree_shallow(dir);
    for (uint32_t f = 0u; f < PARTS; f++) {
        fclose(part[f].text);
        fclose(part[f].points);
        fclose(part[f].raw);
        fclose(part[f].names);
        free(part[f].want.data);
    }
    for (int i = 0; i < 5; i++)
        free(of[i].want.data);
    for (int i = 0; i < 4; i++)
        free(by_name[i].want.data);
}
