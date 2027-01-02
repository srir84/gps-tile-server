/* Unit and random tests of how points get values (src/names.c, src/pts.c, src/import.c, the joining in src/columns.c): the rows are made from known
 * values, so what comes out of the import can be compared with what was put into the text. */
#define _POSIX_C_SOURCE 200809L /* fileno */

#include "suites.h"

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "columns.h"
#include "geo.h"
#include "import.h"
#include "lanes.h"
#include "names.h"
#include "pts.h"

static uint64_t below(uint64_t n)
{
    return check_rand() % n;
}

static uint64_t load_le(const unsigned char *p, unsigned bytes)
{
    uint64_t v = 0u;
    for (unsigned i = bytes; i-- > 0u;)
        v = v << 8 | p[i];
    return v;
}

static void store_le(unsigned char *p, uint64_t v, unsigned bytes)
{
    for (unsigned i = 0u; i < bytes; i++)
        p[i] = (unsigned char)(v >> 8u * i);
}

/* ---- Names */

/* Text i of many: 1 to 200 bytes, any of them, no two the same. */
static size_t nth_text(uint32_t i, char out[COLUMN_TEXT])
{
    const size_t size = i < 250u ? 1u : 4u + (i * UINT32_C(2654435761) >> 24) % 197u;
    for (size_t k = 0u; k < size; k++)
        out[k] = (char)(k < 4u ? (size == 1u ? i : i >> 8u * k) : i * 31u + k);
    return size;
}

static void names_get_their_numbers(void)
{
    enum { TEXTS = 70000 };
    uint32_t *const number = calloc(TEXTS, sizeof *number), next = 0u;
    struct names n = {0};
    char text[COLUMN_TEXT];
    CHECK(number != NULL);
    for (uint32_t turn = 0u; turn < 3u * TEXTS; turn++) {
        const uint32_t i = turn < TEXTS ? (uint32_t)below(turn + 1u) : turn < 2u * TEXTS ? turn - TEXTS : (uint32_t)below(TEXTS);
        const uint32_t got = names_number(&n, text, nth_text(i, text));
        if (number[i] == 0u)
            number[i] = ++next;
        CHECK_EQ_U64(number[i], got);
    }
    CHECK(next == TEXTS && n.count == TEXTS);
    const struct column c = {.name_at = n.at};
    for (uint32_t i = 0u; i < TEXTS; i++) {
        size_t size = 0u;
        const char *const t = column_text(&c, number[i], &size);
        CHECK(size == nth_text(i, text) && memcmp(t, text, size) == 0);
    }
    names_free(&n);
    CHECK(n.count == 0u && n.at == NULL && n.block == NULL);
    free(number);
    /* Each one begins like all that are longer. */
    memset(text, 'a', sizeof text);
    for (uint32_t turn = 0u; turn < 2u; turn++) {
        for (uint32_t i = 0u; i < COLUMN_TEXT; i++)
            CHECK_EQ_U64(i + 1u, names_number(&n, text, COLUMN_TEXT - i));
    }
    names_free(&n);
}

/* ---- The head of a file */

static void heads_of_points_with_values(void)
{
    unsigned char b[PTS_HEAD], was;
    for (int round = 0; round < 2000; round++) {
        struct pts_head h = {.points = below(3u) == 0u ? 0u : 1u + below(UINT64_C(1) << 40), .list = 80u + 8u * below(1000u)}, got = {0};
        if (h.points != 0u) {
            h.first = (int64_t)below(UINT64_C(315537897600)) + IMPORT_TIME_MIN;
            h.last = h.first + (int64_t)below((uint64_t)(IMPORT_TIME_MAX - h.first) + 1u);
        }
        const uint64_t size = PTS_HEAD + h.points * PTS_RECORD + h.list;
        pts_encode_head(&h, b);
        CHECK(size % 8u == 4u && pts_has_values(b, size) && pts_decode_head(b, size, &got) == 0);
        CHECK(got.points == h.points && got.first == h.first && got.last == h.last && got.list == h.list);
        CHECK(pts_decode_head(b, size + 8u, &got) != 0 && pts_decode_head(b, size - 8u, &got) != 0 && pts_decode_head(b, size + PTS_RECORD, &got) != 0);
        const size_t at = (size_t)below(PTS_HEAD);
        was = b[at];
        b[at] ^= (unsigned char)(1u << below(8u));
        CHECK(pts_decode_head(b, size, &got) != 0);
        b[at] = was;
        /* Under a right checksum: each of these alone can't be. */
        static const struct {
            unsigned at;
            uint64_t v;
            int with_points; /* 1: only for a file with points, 0: only for one without, 2: always */
        } wrong[] = {{4u, 0x01545450u, 2}, {8u, 3u, 2}, {8u, 1u, 2}, {8u, 0x01000002u, 2}, {12u, 16u, 2}, {12u, 0x01000018u, 2}, {20u, 0x01000000u, 2},
                     {24u, 1u, 0}, {32u, 1u, 0}, {40u, 1u << 25, 2}, {48u, 1u, 2}, {52u, 1u << 31, 2}};
        for (size_t k = 0u; k < sizeof wrong / sizeof *wrong; k++) {
            pts_encode_head(&h, b);
            store_le(b + wrong[k].at, wrong[k].v, 4u);
            store_le(b + 56, crc32(0u, b, 56u), 4u);
            CHECK(wrong[k].with_points != 2 && wrong[k].with_points != (h.points != 0u) ? 1 : pts_decode_head(b, size, &got) != 0);
        }
        if (h.points == 0u)
            continue;
        const struct pts_head times[3] = {{h.points, IMPORT_TIME_MIN - 1, h.last, h.list}, {h.points, h.first, IMPORT_TIME_MAX + 1, h.list}, {h.points, h.last, h.first - 1, h.list}};
        for (int k = 0; k < 3; k++) {
            pts_encode_head(&times[k], b);
            CHECK(pts_decode_head(b, size, &got) != 0);
        }
    }
    /* The most and the least that a head can say, and one step further. */
    static const struct {
        struct pts_head h;
        uint64_t size;
        int right;
    } ends[] = {
        {{0u, 0, 0, COLUMNS_LARGEST}, PTS_HEAD + (uint64_t)COLUMNS_LARGEST, 1},
        {{0u, 0, 0, COLUMNS_LARGEST + 8u}, PTS_HEAD + (uint64_t)COLUMNS_LARGEST + 8u, 0},
        {{2u, IMPORT_TIME_MIN, IMPORT_TIME_MAX, 80u}, PTS_HEAD + 80u + 2u * PTS_RECORD, 1},
        {{1u, 5, 5, 80u}, PTS_HEAD + 80u + PTS_RECORD, 1},
        {{1u, 5, 5, 72u}, PTS_HEAD + 72u + PTS_RECORD, 0}, /* with one column it is longer, and this is no multiple of 8 */
        {{1u, 5, 5, 84u}, PTS_HEAD + 84u + PTS_RECORD, 0},
        {{0u, 0, 0, 0u}, PTS_HEAD, 0},
        {{UINT64_C(768614336404564650), 5, 5, 96u}, PTS_HEAD + 80u, 0}, /* a list longer than the file: 2^64 - 16 bytes for so many points */
    };
    for (size_t k = 0u; k < sizeof ends / sizeof *ends; k++) {
        struct pts_head got;
        pts_encode_head(&ends[k].h, b);
        CHECK((pts_decode_head(b, ends[k].size, &got) == 0) == ends[k].right);
    }
}

