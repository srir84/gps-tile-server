/* fuzz_zones.c: libFuzzer target 9 — zones (.gpzone), the tables with their numbers of points (.gpzt), and the answers from these (step 48).
 * An input is a .gpzone, a .gpzt, or anything else: then its bytes choose the corners of polygons, many of them where points are. What the
 * program makes of it is worked out here once more in the simplest way: a second reader for both files, each point against each edge, each
 * answer number by number. Both have to refuse the same files and to say the same.
 * catches: reads beyond a file's end, a broken file that is taken, a point on an edge or a corner in the wrong zone, numbers at the wrong
 * time or in the wrong zone, an answer from a damaged table, and one that is refused although all it needs is there. */
#define _POSIX_C_SOURCE 200809L
#include "fuzz_targets.h"

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#include "build.h"
#include "geo.h"
#include "import.h"
#include "tilefile.h"
#include "zone_bytes.h"
#include "zones.h"
#include "ztable.h"

#define POINTS 1000u
#define STEP 60u
#define ANCHOR INT64_C(1700000040)
#define EARLY 70u          /* the step of the first point: it isn't in the first 64 */
#define MOST_CORNERS 400u  /* of zones whose points are counted */
#define MOST_ZONES 300u

static uint64_t g_counted, g_answers;

uint64_t fuzz_zones_counted_hits(void)
{
    return g_counted;
}

uint64_t fuzz_zones_answer_hits(void)
{
    return g_answers;
}

UNWATCHED static void demand(int right, const char *what)
{
    if (!right) {
        fprintf(stderr, "fuzz_zones: %s\n", what);
        abort();
    }
}

/* ---- The points: data[0] with times, in a slot of a grid; data[1] the same without ---- */

static struct {
    uint32_t x, y, step;
} point[POINTS];
static struct tilefile g_data[2];
static struct zones_file g_file[2] = {{.name = "timed.gpt2", .tf = &g_data[0]}, {.name = "untimed.gpt2", .tf = &g_data[1]}};
static FILE *g_table; /* where the program writes tables */

static uint32_t place(unsigned i) /* where corners and points meet */
{
    static const uint32_t at[16] = {0u,          1u,           65536u,       268435455u,  268435456u,  268435457u,  268436480u,  1073741824u,
                                    2147483647u, 2147483648u, 2147483649u, 3221225472u, 4293918720u, 4294967293u, 4294967294u, 4294967295u};
    return at[i % 16u];
}

static FILE *open_temp(void *ctx)
{
    (void)ctx;
    return tmpfile();
}

static void make_data(void)
{
    for (unsigned i = 0u; i < POINTS; i++) {
        if (i < 256u) { /* a lattice over the whole map, with its edges */
            point[i].x = place(i % 16u);
            point[i].y = place(i / 16u);
        } else if (i < 800u) { /* a crowd, three units from one to the next */
            point[i].x = 268435456u + 3u * (i % 32u);
            point[i].y = 268435456u + 3u * (i / 32u);
        } else { /* two places with 100 points each */
            point[i].x = i % 2u ? 268435456u + 6u : 2147483648u;
            point[i].y = 268435456u + 33u;
        }
        point[i].step = EARLY + (i * 37u) % 200u;
    }
    for (int timed = 1; timed >= 0; timed--) {
        FILE *in = tmpfile(), *runs = tmpfile(), *out = tmpfile();
        demand(in != NULL && runs != NULL && out != NULL, "no temporary files");
        unsigned char head[IMPORT_TIMED_HEADER_SIZE], record[16];
        import_encode_timed_header(head, POINTS);
        demand(!timed || fwrite(head, 1, sizeof head, in) == sizeof head, "write");
        for (unsigned i = 0u; i < POINTS; i++) {
            put_le(record, geo_code(point[i].x, point[i].y), 8u);
            put_le(record + 8, (uint64_t)(ANCHOR + (int64_t)point[i].step * STEP + (int64_t)(i % STEP)), 8u);
            demand(fwrite(record, timed ? 16u : 8u, 1, in) == 1u, "write");
        }
        rewind(in);
        struct build *b = build_start(4096u, runs);
        struct build_finish_opts opts = {.format = BUILD_FORMAT_V2, .time_step = timed ? STEP : 0u, .has_grid = timed, .grid_anchor = timed ? ANCHOR : 0,
                                         .open_tmp = open_temp};
        struct build_header header;
        size_t used = 0u;
        demand(b != NULL && build_add_mode(b, in, timed ? 2 : 1) == BUILD_OK && build_finish_opts(b, out, &opts, &header, &used) == BUILD_OK &&
                   fflush(out) == 0 && fseeko(out, 0, SEEK_END) == 0,
               "build");
        build_free(b);
        const off_t size = ftello(out);
        const int fd = dup(fileno(out));
        demand(fd >= 0 && tilefile_open_v2_fd(fd, (uint64_t)size, NULL, &g_data[!timed]) == TILEFILE_OK &&
                   tilefile_header_fingerprint(&g_data[!timed], &g_file[!timed].fp1, &g_file[!timed].fp2) == 0,
               "open the data");
        fclose(in);
        fclose(runs);
        fclose(out);
    }
    g_table = tmpfile();
    demand(g_table != NULL, "no temporary file");
}

/* ---- A second reader ---- */

struct bytes {
    const uint8_t *p, *end;
    int bad;
};

UNWATCHED static uint64_t leb(struct bytes *b)
{
    uint64_t v = 0u;
    for (unsigned shift = 0u;; shift += 7u) {
        if (b->bad || b->p == b->end || shift > 63u) {
            b->bad = 1;
            return 0u;
        }
        const uint64_t c = *b->p++;
        if ((shift == 63u && (c & 127u) > 1u) || (c == 0u && shift > 0u))
            b->bad = 1; /* more than 64 bits, or longer than need be */
        v |= (c & 127u) << shift;
        if (c < 128u)
            return b->bad ? 0u : v;
    }
}