/* What is wrong with a list of columns that is read or written. */
static void lists_that_cannot_be(void)
{
    static const unsigned char name[] = {2u, 'a', 'b'};
    static const unsigned char *names[COLUMN_NAMES];
    unsigned char room[PTS_HEAD] = {0u};
    struct columns cs = {.n = 1u, .c = {{.name = "type", .category = 1, .lowest = 1, .most = 1u, .names = 1u, .name_at = names}}}, got;
    struct pts_head h = {.points = 0u};
    size_t size = 0u;
    for (size_t i = 0u; i < COLUMN_NAMES; i++)
        names[i] = name;
    CHECK(columns_lay_out(&cs) == 1u);
    FILE *const f = tmpfile();
    CHECK(f != NULL && fwrite(room, 1u, sizeof room, f) == sizeof room && pts_finish(f, &h, &cs) == 0 && fflush(f) == 0);
    CHECK(h.list > COLUMNS_HEAD && h.list < 200u && pts_read_columns(fileno(f), &h, &got) == 0 && got.n == 1u && got.c[0].names == 1u);
    columns_free(&got);
    const struct pts_head small = {.list = COLUMNS_HEAD - 1u}, less = {.list = h.list - 8u}, more = {.list = h.list + 8u};
    errno = 0;
    CHECK(pts_read_columns(fileno(f), &small, &got) == -3 && got.n == 0u && pts_read_columns(fileno(f), &less, &got) == -3 && got.n == 0u);
    CHECK(pts_read_columns(fileno(f), &more, &got) == -1 && errno == EIO && got.n == 0u); /* the file ends before */
    fclose(f);
    CHECK(pts_read_columns(-1, &h, &got) == -1 && errno == EBADF && got.n == 0u);

    /* Names that take more than any list may. */
    unsigned char long_name[COLUMN_TEXT + 2u] = {COLUMN_TEXT % 128u + 128u, COLUMN_TEXT / 128u};
    memset(long_name + 2, 'a', COLUMN_TEXT);
    cs.n = 2u;
    cs.c[0].most = cs.c[0].names = COLUMN_NAMES;
    cs.c[1] = cs.c[0];
    for (size_t i = 0u; i < COLUMN_NAMES; i++)
        names[i] = long_name;
    CHECK(columns_lay_out(&cs) == 40u && columns_encode(&cs, &size) == NULL && size > COLUMNS_LARGEST);
    const uint64_t blocks[2] = {1u, 0u};
    struct lanes *l = NULL;
    FILE *const out = tmpfile();
    CHECK(out != NULL && pts_finish(out, &h, &cs) == -3 && lanes_begin(out, 0u, &cs, blocks, &l) == BUILD_TOO_MANY_NAMES);
    lanes_free(l);
    fclose(out);
}

/* ---- Several files' columns */

enum { FILES = 6, POOL = 90 };

/* A name as a file has it: its size, then its bytes. Some begin like others, and one has a byte above 127. */
static const unsigned char *pool_name(uint32_t i)
{
    static unsigned char bytes[POOL][16];
    char text[16];
    const int n = snprintf(text, sizeof text, "%s%s%u", i % 3u == 0u ? "x" : "", i % 7u == 0u ? "\xc3\xa9" : "", (unsigned)(i % 5u == 0u ? i / 5u : i));
    bytes[i][0] = (unsigned char)n;
    memcpy(bytes[i] + 1, text, (size_t)n);
    return bytes[i];
}

static int same_name(const unsigned char *a, const unsigned char *b)
{
    return a[0] == b[0] && memcmp(a + 1, b + 1, a[0]) == 0;
}

static void columns_are_joined(void)
{
    size_t too_many = 0u, unlike = 0u;
    for (int round = 0; round < 3000; round++) {
        static const unsigned char *names[FILES][POOL];
        struct columns its[FILES], all;
        const struct columns *each[FILES];
        struct columns_map map[FILES] = {{{0}}};
        const size_t files = 1u + (size_t)below(FILES);
        const uint32_t most = 1u + (uint32_t)below(120u);
        const unsigned char *want[POOL]; /* every name once, in the order of their bytes */
        uint32_t wanted = 0u;
        for (size_t f = 0u; f < files; f++) {
            its[f] = (struct columns){.n = 2u, .c = {{.name = "speed", .decimals = 1u, .lowest = -50, .most = 1000u}, {.name = "type", .category = 1, .lowest = 1, .most = most, .name_at = names[f]}}};
            each[f] = &its[f];
            const uint32_t n = (uint32_t)below(most < 40u ? most + 1u : 40u);
            for (uint32_t i = 0u; i < n; i++) {
                const unsigned char *const name = pool_name((uint32_t)below(POOL));
                uint32_t k = 0u;
                while (k < its[f].c[1].names && !same_name(names[f][k], name))
                    k++;
                if (k == its[f].c[1].names)
                    names[f][its[f].c[1].names++] = name;
                k = 0u;
                while (k < wanted && !same_name(want[k], name))
                    k++;
                if (k == wanted)
                    want[wanted++] = name;
            }
            CHECK(columns_lay_out(&its[f]) <= 64u);
        }
        for (uint32_t i = 1u; i < wanted; i++) { /* by their bytes, the shorter one first if it begins the other */
            for (uint32_t k = i; k > 0u; k--) {
                const unsigned char *const a = want[k - 1u], *const b = want[k];
                const int order = memcmp(a + 1, b + 1, a[0] < b[0] ? a[0] : b[0]);
                if (order < 0 || (order == 0 && a[0] < b[0]))
                    break;
                want[k - 1u] = b;
                want[k] = a;
            }
        }
        size_t wrong = 99u;
        const size_t odd = files > 1u && below(4u) == 0u ? 1u + (size_t)below(files - 1u) : 0u;
        if (odd != 0u) {
            struct column *const c = &its[odd].c[below(2u)];
            switch (below(c->category ? 3u : 5u)) {
            case 0u: c->name[0]++; break;
            case 1u: c->most++; break;
            case 2u: its[odd].n = 1u; break;
            case 3u: c->decimals++; break;
            default: c->lowest++;
            }
        }
        const int rc = columns_join(each, files, &all, map, &wrong);
        if (odd != 0u || wanted > most) {
            CHECK(rc == (odd != 0u ? -1 : -3) && wrong == (odd != 0u ? odd : 1u) && all.n == 0u);
            unlike += odd != 0u;
            too_many += odd == 0u;
            continue;
        }
        CHECK(rc == 0 && all.n == 2u && all.c[1].names == wanted && columns_alike(&all, &its[0]) && all.c[1].shift == its[0].c[1].shift);
        for (uint32_t i = 0u; i < wanted; i++)
            CHECK(same_name(all.c[1].name_at[i], want[i]));
        for (size_t f = 0u; f < files; f++) {
            const struct column *const c = its[f].c;
            for (uint32_t i = 0u; i <= c[1].names; i++) {
                const uint64_t speed = below(1001u);
                uint64_t v = speed << c[0].shift | (uint64_t)i << c[1].shift;
                CHECK(columns_translate(&its[f], &map[f], &v) == 0 && column_number(&all.c[0], v) == speed);
                const uint32_t now = column_number(&all.c[1], v);
                CHECK(i == 0u ? now == 0u : now >= 1u && now <= wanted && same_name(all.c[1].name_at[now - 1u], names[f][i - 1u]));
            }
            uint64_t beyond = (uint64_t)(c[1].names + 1u) << c[1].shift, fast = UINT64_C(1001) << c[0].shift, more = UINT64_C(1) << (c[0].shift + c[0].bits);
            CHECK((c[1].names == most && (most & (most + 1u)) == 0u) || columns_translate(&its[f], &map[f], &beyond) == -1);
            CHECK(columns_translate(&its[f], &map[f], &fast) == -1 && columns_translate(&its[f], &map[f], &more) == -1);
        }
        for (size_t f = 0u; f < files; f++)
            columns_map_free(&map[f]);
        columns_free(&all);
    }
    CHECK(too_many > 100u && unlike > 100u);
}

/* ---- Rows */

enum { ROWS = 6000, KINDS = 12 };

static const char *const KIND[KINDS] = {"Tanker", "Cargo", "He said \"hi\"", "a,b;c", "Pilot  boat", "F\xc3\xa4hre", "\"", "semi;colon", "Ship 7", "0", "x", "Cargo "};

struct made {
    uint64_t code;
    int64_t ts, speed; /* in tenths, or INT64_MIN */
    int kind;          /* or -1 */
};