static int plain(const uint8_t *p, size_t n) /* UTF-8 without control characters */
{
    for (size_t i = 0u; i < n;) {
        uint32_t c = p[i], least = 0u;
        size_t more = 0u;
        if (c >= 0xf0u && c < 0xf8u) {
            more = 3u, c &= 7u, least = 0x10000u;
        } else if (c >= 0xe0u && c < 0xf0u) {
            more = 2u, c &= 15u, least = 0x800u;
        } else if (c >= 0xc0u && c < 0xe0u) {
            more = 1u, c &= 31u, least = 0x80u;
        } else if (c >= 0x80u) {
            return 0;
        }
        if (more > n - i - 1u)
            return 0;
        for (size_t k = 1u; k <= more; k++) {
            if (p[i + k] >> 6 != 2u)
                return 0;
            c = c << 6 | (p[i + k] & 63u);
        }
        if (c < least || c > 0x10ffffu || (c >= 0xd800u && c < 0xe000u) || c < 32u || (c >= 127u && c < 160u))
            return 0;
        i += 1u + more;
    }
    return 1;
}

UNWATCHED static uint64_t get64(const uint8_t *p)
{
    return get32(p) | (uint64_t)get32(p + 4) << 32;
}

static int only_zeros(const uint8_t *p, size_t n)
{
    for (size_t i = 0u; i < n; i++) {
        if (p[i] != 0u)
            return 0;
    }
    return 1;
}

struct label {
    const uint8_t *id, *name;
    size_t id_size, name_size;
};

/* The head and the names of a .gpzone; label[] has room for 4,096. */
static int read_names(const uint8_t *f, uint64_t size, struct label *label)
{
    if (size < 64u || size > 16777216u || memcmp(f, "GPSZONE1\1\0\0", 12) != 0 || !only_zeros(f + 44, 16) || crc32(0u, f, 60u) != get32(f + 60))
        return 0;
    const uint32_t zones = get32(f + 12), names = get32(f + 28);
    if (zones == 0u || zones > 4096u || (uint64_t)names + get32(f + 32) + 64u != size || crc32(0u, f + 64, names) != get32(f + 36))
        return 0;
    struct bytes b = {f + 64, f + 64 + names, 0};
    for (uint32_t i = 0u; i < 2u * zones && !b.bad; i++) {
        const uint64_t n = leb(&b);
        if (b.bad || n > (i % 2u ? 200u : 64u) || (i % 2u == 0u && n == 0u) || n > (uint64_t)(b.end - b.p) || !plain(b.p, (size_t)n))
            return 0;
        if (i % 2u) {
            label[i / 2u].name = b.p;
            label[i / 2u].name_size = (size_t)n;
        } else {
            label[i / 2u].id = b.p;
            label[i / 2u].id_size = (size_t)n;
        }
        b.p += n;
    }
    return !b.bad && b.p == b.end;
}

/* The corners in the shapes, and how many of each thing: count[] polygons, rings, corners. `corner` may be NULL. */
UNWATCHED static int read_shapes(const uint8_t *p, const uint8_t *end, uint32_t zones, struct corner *corner, uint64_t count[3])
{
    struct bytes b = {p, end, 0};
    int64_t x = 0, y = 0;
    count[0] = count[1] = count[2] = 0u;
    for (uint32_t z = 0u; z < zones && !b.bad; z++) {
        const uint64_t polygons = leb(&b);
        for (uint64_t g = 0u; g < polygons && !b.bad; g++, count[0]++) {
            const uint64_t rings = leb(&b);
            for (uint64_t r = 0u; r < rings && !b.bad; r++, count[1]++) {
                const uint64_t corners = leb(&b);
                b.bad |= corners < 3u;
                for (uint64_t c = 0u; c < corners && !b.bad; c++, count[2]++) {
                    const uint64_t u = leb(&b), v = leb(&b);
                    if (b.bad || u > UINT64_C(1) << 33 || v > UINT64_C(1) << 33)
                        return 0;
                    x += u % 2u ? -(int64_t)(u / 2u) - 1 : (int64_t)(u / 2u);
                    y += v % 2u ? -(int64_t)(v / 2u) - 1 : (int64_t)(v / 2u);
                    if (x < 0 || y < 0 || x > (int64_t)UINT32_MAX || y > (int64_t)UINT32_MAX)
                        return 0;
                    if (corner != NULL)
                        corner[count[2]] = (struct corner){z, (uint32_t)g, (uint32_t)r, (uint32_t)x, (uint32_t)y};
                }
            }
        }
    }
    return !b.bad && b.p == b.end;
}

struct table {
    const uint8_t *f;
    int64_t epoch;
    uint64_t count;
    uint32_t step, first, last, zones, columns, blocks;
    uint64_t data, rows; /* where these begin */
    struct label label[4096];
    uint8_t *row_ok, *block_ok;
    uint64_t *n; /* n[(block * columns + column) * 64 + step in the block] */
};

static const uint8_t *row_of(const struct table *t, uint32_t block)
{
    return t->f + t->rows + (uint64_t)block * (24u + 8u * t->columns);
}

/* 1 if a row's totals can be: none has more points than there are, and at the end they are all there. */
UNWATCHED static int totals_can_be(const struct table *t, uint32_t block)
{
    const uint8_t *row = row_of(t, block);
    for (uint32_t c = 0u; c < t->columns; c++)
        if (get64(row + 16u + 8u * c) > t->count)
            return 0;
    return block < t->blocks || get64(row + 16u) == t->count;
}

/* The same after each step of a block. */
UNWATCHED static int numbers_can_be(const struct table *t, uint32_t block)
{
    for (uint32_t c = 0u; c < t->columns; c++) {
        wide sum = get64(row_of(t, block) + 16u + 8u * c);
        for (uint32_t s = 0u; s < 64u; s++)
            sum += t->n[((uint64_t)block * t->columns + c) * 64u + s];
        if (sum > t->count)
            return 0;
    }
    return 1;
}