/* Writes a field as a CSV has it: in quotes if it must, or now and then without need. Between tabs a quote is a character like others. */
static size_t put_field(char *out, const char *s, char delim)
{
    size_t n = 0u;
    if (delim == '\t' || (strchr(s, delim) == NULL && strchr(s, '"') == NULL && below(4u) != 0u))
        return strlen(strcpy(out, s));
    out[n++] = '"';
    for (; *s != '\0'; s++) {
        if (*s == '"')
            out[n++] = '"';
        out[n++] = *s;
    }
    out[n++] = '"';
    out[n] = '\0';
    return n;
}

static void rows_with_values(void)
{
    static struct made made[ROWS];
    for (int round = 0; round < 12; round++) {
        const char delim = round % 3 == 0 ? '\t' : round % 3 == 1 ? ';' : ',';
        const uint32_t names = round == 5 ? 4u : 255u; /* fewer than there are */
        const int rows = round == 7 ? 0 : ROWS;
        unsigned col[5] = {1u, 2u, 3u, 4u, 5u}; /* where the longitude, the latitude, the time, the speed and the kind are; 6: something else */
        for (unsigned i = 5u; i-- > 1u;) {
            const unsigned k = (unsigned)below(i + 1u), t = col[i];
            col[i] = col[k];
            col[k] = t;
        }
        struct import_values v = {.columns = {.n = 2u, .c = {{.name = "speed", .decimals = 1u, .lowest = -20, .most = 1043u}, {.name = "kind", .category = 1, .lowest = 1, .most = names}}},
                                  .col = {col[3], col[4]}};
        CHECK(columns_lay_out(&v.columns) == 11u + (names == 4u ? 3u : 8u));
        const struct import_options options = {.lon_col = col[0], .lat_col = col[1], .delim = delim, .time_col = col[2]};
        struct import_value_counts want[2] = {{0u, 0u, 0u, 0u}, {0u, 0u, 0u, 0u}};
        struct import_counts counts = {0};
        struct import_diag diag = {0};
        FILE *const in = tmpfile(), *const out = tmpfile();
        size_t n = 0u;
        int64_t first = INT64_MAX, last = INT64_MIN;
        CHECK(in != NULL && out != NULL);
        for (int i = 0; i < rows; i++) {
            char field[7][64], line[600];
            struct made m = {.ts = 1700000000 + (int64_t)below(500000u), .speed = INT64_MIN, .kind = -1};
            const double lon = (double)((int64_t)below(3600000u) - 1800000) / 10000.0, lat = (double)((int64_t)below(1700000u) - 850000) / 10000.0;
            const unsigned what = (unsigned)below(20u);
            snprintf(field[col[0]], 64u, "%.4f", lon);
            snprintf(field[col[1]], 64u, "%.4f", lat);
            snprintf(field[col[2]], 64u, "%" PRId64, m.ts);
            const int bad = below(50u) == 0u; /* a row that can't be a point: its values don't count */
            if (bad)
                snprintf(field[col[2]], 64u, "yesterday");
            const int64_t speed = (int64_t)below(1043u) - 20, size = speed < 0 ? -speed : speed;
            const char *const sign = speed < 0 ? "-" : "";
            if (what == 0u) {
                snprintf(field[col[3]], 64u, "%s", "");
                want[0].none += !bad;
            } else if (what == 1u) {
                snprintf(field[col[3]], 64u, "%s", below(2u) != 0u ? "fast" : "1.2.3");
                want[0].unreadable += !bad;
            } else if (what == 2u) {
                snprintf(field[col[3]], 64u, "%s", below(2u) != 0u ? "102.3" : "-2.1");
                want[0].outside += !bad;
            } else {
                m.speed = speed;
                snprintf(field[col[3]], 64u, "%s%" PRId64 ".%" PRId64 "%s", sign, size / 10, size % 10, what == 3u ? "2" : what == 4u ? "00" : "");
                want[0].rounded += !bad && what == 3u;
            }
            const unsigned kind = (unsigned)below(KINDS + 2u);
            if (kind < KINDS) {
                m.kind = (int)kind;
                (void)put_field(field[col[4]], KIND[kind], delim);
            } else if (kind == KINDS) {
                snprintf(field[col[4]], 64u, "%s", delim != '\t' && below(2u) != 0u ? "\"\"" : "");
                want[1].none += !bad;
            } else {
                snprintf(field[col[4]], 64u, "%s", below(2u) != 0u ? "\xff\xfe" : "a\x01z");
                want[1].unreadable += !bad;
            }
            snprintf(field[6], 64u, "%s", below(2u) != 0u ? "\"a \"\"b\"\"\"" : "rest");
            size_t at = 0u;
            for (unsigned k = 1u; k <= 6u; k++)
                at += (size_t)snprintf(line + at, sizeof line - at, "%s%c", field[k], k < 6u ? delim : '\n');
            CHECK(fwrite(line, 1u, at, in) == at);
            if (bad)
                continue;
            CHECK(import_point(lon, lat, &m.code) == IMPORT_POINT || (lon == 0.0 && lat == 0.0));
            first = m.ts < first ? m.ts : first;
            last = m.ts > last ? m.ts : last;
            made[n++] = m;
        }
        rewind(in);
        const int rc = import_stream_values(in, out, &options, &v, &counts, &diag);
        if (names == 4u) {
            CHECK(rc == -1 && v.full == &v.columns.c[1]);
        } else {
            CHECK(rc == 0 && v.full == NULL && counts.imported == n && counts.skipped_malformed == (uint64_t)rows - n);
            for (int k = 0; k < 2; k++) {
                if (memcmp(&v.counts[k], &want[k], sizeof want[k]) != 0)
                    fprintf(stderr, "column %d: none %" PRIu64 " (%" PRIu64 "), outside %" PRIu64 " (%" PRIu64 "), unreadable %" PRIu64 " (%" PRIu64 "), rounded %" PRIu64 " (%" PRIu64 ")\n", k,
                            v.counts[k].none, want[k].none, v.counts[k].outside, want[k].outside, v.counts[k].unreadable, want[k].unreadable, v.counts[k].rounded, want[k].rounded);
                CHECK(memcmp(&v.counts[k], &want[k], sizeof want[k]) == 0);
            }
            CHECK(n == 0u ? v.first == 0 && v.last == 0 : v.first == first && v.last == last);
            import_values_end(&v);
            const struct column *const speed = &v.columns.c[0], *const kind = &v.columns.c[1];
            CHECK(kind->names <= KINDS && (n == 0u || kind->names == KINDS));
            CHECK(fflush(out) == 0 && fseek(out, 0, SEEK_END) == 0 && (size_t)ftell(out) == 24u * n);
            rewind(out);
            for (size_t i = 0u; i < n; i++) {
                unsigned char rec[24];
                CHECK(fread(rec, 1u, sizeof rec, out) == sizeof rec);
                const uint64_t values = load_le(rec + 16, 8u);
                const uint32_t s = column_number(speed, values), k = column_number(kind, values);
                CHECK(load_le(rec, 8u) == made[i].code && (int64_t)load_le(rec + 8, 8u) == made[i].ts);
                CHECK(made[i].speed == INT64_MIN ? s == 0u : s == (uint32_t)(made[i].speed + 21));
                CHECK((k == 0u) == (made[i].kind < 0) && k <= kind->names && values >> 19 == 0u);
                size_t size = 0u;
                const char *const text = k != 0u ? column_text(kind, k, &size) : NULL;
                CHECK(k == 0u || (size == strlen(KIND[made[i].kind]) && memcmp(text, KIND[made[i].kind], size) == 0));
            }
        }
        import_values_free(&v);
        fclose(in);
        fclose(out);
    }
}

/* ---- Raw records */

/* The double of a decimal with up to 15 digits gives the number that its text gives, halves included, and is taken for exact or rounded like it. */
static void doubles_give_what_their_text_gives(void)
{
    uint64_t seen[COLUMN_UNREADABLE + 1u] = {0u}, halves = 0u;
    for (int round = 0; round < 300000; round++) {
        struct column c = {.name = "speed", .decimals = (uint32_t)below(COLUMN_DECIMALS + 1u), .most = 1u + (uint32_t)(below(UINT64_C(1) << (1u + below(32u))))};
        const unsigned size = (unsigned)below(52u); /* of the numbers */
        const int64_t middle = (int64_t)below(UINT64_C(1) << size) * (below(2u) != 0u ? -1 : 1);
        c.lowest = middle - (int64_t)below(c.most);
        if (c.lowest < -COLUMN_UNITS_OF_DOUBLES || c.lowest + (int64_t)(c.most - 1u) > COLUMN_UNITS_OF_DOUBLES)
            continue;
        const int64_t away = (int64_t)below(3u) - 1, units = below(8u) != 0u ? c.lowest + (int64_t)below(c.most) : away < 0 ? c.lowest - (int64_t)below(3u) : c.lowest + (int64_t)(c.most - 1u) + (int64_t)below(3u);
        if (units < -COLUMN_UNITS_OF_DOUBLES || units > COLUMN_UNITS_OF_DOUBLES)
            continue;
        char text[DECIMAL_TEXT + 8u];
        size_t n = decimal_text(units, c.decimals, text);
        if (size < 40u && below(3u) == 0u) { /* more decimals than the column has */
            if (c.decimals == 0u)
                text[n++] = '.';
            const unsigned more = below(3u) == 0u ? 500u : (unsigned)below(1000u);
            halves += more == 500u;
            snprintf(text + n, 8u, "%03u", more);
            n += 3u;
        }
        enum column_fit by_text = COLUMN_NONE, by_double = COLUMN_NONE;
        const uint32_t want = column_from_text(&c, text, n, &by_text), got = column_from_double(&c, strtod(text, NULL), &by_double);
        if (want != got || by_text != by_double)
            fprintf(stderr, "%s with %u decimals: %u (%d) and %u (%d)\n", text, (unsigned)c.decimals, (unsigned)want, (int)by_text, (unsigned)got, (int)by_double);
        CHECK(want == got && by_text == by_double);
        seen[by_double]++;
    }
    CHECK(seen[COLUMN_EXACT] > 50000u && seen[COLUMN_ROUNDED] > 10000u && seen[COLUMN_OUTSIDE] > 5000u && halves > 5000u);
    /* 1.005 and 0.15 lie between two doubles. The nearer one is below them, and so may be its product with 100 or 10; only the next one is less than a half. */
    static const struct {
        uint32_t decimals;
        double x;
        int64_t units;
    } half[] = {{2u, 1.005, 101}, {2u, -1.005, -101}, {1u, 0.15, 2}, {1u, 0.25, 3}, {1u, 0.35, 4}, {1u, -0.35, -4}, {3u, 2.0005, 2001}, {2u, 1.115, 112}, {0u, 0.5, 1}, {0u, 2.5, 3}};
    for (size_t i = 0u; i < sizeof half / sizeof *half; i++) {
        const struct column c = {.name = "x", .decimals = half[i].decimals, .lowest = -3000, .most = 6001u};
        const int64_t less = half[i].units + (half[i].x < 0.0 ? 1 : -1);
        enum column_fit how = COLUMN_NONE;
        CHECK_EQ_U64((uint64_t)(half[i].units + 3001), column_from_double(&c, half[i].x, &how));
        CHECK_EQ_U64((uint64_t)(half[i].units + 3001), column_from_double(&c, nextafter(half[i].x, half[i].x * 2.0), &how));
        CHECK_EQ_U64((uint64_t)(less + 3001), column_from_double(&c, nextafter(half[i].x, 0.0), &how));
    }
    /* What no text says, and the halves that a double has exactly. */
    static const struct {
        int category;
        double x;
        uint32_t number;
        enum column_fit how;
    } one[] = {
        {0, (double)NAN, 0u, COLUMN_NONE}, {0, (double)INFINITY, 0u, COLUMN_UNREADABLE}, {0, -(double)INFINITY, 0u, COLUMN_UNREADABLE}, {0, 1e300, 0u, COLUMN_OUTSIDE},
        {0, -1e300, 0u, COLUMN_OUTSIDE}, {0, -0.0, 6u, COLUMN_EXACT}, {0, 2.5, 9u, COLUMN_ROUNDED}, {0, -2.5, 3u, COLUMN_ROUNDED}, {0, 1.5, 8u, COLUMN_ROUNDED}, {0, -5.0, 1u, COLUMN_EXACT},
        {0, -5.5, 0u, COLUMN_OUTSIDE}, {0, -5.25, 1u, COLUMN_ROUNDED}, {0, 4.0, 10u, COLUMN_EXACT}, {0, 4.5, 0u, COLUMN_OUTSIDE}, {0, 1e-300, 6u, COLUMN_ROUNDED},
        {1, (double)NAN, 0u, COLUMN_NONE}, {1, 0.0, 0u, COLUMN_NONE}, {1, -0.0, 0u, COLUMN_NONE}, {1, 1.0, 1u, COLUMN_EXACT}, {1, 10.0, 10u, COLUMN_EXACT}, {1, 11.0, 0u, COLUMN_UNREADABLE},
        {1, 0.25, 0u, COLUMN_UNREADABLE}, {1, 1.5, 0u, COLUMN_UNREADABLE}, {1, -1.0, 0u, COLUMN_UNREADABLE}, {1, (double)INFINITY, 0u, COLUMN_UNREADABLE}, {1, 1e300, 0u, COLUMN_UNREADABLE},
    };
    for (size_t i = 0u; i < sizeof one / sizeof *one; i++) {
        const struct column c = {.name = "x", .category = one[i].category, .lowest = one[i].category ? 1 : -5, .most = 10u};
        enum column_fit how = COLUMN_NONE;
        const uint32_t got = column_from_double(&c, one[i].x, &how);
        if (got != one[i].number || how != one[i].how)
            fprintf(stderr, "%d: %g gives %u (%d)\n", one[i].category, one[i].x, (unsigned)got, (int)how);
        CHECK(got == one[i].number && how == one[i].how);
    }
}