/* Reads the block's numbers. */
UNWATCHED static int read_block(struct table *t, uint32_t block)
{
    const uint8_t *row = row_of(t, block);
    const uint64_t at = get64(row), size = get32(row + 8), cells = 64u * (uint64_t)t->columns;
    if (at < t->data || at > t->rows || size > t->rows - at || crc32(0u, t->f + at, (uInt)size) != get32(row + 12))
        return 0;
    struct bytes b = {t->f + at, t->f + at + size, 0};
    uint64_t cell = 0u;
    int run = 0; /* of zeros, which must not follow another one */
    while (cell < cells && !b.bad) {
        const uint64_t token = leb(&b), zeros = token / 2u;
        if (b.bad || token < 2u || (token % 2u && (run || zeros > cells - cell)))
            return 0;
        run = token % 2u != 0u;
        if (token % 2u == 0u)
            t->n[(uint64_t)block * cells + cell] = zeros;
        cell += token % 2u ? zeros : 1u;
    }
    return !b.bad && b.p == b.end;
}

/* The CRC-32 that a row must have: it belongs to the table's data (their fingerprint is at 16) and zones (their header's CRC-32 is at 572). */
static uint32_t row_crc(const uint8_t *f, const uint8_t *row, uint64_t bytes)
{
    return (uint32_t)crc32(crc32(crc32(0u, f + 16, 16u), f + 572, 4u), row, (uInt)(bytes - 4u));
}

/* NULL if it isn't a table. What is damaged in one is in row_ok and block_ok. */
UNWATCHED static struct table *read_table(const uint8_t *f, size_t size)
{
    if (size < 576u || memcmp(f, "GPSSIDE1\1\0\0\0GPZT", 16) != 0 || get64(f + 48) != size || get32(f + 56) != 3u || get32(f + 60) != 0u ||
        crc32(0u, f, 508u) != get32(f + 508) || !only_zeros(f + 136, 24) || !only_zeros(f + 184, 324))
        return NULL;
    struct table *t = calloc(1u, sizeof *t);
    demand(t != NULL, "no memory");
    t->f = f;
    t->count = get64(f + 32);
    t->epoch = (int64_t)get64(f + 160);
    t->step = get32(f + 168);
    t->first = get32(f + 172);
    t->last = get32(f + 176);
    t->zones = get32(f + 180);
    t->columns = 3u + t->zones;
    int ok = t->first <= t->last && t->last < 65536u && t->zones <= 4096u &&
             (t->step == 0u ? t->epoch == 0 && t->last == 0u : t->epoch >= -INT64_C(62135596800) && t->epoch <= INT64_C(253402300799));
    if (ok) {
        t->blocks = t->step == 0u ? 0u : t->last / 64u - t->first / 64u + 1u;
        uint64_t at = 512u;
        const uint64_t rows = (t->blocks + UINT64_C(1)) * (24u + 8u * t->columns);
        for (unsigned i = 0u; i < 3u && ok; i++) {
            const uint8_t *s = f + 64 + 24 * i;
            ok = memcmp(s, &"ZONEDATAROWS"[4u * i], 4) == 0 && get64(s + 8) == at && get64(s + 16) <= size - at && (i != 2u || get64(s + 16) == rows);
            at += ok ? get64(s + 16) : 0u;
        }
        ok = ok && at == size && read_names(f + 512, get64(f + 80), t->label) && get32(f + 512 + 12) == t->zones;
        t->data = get64(f + 96);
        t->rows = get64(f + 120);
    }
    if (!ok) {
        free(t);
        return NULL;
    }
    t->row_ok = calloc(t->blocks + 1u, 1u);
    t->block_ok = calloc(t->blocks + 1u, 1u);
    t->n = calloc((size_t)t->blocks * t->columns * 64u + 1u, sizeof *t->n);
    demand(t->row_ok != NULL && t->block_ok != NULL && t->n != NULL, "no memory");
    for (uint32_t b = 0u; b <= t->blocks; b++) {
        const uint8_t *row = row_of(t, b);
        const uint32_t bytes = 24u + 8u * t->columns;
        t->row_ok[b] = get32(row + bytes - 8) == b && get32(row + bytes - 4) == row_crc(f, row, bytes) && totals_can_be(t, b);
        t->block_ok[b] = b < t->blocks && t->row_ok[b] && read_block(t, b) && numbers_can_be(t, b);
    }
    return t;
}

static void free_table(struct table *t)
{
    if (t != NULL) {
        free(t->row_ok);
        free(t->block_ok);
        free(t->n);
    }
    free(t);
}

/* ---- Answers ---- */

/* The column's points before step k, added to *sum. 0 if that is damaged, or can't be. */
UNWATCHED static int before(const struct table *t, uint32_t column, int64_t k, wide *sum)
{
    const int64_t begin = t->first / 64u * 64u;
    wide points = 0;
    if (k <= t->first)
        return 1; /* there are none: nobody has to look */
    const uint32_t block = k > t->last ? t->blocks : (uint32_t)(k - begin) / 64u, inside = k > t->last ? 0u : (uint32_t)(k - begin) % 64u;
    if (!t->row_ok[block] || (inside > 0u && !t->block_ok[block]))
        return 0;
    points += get64(row_of(t, block) + 16u + 8u * column);
    for (uint32_t s = 0u; s < inside; s++)
        points += t->n[((uint64_t)block * t->columns + column) * 64u + s];
    *sum += points;
    return 1;
}

/* Can a bin have these numbers: points, those in any zone, those in several, and then each zone's, or only one of them? */
UNWATCHED static int possible(const wide *n, size_t next, uint32_t zones, int all)
{
    const wide any = n[next], several = n[2u * next];
    wide sum = 0, alone = 0;
    int ok = several >= 0 && several <= any && any <= n[0];
    for (uint32_t z = 0u; z < zones; z++) {
        const wide points = n[(3u + (size_t)z) * next];
        ok &= points >= 0 && points <= any;
        sum += points;
        alone += points > several ? points - several : 0;
    }
    /* A point in several zones counts at least twice; and a zone has at most all of these, so the rest of its points are in no other one. */
    return ok && (!all || (sum >= any + several && alone <= any - several));
}

/* What an answer has to say next. */
UNWATCHED static void next(const char **p, const char *format, ...)
{
    char want[128];
    va_list args;
    va_start(args, format);
    const int n = vsnprintf(want, sizeof want, format, args);
    va_end(args);
    demand(n >= 0 && (size_t)n < sizeof want && strncmp(*p, want, (size_t)n) == 0, "another answer");
    *p += n;
}

UNWATCHED static void next_quoted(const char **p, const uint8_t *s, size_t n, int csv)
{
    next(p, "\"");
    for (size_t i = 0u; i < n; i++) {
        if (s[i] == '"')
            next(p, csv ? "\"" : "\\");
        if (s[i] == '\\' && !csv)
            next(p, "\\");
        demand(**p == (char)s[i], "another name");
        (*p)++;
    }
    next(p, "\"");
}

static wide floor_div(wide a, wide b)
{
    return a / b - (a % b < 0);
}

/* Asks the program and checks the answer. shift[i]: how many steps table i begins after the first one. */
UNWATCHED static void ask(const struct table *t, const struct ztable *const *tables, const int64_t *shift, size_t n, const struct zonal_ask *q)
{
    struct text out = {0};
    const enum zonal_status status = zonal_answer(tables, n, "data", "set", q, &out);
    demand(status != ZONAL_IO_ERROR, "can't read its file");
    uint32_t zone = 0u, zones = t->zones;
    if (q->zone != NULL) {
        while (zone < zones && (t->label[zone].id_size != strlen(q->zone) || memcmp(t->label[zone].id, q->zone, strlen(q->zone)) != 0))
            zone++;
        demand((zone == zones) == (status == ZONAL_NO_ZONE), "which zones there are");
        zones = 1u;
    }
    const int no_time = t->step == 0u && (q->has_time || q->every != 0u);
    const int bad_every = t->step != 0u && q->every % t->step != 0u;
    if (status == ZONAL_NO_ZONE || status == ZONAL_NO_MEMORY)
        goto end;
    demand(no_time == (status == ZONAL_NO_TIME) && bad_every == (status == ZONAL_BAD_EVERY), "whether it can be asked");
    if (no_time || bad_every)
        goto end;
    wide lo = 0, hi = 0;
    int parts = 0;
    if (t->step != 0u) {
        lo = q->has_time ? -floor_div(-((wide)q->t0 - t->epoch), t->step) : (wide)t->first;
        hi = q->has_time ? floor_div((wide)q->t1 - t->epoch, t->step) : (wide)shift[n - 1u] + t->last;
        if (q->has_time && q->seconds) { /* then a point counts by its own second, and there is an answer only if the window parts no step's points */
            const wide from = (wide)q->t0 - t->epoch, to = (wide)q->t1 + 1 - t->epoch;
            parts = (from % t->step != 0 && (q->every != 0u || (q->t0 > q->first && q->t0 <= q->last))) ||
                    (to % t->step != 0 && q->t1 >= q->first && q->t1 < q->last);
            lo = q->t0 <= q->first && lo > t->first ? (wide)t->first : lo; /* it begins or ends in the first point's step, but before that point */
            hi = q->t1 < q->first && hi >= t->first ? (wide)t->first - 1 : hi;
        }
    }
    demand(parts == (status == ZONAL_CUTS_STEP), "whether the window parts a step");
    if (parts)
        goto end;
    const wide length = q->every != 0u ? (wide)(q->every / t->step) : (wide)1 << 90;
    const wide bins = hi < lo ? 1 : (hi - lo) / length + 1;
    demand((bins > 262144 / zones) == (status == ZONAL_TOO_MANY), "how many numbers there may be");
    if (status == ZONAL_TOO_MANY)
        goto end;
    const uint32_t columns = 3u + zones;
    wide *number = calloc((size_t)bins * columns, sizeof *number);
    demand(number != NULL, "no memory");
    int damaged = 0;
    for (wide i = 0; i < bins && hi >= lo; i++) {
        const wide from = lo + product(i, length), to = i + 1 < bins ? from + length : hi + 1;
        for (size_t k = 0u; k < n; k++) {
            if (lo - shift[k] > t->last || hi - shift[k] < t->first)
                continue; /* nothing of this table is asked for */
            for (uint32_t c = 0u; c < columns; c++) {
                const uint32_t column = c < 3u ? c : c + zone;
                wide a = 0, b = 0;
                const wide most = (wide)1 << 62, here = from - shift[k], there = to - shift[k];
                damaged |= !before(t, column, (int64_t)(here < -most ? -most : here), &a) || !before(t, column, (int64_t)(there > most ? most : there), &b);
                number[(size_t)c * (size_t)bins + (size_t)i] += b - a;
            }
        }
    }
    if (t->step == 0u) {
        damaged = 0;
        for (uint32_t c = 0u; c < columns; c++) {
            number[c] = 0;
            for (size_t k = 0u; k < n; k++)
                damaged |= !before(t, c < 3u ? c : c + zone, 1, &number[c]);
        }
    }
    for (size_t i = 0u; i < (size_t)bins; i++)
        damaged |= !possible(number + i, (size_t)bins, zones, zones == t->zones);
    if (t->count >> 50 != 0u) /* no file has so many: the program's sums may go over 2^64 */
        damaged |= status == ZONAL_CORRUPT;
    demand(damaged == (status == ZONAL_CORRUPT), damaged ? "an answer from a damaged table" : "a table that is well is called damaged");
    if (!damaged) {
        demand(status == ZONAL_OK, "no answer");
        text_put(&out, "", 1u);
        demand(!out.failed, "no memory");
        const char *p = out.data;
        const int64_t start = hi < lo ? q->t0 : (int64_t)(t->epoch + product(lo, t->step)); /* without a step: where it was asked for */
        const wide seconds = hi < lo ? 0 : product(hi - lo + 1, t->step), most = UINT64_MAX;
        if (q->csv) {
            next(&p, "zone,name,start,points\n");
        } else {
            next(&p, "{\"id\":\"data\",\"zones\":\"set\",\"zv\":\"%016" PRIx64 "%016" PRIx64 "\",\"bins\":%u", tables[0]->zones.fp1, tables[0]->zones.fp2,
                 (unsigned)bins);
            if (t->step != 0u)
                next(&p, ",\"start\":%" PRId64 ",\"every\":%" PRIu64, start, q->every != 0u ? q->every : (uint64_t)(seconds > most ? most : seconds));
        }
        for (uint32_t c = q->csv ? 3u : 0u; c < columns; c++) {
            const struct label *l = &t->label[c < 3u ? 0u : c - 3u + zone];
            static const char *const HEAD[3] = {"points", "in_any_zone", "in_several_zones"};
            if (!q->csv && c < 3u) {
                next(&p, ",\"%s\":[", HEAD[c]);
            } else if (!q->csv) {
                next(&p, c == 3u ? ",\"counts\":[{\"id\":" : ",{\"id\":");
                next_quoted(&p, l->id, l->id_size, 0);
                next(&p, ",\"name\":");
                next_quoted(&p, l->name, l->name_size, 0);
                next(&p, ",\"points\":[");
            }
            for (size_t i = 0u; i < (size_t)bins; i++) {
                const uint64_t v = (uint64_t)number[(size_t)c * (size_t)bins + i];
                if (!q->csv) {
                    next(&p, "%s%" PRIu64, i > 0u ? "," : "", v);
                    continue;
                }
                next_quoted(&p, l->id, l->id_size, 1);
                next(&p, ",");
                next_quoted(&p, l->name, l->name_size, 1);
                next(&p, ",");
                if (t->step != 0u) {
                    const time_t at = (time_t)((wide)start + product((wide)i, (wide)q->every));
                    struct tm tm;
                    if (at >= -INT64_C(62135596800) && at <= INT64_C(253402300799)) {
                        demand(gmtime_r(&at, &tm) != NULL, "gmtime_r");
                        next(&p, "%04d-%02d-%02dT%02d:%02d:%02dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
                    } else {
                        p += strcspn(p, ",");
                    }
                }
                next(&p, ",%" PRIu64 "\n", v);
            }
            if (!q->csv)
                next(&p, c < 3u ? "]" : "]}");
        }
        if (!q->csv)
            next(&p, "]}\n");
        demand(*p == '\0' && p == out.data + out.length - 1u, "more than an answer");
        g_answers++;
    }
    free(number);
end:
    free(out.data);
}

static uint32_t g_random;

static uint64_t some(uint64_t n) /* 0 .. n - 1 */
{
    g_random = g_random * UINT32_C(1664525) + UINT32_C(1013904223);
    return ((uint64_t)(g_random >> 4) << 20 ^ g_random >> 12) % n;
}

/* Asks many things of a table. */
UNWATCHED static void ask_all(const struct table *t, const struct ztable *z)
{
    const int64_t s = t->step == 0u ? 1 : t->step, a = t->epoch + t->first * s, b = t->epoch + t->last * s, span = b - a + s;
    const uint64_t some_every = (uint64_t)(span / s / 40 + 1) * (uint64_t)s, step = t->step;
    char last[65], none[] = "no such zone";
    const struct label *l = &t->label[t->zones - 1u];
    memcpy(last, l->id, l->id_size);
    last[l->id_size] = '\0';
    struct zonal_ask q[24] = {
        {.every = 0u},
        {.every = step != 0u ? some_every : 0u},
        {.every = step != 0u ? some_every : 0u, .csv = 1},
        {.has_time = 1, .t0 = a, .t1 = b},
        {.has_time = 1, .t0 = a + 1, .t1 = b - 1, .every = some_every},
        {.has_time = 1, .t0 = a - 5 * s, .t1 = b + 5 * s, .every = 64u * some_every, .csv = 1},
        {.has_time = 1, .t0 = b + 1, .t1 = b + 100 * s},
        {.has_time = 1, .t0 = a - 100 * s, .t1 = a - 1},
        {.has_time = 1, .t0 = b, .t1 = a},
        {.has_time = 1, .t0 = INT64_MIN, .t1 = INT64_MAX, .zone = last},
        {.has_time = 1, .t0 = a - (INT64_C(1) << 40), .t1 = b, .every = (uint64_t)s},
        {.has_time = 1, .t0 = INT64_MIN + 1, .t1 = b, .every = (UINT64_C(1) << 60) / (uint64_t)s * (uint64_t)s, .csv = 1},
        {.every = (uint64_t)s + 1u},
        {.zone = last, .every = step != 0u ? (uint64_t)s * (uint64_t)(span / s / 3000 + 1) : 0u},
        {.zone = none},
        {.zone = last, .csv = 1},
    };
    size_t n = 16u;
    for (; n < sizeof q / sizeof q[0]; n++) {
        q[n] = (struct zonal_ask){.has_time = (int)some(4u) != 0, .t0 = a - 10 * s + (int64_t)some((uint64_t)(span + 20 * s)), .csv = (int)some(2u)};
        q[n].t1 = q[n].t0 + (int64_t)some((uint64_t)(span + 20 * s));
        q[n].every = some(3u) == 0u ? 0u : (1u + some(9u)) * some_every;
        q[n].zone = some(3u) == 0u ? last : NULL;
        if (some(2u) != 0u) { /* the points' seconds are known, those of the first and the last one, too */
            q[n].seconds = 1;
            q[n].first = a + (int64_t)some((uint64_t)s);
            q[n].last = b + (a == b ? q[n].first - a : (int64_t)some((uint64_t)s));
            const int64_t near[4] = {q[n].first, q[n].last, a + (q[n].t0 - a) / s * s, a + (q[n].t1 - a) / s * s - 1};
            q[n].t0 = some(2u) != 0u ? near[some(3u)] + (int64_t)(some(6u) == 0u) : q[n].t0;
            q[n].t1 = some(2u) != 0u ? near[(some(3u) + 3u) % 4u] : q[n].t1;
            q[n].t1 = q[n].t1 < q[n].t0 ? q[n].t0 : q[n].t1;
        }
    }
    struct ztable second = *z;
    second.epoch += 65536 * s;
    const struct ztable *const both[2] = {z, &second};
    const int64_t shift[2] = {0, 65536};
    for (size_t i = 0u; i < n; i++)
        ask(t, both, shift, 1u, &q[i]);
    if (t->step != 0u && t->blocks < 100u) {
        q[2].every = q[1].every *= 1000u;
        ask(t, both, shift, 2u, &q[0]);
        ask(t, both, shift, 2u, &q[1]);
        q[3].t1 += 65536 * s;
        ask(t, both, shift, 2u, &q[3]);
    }
}

/* ---- What an input is ---- */

UNWATCHED static void check_table(const uint8_t *file, size_t size, int must_open)
{
    const int fd = fileno(g_table);
    struct ztable *z = NULL;
    struct table *t = read_table(file, size);
    demand(ftruncate(fd, 0) == 0 && pwrite(fd, file, size, 0) == (ssize_t)size, "write");
    const int own = dup(fd);
    const enum ztable_status status = ztable_open(own, size, 1, &z);
    demand(status == ZTABLE_NO_MEMORY || (status == ZTABLE_OK) == (t != NULL), t != NULL ? "a table that is right is refused" : "a broken table is taken");
    demand(!must_open || t != NULL, "it isn't a table");
    if (status == ZTABLE_OK) {
        struct text zones = {0};
        const int right = crc32(0u, file + 512, (uInt)get64(file + 80)) == get32(file + 68);
        const enum zonal_status got = ztable_zones(z, &zones);
        demand(got == ZONAL_NO_MEMORY || (got == ZONAL_OK) == right, "whether the zones in it are damaged");
        demand(got != ZONAL_OK || (zones.length == get64(file + 80) && memcmp(zones.data, file + 512, zones.length) == 0), "other zones");
        free(zones.data);
        for (int which = 0; which < 2; which++) { /* it belongs to the data only if its header says all that is true of them */
            const int timed = which == 0;
            const int of = t->count == POINTS && get64(file + 16) == g_file[which].fp1 && get64(file + 24) == g_file[which].fp2 &&
                           get64(file + 40) == g_data[which].size && t->epoch == (timed ? ANCHOR : 0) && t->step == (timed ? STEP : 0u) &&
                           t->first == (timed ? EARLY : 0u) && t->last == (timed ? EARLY + 199u : 0u);
            demand((ztable_unfit(z, &g_file[which], z) == NULL) == of, of ? "the data's own table is refused" : "a table of other data is taken");
        }
        g_random = (uint32_t)crc32(0u, file, (uInt)size);
        ask_all(t, z);
        ztable_close(z);
    } else {
        close(own);
    }
    free_table(t);
}

/* The table that the program makes for these zones, in `*made`, which the caller frees. `twice`: it also has to find it right when it counts again. */
static size_t make_table(const struct zones *z, int which, int twice, uint8_t **made)
{
    const int fd = fileno(g_table);
    char err[256] = "";
    struct zones_result result = {0};
    demand(ftruncate(fd, 0) == 0 && fseeko(g_table, 0, SEEK_SET) == 0, "empty the file");
    if (zones_count(z, &g_file[which], UINT64_C(1) << 32, g_table, -1, &result, err, sizeof err) != 0) {
        demand(strcmp(err, "out of memory") == 0, err);
        return 0u;
    }
    demand(fflush(g_table) == 0, "write");
    const off_t size = lseek(fd, 0, SEEK_END);
    *made = malloc((size_t)size + 1u);
    demand(size > 0 && *made != NULL && pread(fd, *made, (size_t)size, 0) == (ssize_t)size && result.bytes == (uint64_t)size, "read");
    demand(!twice || zones_count(z, &g_file[which], UINT64_C(1) << 32, NULL, fd, &result, err, sizeof err) == 0 || strcmp(err, "out of memory") == 0, err);
    return (size_t)size;
}

/* Counts the points in the zones with these corners, and compares each number of the program's tables. */
UNWATCHED static void check_counts(const struct zones *z, const struct corner *corner, size_t corners, uint32_t zones, uint32_t file_crc)
{
    enum { STEPS = 512 };
    const uint32_t columns = 3u + zones;
    uint32_t *want = calloc((size_t)columns * STEPS, sizeof *want);
    uint8_t *in = malloc(zones);
    demand(want != NULL && in != NULL, "no memory");
    struct {
        size_t first, end;
        uint32_t x0, y0, x1, y1;
    } *polygon = calloc(corners + 1u, sizeof *polygon), *g = polygon;
    demand(polygon != NULL, "no memory");
    for (size_t c = 0u; c < corners; c++) { /* a box around each polygon spares most of the work */
        const struct corner *a = &corner[c];
        if (c == 0u || a->zone != a[-1].zone || a->polygon != a[-1].polygon) {
            g += c > 0u;
            g->first = c;
            g->x0 = g->x1 = a->x;
            g->y0 = g->y1 = a->y;
        }
        g->end = c + 1u;
        g->x0 = a->x < g->x0 ? a->x : g->x0;
        g->y0 = a->y < g->y0 ? a->y : g->y0;
        g->x1 = a->x > g->x1 ? a->x : g->x1;
        g->y1 = a->y > g->y1 ? a->y : g->y1;
    }
    for (unsigned i = 0u; i < POINTS; i++) {
        uint32_t several = 0u;
        const uint32_t x = point[i].x, y = point[i].y;
        memset(in, 0, zones);
        for (g = polygon; g->end != 0u; g++) {
            if (x >= g->x0 && x <= g->x1 && y >= g->y0 && y <= g->y1)
                in[corner[g->first].zone] |= (uint8_t)in_polygon(corner, g->first, g->end, x, y);
        }
        for (uint32_t zone = 0u; zone < zones; zone++) {
            several += in[zone];
            want[(3u + zone) * STEPS + point[i].step] += in[zone];
        }
        want[point[i].step]++;
        want[STEPS + point[i].step] += several > 0u;
        want[2u * STEPS + point[i].step] += several > 1u;
    }
    free(in);
    free(polygon);
    for (int which = 0; which < 2; which++) {
        if (which == 1 && file_crc % 8u != 0u) /* some of them are enough without times, */
            break;
        uint8_t *made = NULL;
        const size_t size = make_table(z, which, file_crc % 8u == 1u, &made); /* and some counted again */
        struct table *t = size == 0u ? NULL : read_table(made, size);
        demand(size == 0u || t != NULL, "it writes a broken table");
        if (t != NULL) {
            demand(t->zones == zones && t->step == (which == 0 ? STEP : 0u) && t->epoch == (which == 0 ? ANCHOR : 0) &&
                       t->first == (which == 0 ? EARLY : 0u) && t->last == (which == 0 ? EARLY + 199u : 0u) && get64(made + 32) == POINTS,
                   "another time or number of points");
            for (uint32_t c = 0u; c < columns; c++) {
                uint64_t total = 0u;
                for (int64_t k = 0; k <= (which == 0 ? STEPS : 1); k++) {
                    wide n = 0;
                    demand(before(t, c, k, &n), "it writes a damaged table");
                    demand(which == 1 || n == total, "another number of points");
                    total = which == 1 && k == 1 ? (uint64_t)n : total;
                    total += which == 0 && k < STEPS ? want[c * STEPS + (size_t)k] : 0u;
                }
                uint64_t all = 0u;
                for (size_t k = 0u; k < STEPS; k++)
                    all += want[c * STEPS + k];
                demand(total == all, "another number of points in all");
            }
            for (uint32_t b = 0u; b < t->blocks; b++)
                demand(t->block_ok[b], "it writes a damaged block");
            if (file_crc % 8u < 3u) /* tables are inputs of their own, too, where they are asked */
                check_table(made, size, 1);
            g_counted++;
        }
        free_table(t);
        free(made);
    }
    free(want);
}

UNWATCHED static void check_zones(const uint8_t *file, size_t size, int must_open)
{
    static struct label label[4096];
    uint64_t count[3] = {0u, 0u, 0u};
    int right = read_names(file, size, label);
    if (right) {
        const uint8_t *shapes = file + 64 + get32(file + 28);
        right = crc32(0u, shapes, (uInt)(file + size - shapes)) == get32(file + 40) && read_shapes(shapes, file + size, get32(file + 12), NULL, count) &&
                count[0] == get32(file + 16) && count[1] == get32(file + 20) && count[2] == get32(file + 24);
    }
    const char *why = NULL;
    struct zones *z = zones_read(file, size, UINT64_MAX, &why);
    demand((z != NULL) == right || (z == NULL && strcmp(why, "out of memory") == 0), right ? "zones that are right are refused" : "broken zones are taken");
    demand(!must_open || right, "these aren't zones");
    if (z != NULL && count[2] <= MOST_CORNERS && get32(file + 12) <= MOST_ZONES) {
        struct corner *corner = malloc(((size_t)count[2] + 1u) * sizeof *corner);
        demand(corner != NULL && read_shapes(file + 64 + get32(file + 28), file + size, get32(file + 12), corner, count), "corners");
        check_counts(z, corner, (size_t)count[2], get32(file + 12), get32(file + 60));
        free(corner);
    }
    zones_free(z);
}

static const char *id_of(uint32_t zone)
{
    static char id[16];
    snprintf(id, sizeof id, "%" PRIu32, zone);
    return id;
}

static const char *name_of(uint32_t zone)
{
    static const char *const NAME[4] = {"", "East \"Harlem\" \\ North", "Zürich, \xf0\x9f\x9a\x95", "a,b"};
    return NAME[zone % 4u];
}

/* Zones whose corners these bytes choose: two bytes each, and before some a byte that begins another ring, polygon or zone. */
static size_t zones_of(const uint8_t *data, size_t size, uint8_t *out)
{
    struct corner corner[MOST_CORNERS];
    size_t n = 0u, start = 0u;
    struct corner at = {0u, 0u, 0u, 268435456u, 268435456u};
    for (size_t i = 0u; i + 1u < size && n < MOST_CORNERS; i += 2u) {
        const uint8_t a = data[i], b = data[i + 1u];
        if (a >= 224u && n - start >= 3u) { /* the ring ends here */
            at.ring = a < 232u ? at.ring + 1u : 0u;
            at.polygon = a < 232u ? at.polygon : a < 240u ? at.polygon + 1u : 0u;
            at.zone += a < 240u ? 0u : 1u + b % 2u;
            start = n;
            continue;
        }
        if (a < 32u) { /* in the lattice */
            at.x = place(a % 16u) + (uint32_t)(b >> 7);
            at.y = place(b % 16u) - (uint32_t)(b >> 6 & 1u);
        } else if (a < 128u) { /* in the crowd, or beside one of its points */
            at.x = 268435456u + (uint32_t)a - 32u;
            at.y = 268435456u + (uint32_t)b % 80u;
        } else if (a < 176u) { /* a little further */
            at.x += (uint32_t)a - 152u;
            at.y += (uint32_t)b - 128u;
        } else { /* far away */
            at.x = (uint32_t)a << 24 | (uint32_t)b << 12;
            at.y = (uint32_t)b << 24 | (uint32_t)a << 9;
        }
        corner[n++] = at;
    }
    if (n - start < 3u) /* too few for a ring */
        n = start;
    return zone_bytes(corner, n, n > 0u ? corner[n - 1u].zone + 1u : 1u, id_of, name_of, out);
}

int fuzz_zones_one(const uint8_t *data, size_t size)
{
    static int ready;
    if (!ready)
        make_data();
    ready = 1;
    uint8_t *exact = malloc(size > 0u ? size : 1u);
    if (exact == NULL)
        return 0;
    if (size > 0u)
        memcpy(exact, data, size);
    if (size >= 8u && memcmp(exact, "GPSZONE1", 8) == 0) {
        check_zones(exact, size, 0);
    } else if (size >= 8u && memcmp(exact, "GPSSIDE1", 8) == 0) {
        check_table(exact, size, 0);
    } else {
        uint8_t *made = malloc(64u + 32u * MOST_CORNERS + 64u * (2u * MOST_CORNERS + 1u));
        demand(made != NULL, "no memory");
        const size_t n = zones_of(exact, size, made);
        uint8_t *fits = malloc(n);
        demand(fits != NULL, "no memory");
        memcpy(fits, made, n);
        free(made);
        check_zones(fits, n, 1);
        free(fits);
    }
    free(exact);
    return 0;
}

/* Seeds for the corpus: 0 to 5 choose corners, 6 to 11 are the zones that these give, 12 to 23 their tables. The size, 0 if there are no more. */
size_t fuzz_zones_seed(unsigned k, uint8_t **out)
{
    static const uint8_t SEED[6][40] = {
        {40, 6, 60, 6, 60, 30, 40, 30, 240, 0, 60, 6, 90, 6, 90, 30, 60, 30},                                                      /* two squares with one edge */
        {4, 4, 8, 4, 8, 8, 4, 8, 224, 0, 38, 12, 50, 12, 50, 24, 38, 24, 232, 0, 33, 1, 36, 9, 34, 9},                             /* with a hole, and another part */
        {0, 0, 15, 0, 15, 15, 0, 15, 240, 0, 0, 0, 15, 15, 0, 15, 240, 1, 0, 0, 15, 15, 15, 0},                                    /* the world and its halves */
        {32, 0, 35, 0, 38, 0, 41, 0, 41, 3, 32, 3, 240, 0, 32, 3, 41, 3, 41, 0, 80, 30, 32, 60},                                   /* along rows of points */
        {200, 7, 180, 250, 190, 90, 240, 1, 40, 40, 160, 170, 140, 160, 150, 100, 240, 0, 7, 143, 9, 200, 40, 9},                  /* far away and near */
        {38, 33, 38, 33, 38, 33, 240, 0, 36, 33, 40, 33, 38, 33, 240, 0, 38, 30, 38, 36, 38, 33},                                  /* without an area, on a crowded place */
    };
    static const uint8_t SIZE[6] = {18, 26, 24, 24, 24, 22};
    if (k >= 24u)
        return 0u;
    (void)fuzz_zones_one(SEED[0], 0u); /* makes the data */
    uint8_t *zones = malloc(1u << 16);
    demand(zones != NULL, "no memory");
    size_t size = SIZE[k % 6u];
    if (k < 6u) {
        memcpy(zones, SEED[k], size);
    } else {
        size = zones_of(SEED[k % 6u], size, zones);
    }
    *out = zones;
    if (k >= 12u) {
        const char *why = NULL;
        struct zones *z = zones_read(zones, size, UINT64_MAX, &why);
        demand(z != NULL, "zones");
        size = make_table(z, k >= 18u, 1, out);
        zones_free(z);
        free(zones);
    }
    return size;
}

#ifdef GPSTILES_LIBFUZZER
extern size_t LLVMFuzzerMutate(uint8_t *Data, size_t Size, size_t MaxSize);

/* What the header says about the rest: sizes, numbers of polygons, rings and corners, checksums. */
static void mend_zones(uint8_t *f, size_t size, unsigned seed)
{
    const uint32_t names = get32(f + 28) <= size - 64u ? get32(f + 28) : (uint32_t)(size - 64u);
    uint64_t count[3];
    put_le(f + 28, names, 4u);
    put_le(f + 32, size - 64u - names, 4u);
    if (seed % 8u != 0u && read_shapes(f + 64 + names, f + size, get32(f + 12), NULL, count)) {
        for (size_t i = 0u; i < 3u; i++)
            put_le(f + 16 + 4 * i, count[i], 4u);
    }
    seal_zones(f, size);
}

/* The same for a table, whose blocks have got longer or shorter. `seed` leaves one thing broken now and then. */
static void mend_table(uint8_t *f, size_t size, unsigned seed)
{
    const uint64_t zones = get32(f + 80), columns = 3u + (uint64_t)(get32(f + 180) % 4097u), row = 24u + 8u * columns;
    const uint32_t first = get32(f + 172) % 65536u, last = get32(f + 176) % 65536u;
    const uint64_t blocks = get32(f + 168) == 0u || last < first ? 0u : last / 64u - first / 64u + 1u, rows = (blocks + 1u) * row;
    if (zones < 64u || zones > size - 512u || rows > size - 512u - zones)
        return;
    const uint64_t at[4] = {512u, 512u + zones, size - rows, size};
    put_le(f + 48, size, 8u);
    if (seed % 16u != 1u)
        mend_zones(f + 512, (size_t)zones, seed / 16u);
    for (uint64_t b = 0u; b <= blocks; b++) {
        uint8_t *r = f + at[2] + b * row;
        const uint64_t from = get64(r), bytes = get32(r + 8);
        if (from >= at[1] && from <= at[2] && bytes <= at[2] - from && seed % 16u != 2u + b)
            put_le(r + 12, crc32(0u, f + from, (uInt)bytes), 4u);
        if (seed % 16u != 8u + b)
            put_le(r + row - 4u, row_crc(f, r, row), 4u);
    }
    for (size_t i = 0u; i < 3u; i++) {
        put_le(f + 68 + 24 * i, crc32(0u, f + at[i], (uInt)(at[i + 1u] - at[i])), 4u);
        put_le(f + 72 + 24 * i, at[i], 8u);
        put_le(f + 80 + 24 * i, at[i + 1u] - at[i], 8u);
    }
    put_le(f + 508, crc32(0u, f, 508u), 4u);
}

size_t LLVMFuzzerCustomMutator(uint8_t *data, size_t size, size_t most, unsigned int seed)
{
    size = LLVMFuzzerMutate(data, size, most);
    if (seed % 8u == 0u)
        return size;
    if (size >= 64u && memcmp(data, "GPSZONE1", 8) == 0)
        mend_zones(data, size, seed / 8u);
    else if (size >= 576u && memcmp(data, "GPSSIDE1", 8) == 0)
        mend_table(data, size, seed / 8u);
    return size;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    return fuzz_zones_one(data, size);
}
#endif