static void put_double(unsigned char *p, double x)
{
    uint64_t bits = 0u;
    memcpy(&bits, &x, sizeof bits);
    store_le(p, bits, 8u);
}

static void raw_records_with_values(void)
{
    static struct made made[ROWS];
    static int ports[ROWS];
    for (int round = 0; round < 8; round++) {
        enum { FIELDS = 9 };
        const unsigned size = 8u * (6u + (unsigned)below(FIELDS - 5u)); /* with fields that nobody asks for */
        unsigned col[3];
        for (unsigned i = 0u; i < 3u; i++) { /* three different ones behind the time */
            do
                col[i] = 4u + (unsigned)below(size / 8u - 3u);
            while ((i > 0u && col[i] == col[0]) || (i > 1u && col[i] == col[1]));
        }
        struct import_values v = {.columns = {.n = 3u, .c = {{.name = "port", .category = 1, .lowest = 1, .most = 300u}, {.name = "speed", .decimals = 1u, .lowest = -20, .most = 1043u}, {.name = "kind", .category = 1, .lowest = 1, .most = KINDS}}},
                                  .col = {col[0], col[1], col[2]}};
        CHECK(columns_lay_out(&v.columns) == 9u + 11u + 4u);
        const struct import_options options = {.delim = ',', .raw_bytes = size};
        struct import_value_counts want[3] = {{0u, 0u, 0u, 0u}, {0u, 0u, 0u, 0u}, {0u, 0u, 0u, 0u}};
        struct import_counts counts = {0};
        struct import_diag diag = {0};
        FILE *const in = tmpfile(), *const out = tmpfile(), *const list = tmpfile();
        const int rows = round == 3 ? 0 : ROWS;
        int highest = -1;
        size_t n = 0u;
        int64_t first = INT64_MAX, last = INT64_MIN;
        CHECK(in != NULL && out != NULL && list != NULL);
        for (int i = 0; i < rows; i++) {
            unsigned char rec[8u * FIELDS];
            struct made m = {.ts = 1700000000 + (int64_t)below(500000u), .speed = INT64_MIN, .kind = -1};
            const double lon = (double)((int64_t)below(3600000u) - 1800000) / 10000.0, lat = (double)((int64_t)below(1700000u) - 850000) / 10000.0;
            const int bad = below(50u) == 0u;
            const unsigned what = (unsigned)below(20u);
            int port = (int)below(251u) - 1;
            for (unsigned k = 0u; k < FIELDS; k++)
                put_double(rec + 8u * k, below(2u) != 0u ? (double)NAN : 1e9);
            put_double(rec, bad && i % 2 == 0 ? (double)NAN : lon);
            put_double(rec + 8, lat);
            store_le(rec + 16, bad && i % 2 != 0 ? (uint64_t)INT64_MIN : (uint64_t)m.ts, 8u);
            const int64_t speed = (int64_t)below(1043u) - 20;
            double x = (double)speed / 10.0;
            if (what == 0u) {
                x = (double)NAN;
                want[1].none += !bad;
            } else if (what == 1u) {
                x = (double)INFINITY;
                want[1].unreadable += !bad;
            } else if (what == 2u) {
                x = below(2u) != 0u ? 102.3 : -2.1;
                want[1].outside += !bad;
            } else {
                m.speed = speed;
                x += what == 3u ? (speed < 0 ? -0.03 : 0.03) : 0.0;
                want[1].rounded += !bad && what == 3u;
            }
            put_double(rec + 8u * (col[1] - 1u), x);
            m.kind = (int)below(KINDS + 2u) - 2;
            put_double(rec + 8u * (col[2] - 1u), m.kind == -2 ? 2.5 : (double)(m.kind + 1));
            want[2].unreadable += !bad && m.kind == -2;
            want[2].none += !bad && m.kind == -1;
            put_double(rec + 8u * (col[0] - 1u), port < 0 ? (double)NAN : (double)(port + 1));
            want[0].none += !bad && port < 0;
            CHECK(fwrite(rec, 1u, size, in) == size);
            if (bad)
                continue;
            CHECK(import_point(lon, lat, &m.code) == IMPORT_POINT || (lon == 0.0 && lat == 0.0));
            first = m.ts < first ? m.ts : first;
            last = m.ts > last ? m.ts : last;
            highest = port > highest ? port : highest;
            ports[n] = port;
            made[n++] = m;
        }
        rewind(in);
        CHECK(import_stream_values(in, out, &options, &v, &counts, &diag) == 0 && counts.imported == n && counts.skipped_malformed == (uint64_t)rows - n);
        CHECK(memcmp(v.counts, want, sizeof want) == 0 && v.highest[0] == (uint32_t)(highest + 1) && v.highest[1] <= v.columns.c[1].most);
        CHECK(n == 0u ? v.first == 0 && v.last == 0 : v.first == first && v.last == last);
        /* The names come afterwards, in the order of the columns; some of them no point has. */
        const int listed = highest + 1 + (int)below(3u);
        for (int i = 0; i < listed; i++)
            fprintf(list, "Port %d%s", i, i % 2 != 0 ? "\n" : "\r\n");
        fprintf(list, "\n");
        for (int i = 0; i < KINDS; i++)
            fprintf(list, "%s\n", KIND[i]);
        rewind(list);
        char why[200];
        CHECK(import_read_names(list, &v, why, sizeof why) == 0 && why[0] == '\0');
        import_values_end(&v);
        CHECK(v.columns.c[0].names == (uint32_t)listed && v.columns.c[1].names == 0u && v.columns.c[2].names == KINDS);
        CHECK(fflush(out) == 0 && fseek(out, 0, SEEK_END) == 0 && (size_t)ftell(out) == 24u * n);
        rewind(out);
        for (size_t i = 0u; i < n; i++) {
            unsigned char rec[24];
            char port[24];
            CHECK(fread(rec, 1u, sizeof rec, out) == sizeof rec);
            const uint64_t values = load_le(rec + 16, 8u);
            const uint32_t p = column_number(&v.columns.c[0], values), s = column_number(&v.columns.c[1], values), k = column_number(&v.columns.c[2], values);
            size_t length = 0u;
            CHECK(load_le(rec, 8u) == made[i].code && (int64_t)load_le(rec + 8, 8u) == made[i].ts && values >> 24 == 0u);
            CHECK(made[i].speed == INT64_MIN ? s == 0u : s == (uint32_t)(made[i].speed + 21));
            CHECK(k == (made[i].kind < 0 ? 0u : (uint32_t)made[i].kind + 1u) && p == (uint32_t)(ports[i] + 1));
            snprintf(port, sizeof port, "Port %d", ports[i]);
            const char *const text = p != 0u ? column_text(&v.columns.c[0], p, &length) : port;
            CHECK(p == 0u || (length == strlen(port) && memcmp(text, port, length) == 0));
        }
        import_values_free(&v);
        fclose(in);
        fclose(out);
        fclose(list);
    }
}

/* Lists of names, for a category with up to 4 of them, a column of numbers, and another category. */
static void names_of_raw_records(void)
{
    static char long_name[COLUMN_TEXT + 3u], long_lines[COLUMN_TEXT + 10u], longer[COLUMN_TEXT + 10u];
    memset(long_name, 'n', COLUMN_TEXT);
    snprintf(long_lines, sizeof long_lines, "%s\r\n\r\nc\r\n", long_name);
    snprintf(longer, sizeof longer, "a\r\n%sn\r\n", long_name);
    static const struct {
        const char *text;
        uint32_t highest[2], names[2];
        const char *why; /* a part of the message */
    } list[] = {
        {"a\nb\n\nc\n", {2u, 1u}, {2u, 1u}, NULL},       {"a\r\nb\r\n\r\nc", {2u, 1u}, {2u, 1u}, NULL}, {"a\nb\n\nc\n\n", {0u, 0u}, {2u, 1u}, NULL}, {"", {0u, 0u}, {0u, 0u}, NULL},
        {"\n\n", {0u, 0u}, {0u, 0u}, NULL},               {"\nc\n", {0u, 1u}, {0u, 1u}, NULL},             {"a\nb\nc\nd\n\na\n", {4u, 1u}, {4u, 1u}, NULL}, {"\n\n\n\n", {0u, 0u}, {0u, 0u}, NULL},
        {long_name, {1u, 0u}, {1u, 0u}, NULL},            {long_lines, {1u, 1u}, {1u, 1u}, NULL},           {longer, {0u, 0u}, {0u, 0u}, "line 2: want a name of 1 to 200 bytes"},
        {"a\nb\n\nc\n", {3u, 1u}, {0u, 0u}, "column port has 2 names, and a record the number 3"},
        {"a\nb\n\nc\n", {2u, 2u}, {0u, 0u}, "column kind has 1 names, and a record the number 2"},
        {"a\nb\n", {2u, 1u}, {0u, 0u}, "column kind has 0 names, and a record the number 1"},
        {"a\nb\n\nc\n\nd\n", {2u, 1u}, {0u, 0u}, "line 6: there is no --category for this name"},
        {"a\nb\na\n", {2u, 1u}, {0u, 0u}, "line 3: column port has this name already"},
        {"a\n\nb\nb\n", {1u, 1u}, {0u, 0u}, "line 4: column kind has this name already"},
        {"a\nb\nc\nd\ne\n", {1u, 1u}, {0u, 0u}, "line 5: column port has more than 4 names"},
        {"a\n\x01\n", {1u, 1u}, {0u, 0u}, "line 2: want a name of 1 to 200 bytes"},
        {"\xff\n", {1u, 1u}, {0u, 0u}, "line 1: want a name of 1 to 200 bytes"},
        {"a\n\n  \r\r\n", {1u, 1u}, {0u, 0u}, "line 3: want a name of 1 to 200 bytes"},
    };
    for (size_t i = 0u; i <= sizeof list / sizeof *list + 1u; i++) {
        const size_t extra = i - sizeof list / sizeof *list; /* 0: a name of a byte too many; 1: a file that can't be read */
        const int listed = i < sizeof list / sizeof *list;
        struct import_values v = {.columns = {.n = 3u, .c = {{.name = "port", .category = 1, .lowest = 1, .most = 4u}, {.name = "speed", .lowest = 1, .most = 9u}, {.name = "kind", .category = 1, .lowest = 1, .most = 4u}}}};
        char why[200] = "?";
        v.highest[0] = listed ? list[i].highest[0] : 0u;
        v.highest[1] = 9u; /* no name's */
        v.highest[2] = listed ? list[i].highest[1] : 0u;
        FILE *const f = !listed && extra == 1u ? fopen("tests", "rb") : tmpfile();
        CHECK(f != NULL);
        if (listed || extra == 0u) {
            CHECK(fprintf(f, "%s%s", listed ? list[i].text : long_name, listed ? "" : "n\n") >= 0);
            rewind(f);
        }
        const int rc = import_read_names(f, &v, why, sizeof why);
        const char *const want = listed ? list[i].why : extra == 0u ? "line 1: want a name of 1 to 200 bytes" : strerror(EISDIR);
        if (want == NULL ? rc != 0 || why[0] != '\0' : rc != -1 || strstr(why, want) == NULL)
            fprintf(stderr, "list %zu: %d %s\n", i, rc, why);
        CHECK(want == NULL ? rc == 0 && why[0] == '\0' : rc == -1 && strstr(why, want) != NULL);
        CHECK(want != NULL || (v.names[0].count == list[i].names[0] && v.names[1].count == 0u && v.names[2].count == list[i].names[1]));
        import_values_free(&v);
        fclose(f);
    }
}

const struct check_case import_values_cases[] = {
    {"names_get_their_numbers", "two names with one number, or one name with two, once the table has grown", names_get_their_numbers},
    {"heads_of_points_with_values", "a .pts taken for whole though it was cut off, or whose times can't be", heads_of_points_with_values},
    {"lists_that_cannot_be", "a list of columns that isn't whole, or too large for any reader, and nobody says so", lists_that_cannot_be},
    {"columns_are_joined", "a point that gets another name because its file had the names in another order", columns_are_joined},
    {"rows_with_values", "the value of another column or row, a quoted name that is cut, or a value that was lost without being counted", rows_with_values},
    {"doubles_give_what_their_text_gives", "12.3 from an array that isn't the 12.3 of a text, or a number outside of its column that goes round to one inside", doubles_give_what_their_text_gives},
    {"raw_records_with_values", "a raw record's value from the wrong field, or of a record that is no point", raw_records_with_values},
    {"names_of_raw_records", "a list of names that is short, long or broken, and points that get wrong names from it", names_of_raw_records},
};
const size_t import_values_cases_count = sizeof import_values_cases / sizeof *import_values_cases;
