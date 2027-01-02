/* Unit and random tests of the points' values and tracks (src/columns.c, src/lanes.c, src/values.c, src/tracks.c; docs/FORMAT.md §4.10, §4.11): numbers, names, conditions and
 * blocks against a few lines of plain arithmetic, and questions to whole files, by place, by time and name by name, against plain loops over the points. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE /* mkdtemp */
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include "suites.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>

#include "../../include/gpstiles.h"
#include "answer.h"
#include "area.h"
#include "arrow_abi.h"
#include "build.h"
#include "cache.h"
#include "columns.h"
#include "geo.h"
#include "gpt2.h"
#include "lanes.h"
#include "manifest.h"
#include "mapstats.h"
#include "measure.h"
#include "pts.h"
#include "route.h"
#include "tilefile.h"
#include "tracks.h"
#include "unit_files.h"
#include "values.h"
#include "verify.h"
#include "wm.h"

__extension__ typedef unsigned __int128 wide;
__extension__ typedef __int128 whole;

static uint64_t below(uint64_t n)
{
    return check_rand() % n;
}

/* As snprintf(), for a text that has to fit. */
__attribute__((format(printf, 3, 4))) static size_t print(char *out, size_t room, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    const int n = vsnprintf(out, room, format, args);
    va_end(args);
    if (n < 0 || (size_t)n >= room)
        abort();
    return (size_t)n;
}

/* ---- Numbers as text */

static uint64_t ten_to(unsigned n)
{
    uint64_t v = 1u;
    while (n-- > 0u)
        v *= 10u;
    return v;
}

static void decimals_as_text(void)
{
    static const struct {
        const char *text;
        uint32_t decimals;
        int cut;
        int64_t units;
    } known[] = {
        {"0", 0u, 0, 0},       {"-0", 1u, 0, 0},         {"14.7", 1u, 0, 147},      {"+14.70", 1u, 0, 147},   {"14.74", 1u, 1, 147},
        {"14.75", 1u, 2, 147}, {"-14.76", 1u, 3, -147},  {"14.7500001", 1u, 3, 147}, {".5", 0u, 2, 0},        {"5.", 0u, 0, 5},
        {"1e3", 2u, 0, 100000}, {"12345e-3", 1u, 1, 123}, {"1E+2", 0u, 0, 100},     {"0e999999999", 9u, 0, 0}, {"1e999999999", 0u, -2, 0},
        {"1e-999999999", 9u, 1, 0}, {"", 0u, -1, 0},      {".", 0u, -1, 0},         {"-", 0u, -1, 0},         {"1.2.3", 0u, -1, 0},
        {"1e", 0u, -1, 0},     {"1e+", 0u, -1, 0},       {" 1", 0u, -1, 0},         {"1 ", 0u, -1, 0},        {"0x10", 0u, -1, 0},
        {"nan", 0u, -1, 0},    {"inf", 0u, -1, 0},       {"4611686018427387903", 0u, 0, INT64_C(4611686018427387903)},
        {"4611686018427387904", 0u, -2, 0},              {"-4611686018427387904", 0u, -2, 0},
    };
    for (size_t i = 0u; i < sizeof known / sizeof *known; i++) {
        int64_t units = 0;
        const int cut = decimal_units(known[i].text, strlen(known[i].text), known[i].decimals, &units);
        if (cut != known[i].cut || (cut >= 0 && units != known[i].units))
            fprintf(stderr, "'%s' with %u decimals: %d, %" PRId64 "\n", known[i].text, (unsigned)known[i].decimals, cut, units);
        CHECK(cut == known[i].cut && (cut < 0 || units == known[i].units));
    }
    for (int round = 0; round < 200000; round++) { /* M x 10^E, with the point anywhere in it */
        const uint64_t m = check_rand() % ten_to((unsigned)below(13u) + 1u);
        const int e = (int)below(25u) - 14;
        const uint32_t decimals = (uint32_t)below(COLUMN_DECIMALS + 1u);
        const int minus = (int)below(2u), after = (int)below(14u), up = e + (int)decimals;
        char digits[40], text[80];
        const int n = snprintf(digits, sizeof digits, "%0*" PRIu64, after + 1, m);
        snprintf(text, sizeof text, "%s%.*s.%se%d", minus ? "-" : "", n - after, digits, digits + n - after, e + after);
        wide v = m, rest = 0u, unit = 1u;
        for (int i = 0; i < up; i++)
            v *= 10u;
        for (int i = up; i < 0; i++)
            unit *= 10u;
        rest = v % unit;
        v /= unit;
        const int want = v >> 62 != 0u ? -2 : rest == 0u ? 0 : 2u * rest < unit ? 1 : 2u * rest == unit ? 2 : 3;
        int64_t units = 0;
        const int cut = decimal_units(text, strlen(text), decimals, &units);
        if (cut != want || (want >= 0 && units != (minus ? -(int64_t)v : (int64_t)v)))
            fprintf(stderr, "'%s' with %u decimals: %d, %" PRId64 "\n", text, (unsigned)decimals, cut, units);
        CHECK(cut == want && (want < 0 || units == (minus ? -(int64_t)v : (int64_t)v)));
    }
    char out[AVERAGE_TEXT];
    CHECK(decimal_text(-5, 2u, out) == 5u && strcmp(out, "-0.05") == 0);
    CHECK(decimal_text(0, 0u, out) == 1u && strcmp(out, "0") == 0);
    CHECK(decimal_text(INT64_MIN, 9u, out) == 21u && strcmp(out, "-9223372036.854775808") == 0);
    CHECK(average_text(-1, 3u, 1u, out) == 10u && strcmp(out, "-0.0333333") == 0);
    CHECK(average_text(2, 3u, 0u, out) == 8u && strcmp(out, "0.666667") == 0);
    CHECK(average_text(-1, 10000000u, 0u, out) == 8u && strcmp(out, "0.000000") == 0);
    for (int round = 0; round < 100000; round++) {
        const uint32_t decimals = (uint32_t)below(COLUMN_DECIMALS + 1u);
        const int64_t units = (int64_t)(check_rand() >> below(63u)) * (below(2u) != 0u ? 1 : -1);
        const uint64_t n = 1u + (check_rand() >> (24u + below(40u))), all = units < 0 ? -(uint64_t)units : (uint64_t)units;
        const uint64_t unit = ten_to(decimals);
        char want[80];
        const char *const sign = units < 0 ? "-" : "";
        if (decimals == 0u)
            snprintf(want, sizeof want, "%s%" PRIu64, sign, all);
        else
            snprintf(want, sizeof want, "%s%" PRIu64 ".%0*" PRIu64, sign, all / unit, (int)decimals, all % unit);
        CHECK(decimal_text(units, decimals, out) == strlen(want) && strcmp(out, want) == 0);
        int64_t back = 0;
        CHECK(all >> 62 != 0u || (decimal_units(out, strlen(out), decimals, &back) == 0 && back == units));
        const wide millionths = ((wide)all * 2000000u + n) / (2u * (wide)n); /* half goes away from zero */
        const uint64_t high = (uint64_t)(millionths / 1000000u), low = (uint64_t)(millionths % 1000000u);
        if (decimals == 0u)
            snprintf(want, sizeof want, "%s%" PRIu64 ".%06" PRIu64, millionths != 0u ? sign : "", high, low);
        else
            snprintf(want, sizeof want, "%s%" PRIu64 ".%0*" PRIu64 "%06" PRIu64, millionths != 0u ? sign : "", high / unit, (int)decimals, high % unit, low);
        CHECK(average_text(units, n, decimals, out) == strlen(want) && strcmp(out, want) == 0);
    }
}

/* ---- Columns */

static void columns_from_options(void)
{
    static const struct {
        int category;
        const char *text, *source; /* NULL: it is refused, */
        const char *why;           /* with these words */
        int64_t lowest;
        uint32_t most, decimals;
    } options[] = {
        {0, "speed=SOG:1:0..102.2", "SOG", "", 0, 1023u, 1u},
        {0, "far=x", "x", "", -INT64_C(2147483647), UINT32_MAX, 0u},
        {0, "cold=T:2:-40.5..-3", "T", "", -4050, 3751u, 2u},
        {0, "all=v:0:-4294967294..0", "v", "", -INT64_C(4294967294), UINT32_MAX, 0u},
        {0, "one=v:9:1..1", "v", "", 1000000000, 1u, 9u},
        {1, "type=Vessel Type", "Vessel Type", "", 1, 255u, 0u},
        {1, "flag=c:65535", "c", "", 1, 65535u, 0u},
        {1, "ship=c:1048575", "c", "", 1, 1048575u, 0u},
        {0, "speed", NULL, "want NAME=COLUMN, and", 0, 0u, 0u},
        {0, "=x", NULL, "want NAME=COLUMN, and", 0, 0u, 0u},
        {0, "Speed=x", NULL, "want NAME=COLUMN, and", 0, 0u, 0u},
        {0, "2nd=x", NULL, "want NAME=COLUMN, and", 0, 0u, 0u},
        {0, "a_name_that_has_33_letters_in_it_=x", NULL, "want NAME=COLUMN, and", 0, 0u, 0u},
        {0, "lon=x", NULL, "is none of lon lat time", 0, 0u, 0u},
        {1, "lat=x", NULL, "is none of lon lat time", 0, 0u, 0u},
        {0, "time=x", NULL, "is none of lon lat time", 0, 0u, 0u},
        {0, "time_utc=x", NULL, "is none of lon lat time", 0, 0u, 0u},
        {0, "x=x", NULL, "is none of lon lat time", 0, 0u, 0u},
        {1, "y=x", NULL, "is none of lon lat time", 0, 0u, 0u},
        {0, "row=x", NULL, "is none of lon lat time", 0, 0u, 0u},
        {0, "geometry=x", NULL, "is none of lon lat time", 0, 0u, 0u},
        {0, "times=x:0:0..9", "x", "", 0, 10u, 0u},
        {0, "tim=x:0:0..9", "x", "", 0, 10u, 0u},
        {1, "xy=x", "x", "", 1, 255u, 0u},
        {0, "v=", NULL, "which column", 0, 0u, 0u},
        {0, "v=:1", NULL, "which column", 0, 0u, 0u},
        {0, "v=x:10", NULL, "0 to 9 decimals", 0, 0u, 0u},
        {0, "v=x:", NULL, "0 to 9 decimals", 0, 0u, 0u},
        {0, "v=x:1:5", NULL, "LOW..HIGH", 0, 0u, 0u},
        {0, "v=x:1:5..4", NULL, "LOW..HIGH", 0, 0u, 0u},
        {0, "v=x:1:0..0.25", NULL, "LOW..HIGH", 0, 0u, 0u},
        {0, "v=x:1:0...5", NULL, "LOW..HIGH", 0, 0u, 0u},
        {0, "v=x:1:0..", NULL, "LOW..HIGH", 0, 0u, 0u},
        {0, "v=x:1:0..0.5", "x", "", 0, 6u, 1u},
        {0, "v=x:0:0..4294967295", NULL, "LOW..HIGH", 0, 0u, 0u},
        {1, "v=x:0", NULL, "1 to 1048575", 0, 0u, 0u},
        {1, "v=x:1048576", NULL, "1 to 1048575", 0, 0u, 0u},
    };
    char why[256];
    const char *source = NULL;
    size_t size = 0u;
    for (size_t i = 0u; i < sizeof options / sizeof *options; i++) {
        struct columns cs = {0};
        why[0] = '\0';
        const int rc = column_read_option(&cs, options[i].category, options[i].text, &source, &size, why, sizeof why);
        if ((rc == 0) != (options[i].source != NULL) || strstr(why, options[i].why) == NULL)
            fprintf(stderr, "%s: %d %s\n", options[i].text, rc, why);
        CHECK((rc == 0) == (options[i].source != NULL) && strstr(why, options[i].why) != NULL);
        const struct column *const c = &cs.c[0];
        CHECK(rc != 0 || (cs.n == 1u && size == strlen(options[i].source) && memcmp(source, options[i].source, size) == 0 && c->category == options[i].category &&
                          c->lowest == options[i].lowest && c->most == options[i].most && c->decimals == options[i].decimals &&
                          strncmp(c->name, options[i].text, strlen(c->name)) == 0 && options[i].text[strlen(c->name)] == '='));
    }
    struct columns cs = {0};
    static const char *const nine[] = {"a=1", "b=2", "c=3", "d=4", "e=5", "f=6", "g=7", "h=8", "i=9"};
    CHECK(column_read_option(&cs, 0, nine[0], &source, &size, why, sizeof why) == 0);
    CHECK(column_read_option(&cs, 1, nine[0], &source, &size, why, sizeof why) != 0 && strstr(why, "this name already") != NULL);
    for (size_t i = 1u; i < 9u; i++)
        CHECK((column_read_option(&cs, 0, nine[i], &source, &size, why, sizeof why) == 0) == (i < COLUMNS_MOST));
    CHECK(strstr(why, "at most 8 columns") != NULL && columns_lay_out(&cs) == 8u * 32u);

    struct columns two = {0};
    CHECK(column_read_option(&two, 0, "speed=SOG:1:-5..102.2", &source, &size, why, sizeof why) == 0);
    static const struct {
        const char *text;
        uint32_t number;
        enum column_fit how;
    } fits[] = {
        {"", 0u, COLUMN_NONE},          {"-5", 1u, COLUMN_EXACT},        {"-5.1", 0u, COLUMN_OUTSIDE},   {"-5.04", 1u, COLUMN_ROUNDED},
        {"-5.05", 0u, COLUMN_OUTSIDE},  {"0", 51u, COLUMN_EXACT},        {"0.05", 52u, COLUMN_ROUNDED},  {"-0.05", 50u, COLUMN_ROUNDED},
        {"102.2", 1073u, COLUMN_EXACT}, {"102.249", 1073u, COLUMN_ROUNDED}, {"102.25", 0u, COLUMN_OUTSIDE}, {"1e30", 0u, COLUMN_OUTSIDE},
        {"x", 0u, COLUMN_UNREADABLE},   {"1,5", 0u, COLUMN_UNREADABLE},
    };
    for (size_t i = 0u; i < sizeof fits / sizeof *fits; i++) {
        enum column_fit how = COLUMN_NONE;
        const uint32_t number = column_from_text(&two.c[0], fits[i].text, strlen(fits[i].text), &how);
        if (number != fits[i].number || how != fits[i].how)
            fprintf(stderr, "'%s': %u, %d\n", fits[i].text, (unsigned)number, (int)how);
        CHECK(number == fits[i].number && how == fits[i].how);
    }
}

/* ---- The points of the files */

#define NONE INT64_MIN
#define START INT64_C(1700000123)
enum { ROWS = 24000, SPEED = 0, TYPE = 1, REACH = 2, STATE = 3, NAMES = 70, STATES = 6, PLACES = 300 };

struct row {
    uint64_t code, values;
    int64_t ts, when; /* its time, and what the file knows of it */
    int64_t v[4];     /* the speed in tenths, -50 to 1022; its type's place in names[]; a number of 32 bits; if there are four columns, its state's in states[]; or NONE */
};

/* What a file knows of its points' times: the steps they lie in, or their seconds. And with these it can have them once more, type by type. */
enum { TIME_STEPS, SECONDS, TRACKS };

static struct row rows[ROWS];
static unsigned char name_bytes[NAMES * 40u + 220u];
static const unsigned char *names[NAMES], *states[STATES];
static struct columns columns;

/* Three columns, and one more that a test can have by setting columns.n to 4. The types' names in the order of their bytes: some with letters that a question must write as %XX,
 * the last one as long as a name can be. */
static void make_columns(uint32_t n)
{
    static const char *const odd[] = {"a;b", "a:b", "a,b", "a%b", "any", "a..b"}, *const some[STATES] = {"\6adrift", "\7aground", "\6at sea", "\6docked", "\4lost", "\6moored"};
    unsigned char *at = name_bytes;
    char text[NAMES][COLUMN_TEXT + 1u];
    for (uint32_t i = 0u; i < n; i++) {
        if (i + 1u == n && n > 1u) {
            memset(text[i], 'z', COLUMN_TEXT);
            text[i][COLUMN_TEXT] = '\0';
        } else if (i < sizeof odd / sizeof *odd) {
            snprintf(text[i], sizeof text[i], "%s", odd[i]);
        } else {
            snprintf(text[i], sizeof text[i], "caf\xc3\xa9 %02u", (unsigned)i);
        }
    }
    qsort(text, n, sizeof *text, (int (*)(const void *, const void *))strcmp);
    for (uint32_t i = 0u; i < n; i++) {
        const size_t size = strlen(text[i]);
        names[i] = at;
        if (size >= 128u)
            *at++ = (unsigned char)(size % 128u + 128u);
        *at++ = (unsigned char)(size / (size >= 128u ? 128u : 1u));
        memcpy(at, text[i], size);
        at += size;
    }
    columns = (struct columns){.n = 3u,
                               .c = {{.name = "speed", .decimals = 1u, .lowest = -50, .most = 1073u},
                                     {.name = "type", .category = 1, .lowest = 1, .most = 255u, .names = n, .name_at = names},
                                     {.name = "far", .lowest = -INT64_C(2147483647), .most = UINT32_MAX},
                                     {.name = "state", .category = 1, .lowest = 1, .most = 7u, .names = STATES, .name_at = states}}};
    for (size_t i = 0u; i < STATES; i++)
        states[i] = (const unsigned char *)some[i];
}

static int by_place(const void *a, const void *b)
{
    const struct row *const x = a, *const y = b;
    if (x->code != y->code)
        return x->code < y->code ? -1 : 1;
    if (x->when != y->when)
        return x->when < y->when ? -1 : 1;
    return (x->values > y->values) - (x->values < y->values);
}

/* A row's values in one number, as the file has them. */
static uint64_t packed(const int64_t v[4])
{
    const uint64_t three = (v[SPEED] == NONE ? 0u : (uint64_t)(v[SPEED] + 51)) << 40 | (v[TYPE] == NONE ? 0u : (uint64_t)(v[TYPE] + 1)) << 32 |
                           (v[REACH] == NONE ? 0u : (uint64_t)(v[REACH] + INT64_C(2147483648)));
    return columns.n < 4u ? three : three << 3 | (v[STATE] == NONE ? 0u : (uint64_t)(v[STATE] + 1));
}

/* Points in PLACES places, each with a habit: so there are blocks and frames in which all points have the same value, none, or anything. */
static void make_rows(uint32_t types, uint32_t step, int seconds)
{
    static uint64_t place[PLACES];
    static int64_t usual[PLACES][3];
    static unsigned habit[PLACES];
    for (size_t i = 0u; i < PLACES; i++) {
        place[i] = check_rand();
        habit[i] = (unsigned)below(6u);
        usual[i][SPEED] = (int64_t)below(1073u) - 50;
        usual[i][TYPE] = (int64_t)below(types);
        usual[i][REACH] = (int64_t)below(UINT32_MAX) - 2147483647;
    }
    int64_t first = INT64_MAX;
    for (size_t i = 0u; i < ROWS; i++) {
        struct row *const r = &rows[i];
        const size_t p = (size_t)below(below(3u) == 0u ? PLACES : 4u);
        r->code = place[p];
        r->ts = START + (int64_t)(below(3u) == 0u ? below(60u) : below(7200u));
        first = r->ts < first ? r->ts : first;
        for (unsigned c = 0u; c < 3u; c++) {
            r->v[c] = usual[p][c];
            if (habit[p] == 1u || (habit[p] == 2u && below(2u) == 0u) || (habit[p] == 5u && c == TYPE))
                r->v[c] = NONE;
            else if (habit[p] == 3u || below(500u) == 0u)
                r->v[c] = c == SPEED ? (int64_t)below(1073u) - 50 : c == TYPE ? (int64_t)below(types) : (int64_t)below(UINT32_MAX) - 2147483647;
            else if (habit[p] == 4u && c == SPEED)
                r->v[c] = usual[p][c] / 2 + (int64_t)below(30u);
        }
        r->v[STATE] = columns.n < 4u || below(4u) == 0u ? NONE : habit[p] == 3u ? (int64_t)below(STATES) : (r->ts - START) / 1200; /* most have another one every 20 minutes */
        r->values = packed(r->v);
    }
    for (size_t i = 0u; i < ROWS; i++)
        rows[i].when = seconds ? rows[i].ts : first + (rows[i].ts - first) / step * step;
    qsort(rows, ROWS, sizeof *rows, by_place);
}

static FILE *temporary(void *ctx)
{
    (void)ctx;
    return tmpfile();
}

/* Writes the rows as a .gpt2. Returns BUILD_OK or why not. */
static enum build_status write_rows(FILE *f, uint32_t step, int by_time, int seconds, uint64_t mem)
{
    const struct wm_tmp_factory tmp = {.open = temporary};
    struct wm_params p;
    struct mapstats_count s;
    struct build_header h = {0};
    struct gpt2_writer *w = NULL;
    int64_t first = INT64_MAX, last = INT64_MIN;
    for (size_t i = 0u; i < ROWS; i++) {
        first = rows[i].ts < first ? rows[i].ts : first;
        last = rows[i].ts > last ? rows[i].ts : last;
    }
    columns_lay_out(&columns);
    if (wm_choose_params(first, last, step, &p, NULL) != 0 || mapstats_count_start(&s) != 0)
        return BUILD_BAD_TIME;
    enum build_status st = gpt2_writer_start_timed(f, ROWS, GPT2_MIN_PYR_THRESH, &p, &tmp, mem, &w);
    if (st == BUILD_OK && by_time)
        st = gpt2_writer_set_time_order(w);
    if (st == BUILD_OK && seconds)
        st = gpt2_writer_set_seconds(w);
    if (st == BUILD_OK && columns.n != 0u)
        st = gpt2_writer_set_values(w, &columns);
    if (st == BUILD_OK && seconds == TRACKS)
        st = gpt2_writer_set_tracks(w, TYPE, below(2u) != 0u ? 1u << 16 : 1u << 21); /* in ten runs, or in one */
    for (size_t i = 0u; st == BUILD_OK && i < ROWS; i++) {
        mapstats_count_point(&s, &h, rows[i].code);
        st = columns.n != 0u ? gpt2_writer_push_values(w, rows[i].code, rows[i].when, rows[i].values) : gpt2_writer_push_timed(w, rows[i].code, rows[i].when);
    }
    mapstats_count_end(&s, &h);
    if (st == BUILD_OK)
        st = gpt2_writer_finish(w, &h);
    gpt2_writer_free(w);
    return st;
}

/* The points in one of the file's orders, and where they stand in it. */
struct order {
    uint64_t pos[ROWS];
    uint32_t row[ROWS];
};
static struct order orders[2];

static void make_orders(uint32_t step)
{
    int64_t first = INT64_MAX;
    size_t n = 0u;
    uint64_t block = 0u;
    for (size_t i = 0u; i < ROWS; i++) {
        orders[0].pos[i] = i;
        orders[0].row[i] = (uint32_t)i;
        first = rows[i].when < first ? rows[i].when : first;
    }
    for (int64_t from = first; n < ROWS; from += step) {
        size_t in = 0u;
        for (size_t i = 0u; i < ROWS; i++) {
            if (rows[i].when < from || rows[i].when >= from + step)
                continue;
            orders[1].pos[n] = (block + in / 4096u) * 4096u + in % 4096u;
            orders[1].row[n++] = (uint32_t)i;
            in++;
        }
        block += (in + 4095u) / 4096u;
    }
}

/* ---- Conditions */

struct want_column {
    int asked, none, n;
    int64_t lo[4], hi[4]; /* in the units of struct row */
};

static int lets(const struct want_column want[3], const struct row *r)
{
    for (unsigned c = 0u; c < 3u; c++) {
        int good = !want[c].asked || (want[c].none && r->v[c] == NONE);
        for (int i = 0; i < want[c].n; i++)
            good |= r->v[c] != NONE && r->v[c] >= want[c].lo[i] && r->v[c] <= want[c].hi[i];
        if (!good)
            return 0;
    }
    return 1;
}

static size_t put_name(char *out, uint32_t number)
{
    size_t size = 0u, n = 0u;
    const char *const s = column_text(&columns.c[TYPE], number, &size);
    const int alone = size == 3u && memcmp(s, "any", 3u) == 0; /* as a word of its own it means any name */
    for (size_t i = 0u; i < size; i++) {
        const char c = s[i];
        if ((c >= 'a' && c <= 'z' && !(alone && i == 0u)) || (c >= '0' && c <= '9'))
            out[n++] = c;
        else
            n += print(out + n, 4u, below(2u) != 0u ? "%%%02X" : "%%%02x", (unsigned)(unsigned char)c);
    }
    out[n] = '\0';
    return n;
}

#define CONDITIONS 4000u
/* Random conditions, as a question writes them, and what they mean. Returns how many columns they are about. */
static int make_conditions(struct want_column want[3], char text[CONDITIONS])
{
    unsigned turn[3] = {0u, 1u, 2u};
    size_t n = 0u;
    int used = 0;
    memset(want, 0, 3u * sizeof *want);
    const unsigned swap = (unsigned)below(3u), t = turn[0];
    turn[0] = turn[swap];
    turn[swap] = t;
    text[0] = '\0';
    for (unsigned i = 0u; i < 3u; i++) {
        const unsigned c = turn[i];
        struct want_column *const w = &want[c];
        if (below(2u) != 0u)
            continue;
        w->asked = 1;
        n += print(text + n, CONDITIONS - n, "%s%s:", used++ != 0 ? ";" : "", columns.c[c].name);
        const int parts = 1 + (int)below(4u);
        for (int k = 0; k < parts; k++) {
            if (k > 0)
                text[n++] = ',';
            text[n] = '\0';
            const unsigned form = (unsigned)below(8u);
            int64_t lo = c == SPEED ? (int64_t)below(1200u) - 100 : (int64_t)below(UINT64_C(5000000000)) - INT64_C(2500000000);
            int64_t hi = below(3u) == 0u ? lo : lo + (int64_t)below(c == SPEED ? 300u : UINT64_C(1500000000));
            if (form == 0u) { /* none */
                w->none = 1;
                continue;
            }
            if (form == 1u) {
                n += print(text + n, CONDITIONS - n, "any");
                w->lo[w->n] = INT64_MIN + 1;
                w->hi[w->n++] = INT64_MAX;
                continue;
            }
            if (c == TYPE) {
                const uint32_t number = 1u + (uint32_t)below(columns.c[TYPE].names);
                n += put_name(text + n, number);
                w->lo[w->n] = w->hi[w->n] = (int64_t)number - 1;
                w->n++;
                continue;
            }
            const int open_low = form == 2u, open_high = form == 3u;
            char low[64] = "", high[64] = "";
            if (c == SPEED) {
                if (!open_low)
                    print(low, sizeof low, "%s%" PRId64 ".%" PRId64 "%s", lo < 0 ? "-" : "", (lo < 0 ? -lo : lo) / 10, (lo < 0 ? -lo : lo) % 10, below(2u) != 0u ? "" : "0");
                if (!open_high)
                    print(high, sizeof high, "%s%" PRId64 ".%" PRId64, hi < 0 ? "-" : "", (hi < 0 ? -hi : hi) / 10, (hi < 0 ? -hi : hi) % 10);
            } else {
                if (!open_low)
                    print(low, sizeof low, "%" PRId64, lo);
                if (!open_high)
                    print(high, sizeof high, "%" PRId64, hi);
            }
            if (lo == hi && !open_low && !open_high && below(2u) != 0u)
                n += print(text + n, CONDITIONS - n, "%s", low);
            else
                n += print(text + n, CONDITIONS - n, "%s..%s", low, high);
            w->lo[w->n] = open_low ? INT64_MIN + 1 : lo;
            w->hi[w->n++] = open_high ? INT64_MAX : hi;
        }
    }
    return used;
}

static void conditions_as_text(void)
{
    static const struct {
        const char *text, *why;
    } wrong[] = {
        {"", "wants COLUMN:VALUE"}, {"speed", "wants COLUMN:VALUE"}, {"speed;type:any", "wants COLUMN:VALUE"}, {"sped:1", "no column 'sped'"}, {":1", "no column ''"},
        {"speed:1;speed:2", "speed is there twice"}, {"speed:x", "no number and no LOW..HIGH"}, {"speed:1..x", "no number"}, {"speed:1...2", "no number"},
        {"speed:5..1", "'5..1' is no number"}, {"speed:0.29..0.21", "no LOW..HIGH"}, {"speed:-1..-2", "no LOW..HIGH"}, {"speed:5e12..1", "no LOW..HIGH"}, {"speed:1..-5e12", "no LOW..HIGH"},
        {"far:9e9..5e9", "no LOW..HIGH"}, {"far:-5e9..-9e9", "no LOW..HIGH"}, {"far:9e9..-9e9", "no LOW..HIGH"},
        {"type:%\n\x1b", "'%?\?' can't be a name"}, {"s\nd:1", "no column 's?d'"}, {"s\x7f" "d:1", "no column 's?d'"},
        /* 60 bytes are shown, and no part of a character: 58 and one of 3, 57 and one of 4, 59 and one of 2, or 60 */
        {"0123456789012345678901234567890123456789012345678901234567\xe2\x82\xac:1", "no column '0123456789012345678901234567890123456789012345678901234567'"},
        {"012345678901234567890123456789012345678901234567890123456\xf0\x9f\x9a\xa2:1", "no column '012345678901234567890123456789012345678901234567890123456'"},
        {"01234567890123456789012345678901234567890123456789012345678\xc3\xa9:1", "no column '01234567890123456789012345678901234567890123456789012345678'"},
        {"0123456789012345678901234567890123456789012345678901234567\xc3\xa9" "a:1", "no column '0123456789012345678901234567890123456789012345678901234567\xc3\xa9'"},
        {"type:%", "can't be a name"}, {"type:%4", "can't be a name"}, {"type:%zz", "can't be a name"}, {"speed:1;", "wants COLUMN:VALUE"},
    };
    struct conditions c;
    const char *unknown = NULL;
    char why[256];
    make_columns(NAMES);
    CHECK(columns_lay_out(&columns) == 11u + 8u + 32u);
    for (size_t i = 0u; i < sizeof wrong / sizeof *wrong; i++) {
        why[0] = '\0';
        const int rc = conditions_read(&columns, wrong[i].text, &c, &unknown, why, sizeof why);
        if (rc != -1 || strstr(why, wrong[i].why) == NULL)
            fprintf(stderr, "'%s': %d %s\n", wrong[i].text, rc, why);
        CHECK(rc == -1 && strstr(why, wrong[i].why) != NULL);
    }
    CHECK(conditions_read(&columns, "speed:-6..-4.95,2.04..2.16,2.2,-3..-3;type:", &c, &unknown, why, sizeof why) == 0 && unknown == NULL && c.n == 2u);
    /* -5.0; -3.0; 2.1 to 2.2, as numbers from -5.0 on: 1, 21, 72..73. And of the types those that have none. */
    CHECK(c.at[0].column == &columns.c[SPEED] && c.at[0].ranges == 3u && c.at[1].column == &columns.c[TYPE] && c.at[1].ranges == 1u);
    CHECK(c.range[0].lo == 1u && c.range[0].hi == 1u && c.range[1].lo == 21u && c.range[1].hi == 21u && c.range[2].lo == 72u && c.range[2].hi == 73u);
    CHECK(c.range[c.at[1].first].lo == 0u && c.range[c.at[1].first].hi == 0u);
    conditions_free(&c);
    /* Right, but there is no such number: between two of them, and beyond the last one. */
    CHECK(conditions_read(&columns, "speed:0.21..0.29,0.25,5e12..6e12", &c, &unknown, why, sizeof why) == 0 && c.n == 1u && c.at[0].ranges == 0u);
    conditions_free(&c);
    CHECK(conditions_read(&columns, "type:any,tanker,oiler;speed:500..600", &c, &unknown, why, sizeof why) == 0 && unknown != NULL && strncmp(unknown, "tanker,oiler", 12u) == 0);
    conditions_free(&c);
    CHECK(conditions_read(&columns, "type:tanker;speed:500..600", &c, &unknown, why, sizeof why) == 0 && unknown != NULL && c.n == 2u && c.at[0].ranges == 0u &&
          c.at[1].ranges == 0u);
    conditions_free(&c);
}

/* ---- Blocks */

/* Number i of a block, read from its bytes as the format's words have it. */
static uint32_t number_of(const unsigned char *bytes, const struct values_entry *e, size_t n, size_t i)
{
    if (e->size == 0u)
        return e->least;
    size_t frames = (n + 63u) / 64u, wide_bits = 0u, at = frames;
    while (wide_bits < 32u && (e->most - e->least) >> wide_bits != 0u)
        wide_bits++;
    at += (frames * wide_bits + 7u) / 8u;
    for (size_t f = 0u; f < i / 64u; f++)
        at += (bytes[f] & 63u) * 8u;
    const size_t f = i / 64u, k = i % 64u, size = f + 1u < frames || n % 64u == 0u ? 8u : (n % 64u + 7u) / 8u;
    uint64_t base = e->least, x = 0u;
    for (size_t b = 0u; b < wide_bits; b++)
        base += (uint64_t)((unsigned)bytes[frames + (f * wide_bits + b) / 8u] >> (f * wide_bits + b) % 8u & 1u) << b;
    for (size_t b = 0u; b < (bytes[f] & 63u); b++)
        x |= (uint64_t)((unsigned)bytes[at + b * size + k / 8u] >> k % 8u & 1u) << b;
    return (bytes[f] & 128u) == 0u ? (uint32_t)(base + x) : x == 0u ? 0u : (uint32_t)(base + x - 1u);
}

static void blocks_as_the_format_says(void)
{
    static uint32_t v[VALUES_BLOCK], got[VALUES_BLOCK];
    static unsigned char bytes[VALUES_BLOCK_BYTES + 8u], again[VALUES_BLOCK_BYTES + 8u];
    size_t constant = 0u, largest = 0u;
    for (int round = 0; round < 1500; round++) {
        const size_t n = below(3u) == 0u ? 1u + (size_t)below(200u) : below(2u) != 0u ? VALUES_BLOCK : 1u + (size_t)below(VALUES_BLOCK);
        const int category = (int)below(2u), kind = (int)below(6u);
        const uint32_t bits = 1u + (uint32_t)below(32u), top = UINT32_MAX >> (32u - bits), usual = 1u + (uint32_t)below(top);
        const uint64_t rare = 1u + below(below(2u) != 0u ? 4000u : 8u);
        for (size_t i = 0u; i < n; i++) {
            v[i] = kind == 0 ? usual : kind == 1 ? 0u : below(rare) == 0u ? (uint32_t)below((uint64_t)top + 1u) : kind == 2 ? 0u : usual;
            if (kind == 5)
                v[i] = below(2u) != 0u ? 1u : top;
        }
        memset(bytes, 0xAA, sizeof bytes);
        struct values_entry e, f;
        values_pack(v, n, category, bytes, &e);
        uint32_t least = UINT32_MAX, most = 0u, none = 0u;
        uint64_t sum = 0u, set = 0u;
        int same = 1;
        for (size_t i = 0u; i < n; i++) {
            same &= v[i] == v[0];
            if (v[i] == 0u) {
                none++;
                continue;
            }
            least = v[i] < least ? v[i] : least;
            most = v[i] > most ? v[i] : most;
            sum += v[i];
            set |= UINT64_C(1) << (v[i] - 1u) % 64u;
        }
        CHECK(e.none == none && e.most == most && e.least == (none == n ? 0u : least) && e.sum == (category ? set : sum));
        CHECK((e.size == 0u) == same && e.size <= VALUES_BLOCK_BYTES && bytes[e.size] == 0xAAu);
        CHECK(e.crc == (same ? 0u : (uint32_t)crc32(0u, bytes, (uInt)e.size)));
        constant += (size_t)same;
        largest = e.size > largest ? e.size : largest;
        for (size_t i = 0u; i < n; i++)
            CHECK_EQ_U64(v[i], number_of(bytes, &e, n, i));
        memset(bytes + e.size, 0, 8u);
        CHECK(e.size == 0u || values_block_ok(bytes, &e, n));
        values_unpack(bytes, &e, n, got);
        CHECK(memcmp(got, v, n * sizeof *v) == 0);
        if (e.size == 0u)
            continue;
        f = e;
        f.size += below(2u) != 0u ? 1u : UINT32_MAX;
        CHECK(!values_block_ok(bytes, &f, n));
        for (int change = 0; change < 20; change++) { /* whatever is in the bytes: they are refused, or read without leaving them */
            memcpy(again, bytes, sizeof again);
            again[below(change < 10 ? (n + 63u) / 64u : e.size)] ^= (unsigned char)(1u << below(8u));
            if (values_block_ok(again, &e, n))
                values_unpack(again, &e, n, got);
        }
    }
    CHECK(constant > 100u && largest > 16000u);
}

/* ---- Questions to files */

struct file {
    char path[64];
    struct tilefile tf;
    struct blkcache *cache;
};

static int open_file(struct file *f, uint32_t step, int by_time, int seconds, uint64_t mem)
{
    snprintf(f->path, sizeof f->path, "/tmp/gpstiles_ut_values_XXXXXX");
    const int fd = mkstemp(f->path);
    FILE *const out = fd >= 0 ? fdopen(fd, "w+b") : NULL;
    if (out == NULL)
        return -1;
    const enum build_status st = write_rows(out, step, by_time, seconds, mem);
    struct verify_result r = {.status = VERIFY_OK};
    if (fclose(out) != 0 || st != BUILD_OK || tilefile_verify_path(f->path, &r) != VERIFY_OK || r.columns != columns.n || tilefile_open(f->path, &f->tf) != TILEFILE_OK) {
        fprintf(stderr, "writing: %d, %s\n", (int)st, r.message);
        unlink(f->path);
        return -1;
    }
    f->cache = below(3u) != 0u ? blkcache_new(4u) : NULL;
    tilefile_set_cache(&f->tf, f->cache);
    return 0;
}

static void close_file(struct file *f)
{
    tilefile_close(&f->tf);
    blkcache_free(f->cache);
    unlink(f->path);
}

enum { GROUPS = 4, MOST_RUNS = 6000 };
struct sums {
    uint64_t points[GROUPS + NAMES + 1], with[GROUPS + NAMES + 1], sum[GROUPS + NAMES + 1];
    uint32_t least[GROUPS + NAMES + 1], most[GROUPS + NAMES + 1];
};

static void clear(struct sums *s)
{
    memset(s, 0, sizeof *s);
    memset(s->least, 0xFF, sizeof s->least);
}

/* Random runs of points in one order, and in `takes` which rows they have and for which group. */
static size_t make_runs(unsigned order, struct wm_run *run, unsigned char takes[ROWS])
{
    const struct order *const o = &orders[order];
    size_t n = 0u;
    const uint64_t rest = below(3u) == 0u ? 1u : 1u + below(4000u), size = below(3u) == 0u ? 200u : 1u + below(12000u);
    memset(takes, 0xFF, ROWS);
    for (size_t i = below(2u) != 0u ? 0u : (size_t)below(rest); i < ROWS;) {
        size_t end = i + 1u + (size_t)below(size);
        const uint32_t group = (uint32_t)below(GROUPS);
        if (below(4u) == 0u) /* up to the end of a block */
            end = i + (size_t)(4096u - o->pos[i] % 4096u);
        end = end < ROWS ? end : ROWS;
        while (i < end) {
            if (n == MOST_RUNS)
                return n;
            size_t k = i + 1u;
            while (k < end && o->pos[k] == o->pos[k - 1u] + 1u)
                k++;
            run[n++] = (struct wm_run){o->pos[i], (uint32_t)(k - i), group};
            for (; i < k; i++)
                takes[o->row[i]] = (unsigned char)group;
        }
        i += (size_t)below(rest);
    }
    return n;
}

static void questions(uint32_t types, uint32_t step, int by_time, int seconds, uint64_t mem, int rounds)
{
    static struct wm_run run[MOST_RUNS];
    static unsigned char takes[ROWS];
    static struct sums want, got;
    static char text[CONDITIONS];
    static uint64_t read[ROWS];
    static unsigned char pass[ROWS];
    struct file f;
    make_columns(types);
    make_rows(types, step, seconds);
    make_orders(step);
    CHECK(open_file(&f, step, by_time, seconds, mem) == 0);
    const struct values *const vs = gpt2_values(f.tf.v2);
    CHECK(vs != NULL && columns_alike(&vs->columns, &columns) && vs->columns.c[TYPE].names == types);
    for (uint32_t i = 1u; i <= types; i++) {
        size_t a = 0u, b = 0u;
        const char *const s = column_text(&vs->columns.c[TYPE], i, &a), *const t = column_text(&columns.c[TYPE], i, &b);
        CHECK(a == b && memcmp(s, t, a) == 0 && column_find(&vs->columns.c[TYPE], t, b) == i);
    }
    size_t refused = 0u, empty = 0u;
    for (int round = 0; round < rounds; round++) {
        const unsigned order = by_time ? (unsigned)below(2u) : 0u;
        const struct order *const o = &orders[order];
        struct want_column cond[3];
        struct conditions where = {0};
        char why[200];
        const char *unknown = NULL;
        const int asked = make_conditions(cond, text);
        CHECK(asked == 0 || conditions_read(&vs->columns, text, &where, &unknown, why, sizeof why) == 0);
        CHECK(unknown == NULL);
        const size_t n = make_runs(order, run, takes);
        const unsigned what = (unsigned)below(3u);
        const int of = what == 0u ? -1 : what == 1u ? SPEED : REACH, by = below(3u) == 0u;
        clear(&want);
        for (size_t i = 0u; i < ROWS; i++) {
            if (takes[i] == 0xFFu || !lets(cond, &rows[i]))
                continue;
            const size_t group = takes[i] + (by ? (size_t)(rows[i].v[TYPE] == NONE ? 0 : rows[i].v[TYPE] + 1) : 0u);
            want.points[group]++;
            if (of < 0 || rows[i].v[of] == NONE)
                continue;
            const uint32_t number = (uint32_t)(rows[i].values >> vs->columns.c[of].shift) & (UINT32_MAX >> (32u - vs->columns.c[of].bits));
            want.with[group]++;
            want.sum[group] += number;
            want.least[group] = number < want.least[group] ? number : want.least[group];
            want.most[group] = number > want.most[group] ? number : want.most[group];
        }
        const int ends = below(2u) != 0u;
        uint64_t used = 0u;
        size_t part = 0u;
        for (int turn = 0; turn < 3; turn++) { /* freely; with just enough numbers to look at; and with one less */
            struct gpt2_cursor *const c = gpt2_cursor_new(f.tf.v2);
            CHECK(c != NULL);
            uint64_t left = turn == 0 ? UINT64_MAX : turn == 1 ? used : used - 1u;
            struct values_ask q = {.c = c, .order = order, .where = asked != 0 ? &where : NULL, .of = of < 0 ? NULL : &vs->columns.c[of],
                                   .by = by ? &vs->columns.c[TYPE] : NULL, .left = &left};
            clear(&got);
            q.sums = (struct values_sums){.points = got.points, .with = got.with, .sum = got.sum, .least = ends ? got.least : NULL, .most = ends ? got.most : NULL};
            if (turn == 0 || !by) /* a frame's names have their price each time that some of its points are asked for */
                part = (size_t)below(n + 1u);
            const int rc = values_add(&q, run, part) != 0 ? -1 : values_add(&q, run + part, n - part);
            values_done(&q);
            if (turn == 2) {
                CHECK(used == 0u || (rc == -1 && gpt2_cursor_error(c)->code == GPT2_E_LIMIT));
                refused += used != 0u;
            } else {
                if (rc != 0)
                    fprintf(stderr, "%s: %d %s\n", text, (int)gpt2_cursor_error(c)->code, gpt2_cursor_error(c)->what);
                CHECK(rc == 0);
                if (!ends) {
                    memcpy(got.least, want.least, sizeof got.least);
                    memcpy(got.most, want.most, sizeof got.most);
                }
                if (memcmp(&got, &want, sizeof got) != 0)
                    fprintf(stderr, "step %u, order %u, where %s, of %d, by %d\n", (unsigned)step, order, text, of, by);
                CHECK(memcmp(&got, &want, sizeof got) == 0);
                used = turn == 0 ? UINT64_MAX - left : used;
                CHECK(turn == 0 || left == 0u);
            }
            gpt2_cursor_free(c);
        }
        empty += want.points[0] == 0u;

        /* Point by point, at three places in any order. */
        const uint32_t only = 1u + (uint32_t)below(7u);
        const uint64_t mask = (only & 1u ? UINT64_C(0x7FF) << 40 : 0u) | (only & 2u ? UINT64_C(0xFF) << 32 : 0u) | (only & 4u ? UINT64_C(0xFFFFFFFF) : 0u);
        struct gpt2_cursor *const c = gpt2_cursor_new(f.tf.v2);
        CHECK(c != NULL);
        struct values_ask let = {.c = c, .order = order, .where = asked != 0 ? &where : NULL}, take = {.c = c, .order = order};
        for (int turn = 0; turn < 3; turn++) {
            const size_t from = (size_t)below(ROWS), first = (size_t)(orders[order].pos[from]);
            size_t many = 1u;
            while (from + many < ROWS && many < 9000u && o->pos[from + many] == first + many)
                many++;
            many = 1u + (size_t)below(many);
            CHECK(values_pass(&let, first, many, pass) == 0 && values_read(&take, only, first, many, read) == 0);
            for (size_t i = 0u; i < many; i++) {
                const struct row *const r = &rows[o->row[from + i]];
                CHECK(pass[i] == (unsigned char)lets(cond, r));
                CHECK_EQ_U64(r->values & mask, read[i]);
            }
        }
        values_done(&let);
        values_done(&take);
        gpt2_cursor_free(c);
        conditions_free(&where);
    }
    CHECK(refused > (size_t)rounds / 3u && empty < (size_t)rounds);

    /* From blocks alone, without a look at one number: all points, how many, their sum, the least and the largest one. */
    for (unsigned order = 0u; order < (by_time ? 2u : 1u); order++) {
        struct gpt2_cursor *const c = gpt2_cursor_new(f.tf.v2);
        uint64_t left = 0u; /* none of the numbers is looked at */
        struct values_ask q = {.c = c, .order = order, .of = &vs->columns.c[SPEED], .left = &left};
        size_t n = 0u;
        clear(&got);
        clear(&want);
        q.sums = (struct values_sums){.points = got.points, .with = got.with, .sum = got.sum, .least = got.least, .most = got.most};
        for (size_t i = 0u, k; i < ROWS; i = k) {
            for (k = i + 1u; k < ROWS && orders[order].pos[k] == orders[order].pos[k - 1u] + 1u; k++) {}
            run[n++] = (struct wm_run){orders[order].pos[i], (uint32_t)(k - i), 0u};
        }
        for (size_t i = 0u; i < ROWS; i++) {
            const uint32_t number = (uint32_t)(rows[i].values >> 40);
            want.points[0]++;
            want.with[0] += number != 0u;
            want.sum[0] += number;
            want.least[0] = number != 0u && number < want.least[0] ? number : want.least[0];
            want.most[0] = number > want.most[0] ? number : want.most[0];
        }
        CHECK(values_add(&q, run, n) == 0 && memcmp(&got, &want, sizeof got) == 0);
        values_done(&q);
        /* And a position where no point is. */
        q.left = NULL;
        const struct wm_run beyond = {orders[order].pos[ROWS - 1u] + 1u, 1u, 0u};
        CHECK(values_add(&q, &beyond, 1u) == -1 && gpt2_cursor_error(c)->code == GPT2_E_ARG);
        values_done(&q);
        gpt2_cursor_free(c);
    }
    close_file(&f);
}

static void questions_by_place(void)
{
    questions(5u, 60u, 0, 0, 0u, 250);
    questions(NAMES, 60u, 0, 1, UINT64_C(1) << 30, 250);
}

static void questions_by_time(void)
{
    questions(7u, 60u, 1, 0, 0u, 250);
    questions(NAMES, 600u, 1, 1, UINT64_C(300000), 250);
    questions(1u, 7200u, 1, 0, UINT64_C(1) << 30, 250);
    questions(5u, 20u, 1, 0, 0u, 150); /* more blocks than a page can tell about, most of them small */
}

/* ---- Damage */

static int section_of(int fd, const char name[5], uint64_t *off, uint64_t *size)
{
    unsigned char h[512];
    if (pread(fd, h, sizeof h, 0) != (ssize_t)sizeof h)
        return -1;
    for (const unsigned char *r = h + 408; r < h + 504; r += 24) {
        if (memcmp(r, name, 4u) != 0)
            continue;
        *off = *size = 0u;
        for (unsigned i = 8u; i-- > 0u;) {
            *off = *off << 8 | r[8u + i];
            *size = *size << 8 | r[16u + i];
        }
        return 0;
    }
    return -1;
}

static const char *said; /* why all_values() was refused */

/* Asks for every value in both orders. Returns 1 if that is refused, 0 if all are right, -1 if one is wrong, or if something that was refused is there when it is asked for once more. */
static int all_values(const char *path)
{
    static uint64_t got[ROWS];
    struct tilefile tf;
    said = "it can't be opened";
    if (tilefile_open(path, &tf) != TILEFILE_OK)
        return 1;
    said = "";
    int result = 0;
    for (unsigned order = 0u; result == 0 && order < 2u; order++) {
        struct gpt2_cursor *const c = gpt2_cursor_new(tf.v2);
        struct values_ask q = {.c = c, .order = order};
        for (size_t i = 0u, k; result == 0 && i < ROWS; i = k) {
            for (k = i + 1u; k < ROWS && orders[order].pos[k] == orders[order].pos[k - 1u] + 1u; k++) {}
            if (values_read(&q, 7u, orders[order].pos[i], k - i, got) != 0) {
                result = gpt2_cursor_error(c)->code == GPT2_E_CORRUPT ? 1 : -1;
                said = gpt2_cursor_error(c)->what;
                for (size_t j = i; result == 1 && j < k; j += VALUES_FRAME) {
                    const uint64_t at = orders[order].pos[i] + (j - i);
                    const int once = values_read(&q, 7u, at, 1u, got), twice = values_read(&q, 7u, at, 1u, got);
                    result = once == twice ? 1 : -1;
                }
            }
            for (size_t j = i; result == 0 && j < k; j++)
                result = got[j - i] == rows[orders[order].row[j]].values ? 0 : -1;
        }
        values_done(&q);
        gpt2_cursor_free(c);
    }
    tilefile_close(&tf);
    return result;
}

static void store32(unsigned char *p, uint32_t v)
{
    for (unsigned i = 0u; i < 4u; i++)
        p[i] = (unsigned char)(v >> 8u * i);
}

static uint32_t load32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t crc_of_nothing[2]; /* what seal_values() gives a block without a value, and one whose points all have the same: 0, or it is wrong */

/* Gives a file's section VALS right checksums again: the blocks', the pages', the list's, the section's and the header's. */
static int seal_values(int fd, const struct values *vs, uint64_t off)
{
    static unsigned char block[65536];
    unsigned char page[4096], h[512], *list = malloc((size_t)(vs->pages - off));
    const uint32_t pages = (uint32_t)((vs->data - vs->pages) / 4096u);
    uint32_t *const crcs = malloc((pages + 1u) * sizeof *crcs);
    int ok = list != NULL && crcs != NULL && pread(fd, list, (size_t)(vs->pages - off), (off_t)off) == (ssize_t)(vs->pages - off);
    if (ok)
        crcs[0] = (uint32_t)crc32(0u, list + 4, (uInt)(vs->pages - off - 4u));
    for (uint32_t i = 0u; ok && i < pages; i++) {
        ok = pread(fd, page, sizeof page, (off_t)(vs->pages + i * 4096u)) == (ssize_t)sizeof page;
        uint64_t at = (uint64_t)load32(page) | (uint64_t)load32(page + 4) << 32;
        for (unsigned char *e = page + 8; ok && e < page + 4088; e += 24) {
            const uint32_t size = load32(e) & 0xFFFFu, none = load32(e) >> 16;
            ok = pread(fd, block, size, (off_t)at) == (ssize_t)size;
            store32(e + 4, size != 0u ? (uint32_t)crc32(0u, block, size) : load32(e + 12) != 0u ? crc_of_nothing[1] : none != 0u ? crc_of_nothing[0] : 0u);
            at += size;
        }
        crcs[i + 1u] = (uint32_t)crc32(0u, page, 4092u);
        ok = ok && pwrite(fd, page, sizeof page, (off_t)(vs->pages + i * 4096u)) == (ssize_t)sizeof page;
    }
    uint32_t all = 0u;
    for (uint32_t i = 0u; ok && i <= pages; i++) {
        unsigned char one[4];
        store32(one, crcs[i]);
        all = (uint32_t)crc32(all, one, 4u);
    }
    for (uint32_t i = 0u; ok && i <= pages; i++) {
        unsigned char one[4];
        store32(one, wm_seconds_crc(crcs[i], all, i));
        ok = pwrite(fd, one, 4u, (off_t)(i == 0u ? off : vs->pages + i * UINT64_C(4096) - 4u)) == 4;
    }
    ok = ok && pread(fd, h, sizeof h, 0) == (ssize_t)sizeof h;
    for (unsigned char *r = h + 408; ok && r < h + 504; r += 24) {
        if (memcmp(r, "VALS", 4u) == 0)
            store32(r + 4, all);
    }
    memset(h + 16, 0, 4u);
    store32(h + 16, (uint32_t)crc32(0u, h, sizeof h));
    ok = ok && pwrite(fd, h, sizeof h, 0) == (ssize_t)sizeof h;
    free(list);
    free(crcs);
    return ok ? 0 : -1;
}

/* 1 if verify finds that these values are wrong, 0 if it finds nothing, -1 if it says something else. */
static int verify_says(const char *path)
{
    struct verify_result r;
    const enum verify_status st = tilefile_verify_path(path, &r);
    if (st != VERIFY_OK && (st != VERIFY_CORRUPT || (strcmp(r.section, "values") != 0 && strcmp(r.section, "time_order") != 0)))
        fprintf(stderr, "%s: %s\n", r.section, r.message);
    return st == VERIFY_OK ? 0 : st != VERIFY_CORRUPT ? -1 : 1;
}

/* Wrong values under right checksums. In a file with the points in both orders there is no other place for any bit in the pages and the blocks. */
static void verify_finds_every_wrong_bit(void)
{
    struct file f;
    uint64_t off = 0u, size = 0u;
    make_columns(9u);
    make_rows(9u, 60u, 0);
    CHECK(open_file(&f, 60u, 1, 0, 0u) == 0);
    const struct values vs = *gpt2_values(f.tf.v2);
    const int fd = open(f.path, O_RDWR);
    CHECK(fd >= 0 && section_of(fd, "VALS", &off, &size) == 0 && seal_values(fd, &vs, off) == 0 && verify_says(f.path) == 0);
    for (unsigned i = 0u; i < 500u; i++) {
        const uint64_t blocks = i % 5u != 0u ? vs.pages : vs.data; /* mostly in the pages: they have more kinds of bits */
        const uint64_t number = below((vs.data - vs.pages) / 4096u), entry = below(170u);
        uint64_t at = blocks == vs.data ? vs.data + below(vs.end - vs.data) : vs.pages + number * 4096u + (i % 50u == 1u ? below(8u) : 8u + entry * 24u + below(24u));
        unsigned char b = 0u, was;
        if (i % 50u == 2u) /* one of the four zeros */
            at = vs.pages + number * 4096u + 4088u + below(4u);
        const uint64_t in = at >= vs.data ? 0u : (at - vs.pages) % 4096u;
        if (at < vs.data && in >= 8u && in < 4088u && (in - 8u) % 24u >= 4u && (in - 8u) % 24u < 8u) /* a block's CRC-32: that is always made right again */
            continue;
        CHECK(pread(fd, &b, 1u, (off_t)at) == 1);
        was = b;
        b ^= (unsigned char)(1u << below(8u));
        CHECK(pwrite(fd, &b, 1u, (off_t)at) == 1);
        if (seal_values(fd, &vs, off) != 0) /* it points out of the file */
            CHECK(verify_says(f.path) == 1);
        const int says = verify_says(f.path);
        if (says != 1)
            fprintf(stderr, "byte %" PRIu64 " of the section, 0x%02x for 0x%02x: %d\n", at - off, (unsigned)b, (unsigned)was, says);
        CHECK(says == 1);
        CHECK(pwrite(fd, &was, 1u, (off_t)at) == 1 && seal_values(fd, &vs, off) == 0);
    }
    CHECK(verify_says(f.path) == 0);
    close(fd);
    close_file(&f);
}

static void damaged_values_are_refused(void)
{
    struct file f;
    uint64_t off = 0u, size = 0u;
    unsigned char page[2][4096];
    make_columns(9u);
    make_rows(9u, 60u, 0);
    make_orders(60u);
    CHECK(open_file(&f, 60u, 1, 0, 0u) == 0);
    const uint64_t pages = gpt2_values(f.tf.v2)->pages, data = gpt2_values(f.tf.v2)->data;
    const int fd = open(f.path, O_RDWR);
    CHECK(fd >= 0 && section_of(fd, "VALS", &off, &size) == 0 && all_values(f.path) == 0 && data == pages + 6u * 4096u);
    for (uint64_t i = 0u; i < pages - off + 400u; i++) { /* the whole list, and here and there in the pages and the blocks */
        const uint64_t at = i < pages - off ? off + i : i < pages - off + 200u ? pages + below(data - pages) : data + below(off + size - data);
        unsigned char b = 0u;
        CHECK(pread(fd, &b, 1u, (off_t)at) == 1);
        const unsigned char was = b;
        b ^= (unsigned char)(1u << below(8u));
        CHECK(pwrite(fd, &b, 1u, (off_t)at) == 1);
        const int result = all_values(f.path);
        if (result != 1)
            fprintf(stderr, "byte %" PRIu64 " of the section: %d\n", at - off, result);
        CHECK(result == 1);
        CHECK(i % 8u != 0u || verify_says(f.path) == 1);
        CHECK(pwrite(fd, &was, 1u, (off_t)at) == 1);
    }
    /* Two whole pages, each with a right checksum of its own, in each other's place. */
    for (unsigned i = 0u; i < 2u; i++)
        CHECK(pread(fd, page[i], 4096u, (off_t)(pages + i * 4096u)) == 4096);
    for (unsigned i = 0u; i < 2u; i++)
        CHECK(pwrite(fd, page[i], 4096u, (off_t)(pages + (1u - i) * 4096u)) == 4096);
    CHECK(all_values(f.path) == 1 && verify_says(f.path) == 1);
    for (unsigned i = 0u; i < 2u; i++)
        CHECK(pwrite(fd, page[i], 4096u, (off_t)(pages + i * 4096u)) == 4096);
    CHECK(all_values(f.path) == 0 && verify_says(f.path) == 0);
    /* Under right checksums: a sum that a block's numbers can't have is noticed at once, another wrong one by verify. In a block with different numbers,
     * and if there is one in which some points have none. */
    const struct values vs = *gpt2_values(f.tf.v2);
    unsigned char entry[24];
    uint64_t at = 0u, with = 0u;
    for (uint64_t b = 0u; b < ROWS / VALUES_BLOCK && (with == 0u || with == VALUES_BLOCK); b++) {
        CHECK(pread(fd, entry, sizeof entry, (off_t)(pages + 8u + 24u * b)) == 24);
        if (load32(entry) >> 16 < VALUES_BLOCK && load32(entry + 12) > load32(entry + 8)) {
            at = pages + 8u + 24u * b;
            with = VALUES_BLOCK - (load32(entry) >> 16);
        }
    }
    CHECK(with != 0u && pread(fd, entry, sizeof entry, (off_t)at) == 24);
    unsigned char good[24];
    memcpy(good, entry, sizeof good);
    const uint64_t least = load32(entry + 8), most = load32(entry + 12), lowest = (with - 1u) * least + most, highest = (with - 1u) * most + least;
    const uint64_t sum[4] = {lowest - 1u, lowest, highest, highest + 1u}; /* one point has the least number, and one the largest */
    for (unsigned i = 0u; i < 4u; i++) {
        store32(entry + 16, (uint32_t)sum[i]);
        store32(entry + 20, (uint32_t)(sum[i] >> 32));
        CHECK(pwrite(fd, entry, sizeof entry, (off_t)at) == 24 && seal_values(fd, &vs, off) == 0);
        CHECK(all_values(f.path) == (i == 0u || i == 3u) && verify_says(f.path) == 1);
    }
    store32(entry + 16, load32(good + 16));
    store32(entry + 20, load32(good + 20));
    CHECK(pwrite(fd, entry, sizeof entry, (off_t)at) == 24 && seal_values(fd, &vs, off) == 0 && all_values(f.path) == 0);
    close(fd);
    close_file(&f);
    /* The section ends a byte before its last block does. All bytes are there, but the last one isn't the section's. That byte has to be a zero, and what follows must begin
     * where it does, or else opening refuses the file already: so other rows are tried until it is like that. */
    int tried = 0;
    for (unsigned tries = 0u; tries < 100u && !tried; tries++) {
        unsigned char h[512], last = 1u;
        make_rows(9u, 60u, 0);
        make_orders(60u);
        CHECK(open_file(&f, 60u, 1, 0, 0u) == 0);
        const struct values now = *gpt2_values(f.tf.v2);
        const int file = open(f.path, O_RDWR);
        CHECK(file >= 0 && section_of(file, "VALS", &off, &size) == 0 && pread(file, &last, 1u, (off_t)(off + size - 1u)) == 1);
        if (last == 0u && (off + size) % 64u != 1u) {
            struct tilefile tf;
            CHECK(pread(file, h, sizeof h, 0) == (ssize_t)sizeof h && all_values(f.path) == 0);
            for (unsigned char *r = h + 408; r < h + 504; r += 24) {
                if (memcmp(r, "VALS", 4u) == 0)
                    store32(r + 16, (uint32_t)size - 1u);
            }
            CHECK(size >> 32 == 0u && pwrite(file, h, sizeof h, 0) == (ssize_t)sizeof h && seal_values(file, &now, off) == 0);
            CHECK(tilefile_open(f.path, &tf) == TILEFILE_OK);
            tilefile_close(&tf);
            CHECK(all_values(f.path) == 1 && verify_says(f.path) == 1);
            tried = 1;
        }
        close(file);
        close_file(&f);
    }
    CHECK(tried);
}

/* The number that a row has in a column of the file. */
static uint32_t number_in(const struct row *r, const struct column *c)
{
    return (uint32_t)(r->values >> c->shift) & UINT32_MAX >> (32u - c->bits);
}

/* As all_values(), but through values_add(): the sums of all points' numbers, once block by block from what the pages say, once frame by frame for each name, and once of those
 * that a condition lets through. With order >= 0 something is wrong in this order of the points in this column (3: in all of them), and each question that needs it must be
 * refused; with `bytes` it is wrong only in a block's bytes, and it depends on the question whether they are read. With `moved` the blocks behind the wrong one begin somewhere else,
 * and have right checksums there: if a condition leaves out the wrong one, nobody but verify can tell that their numbers are others; but how many points there are must be right. So
 * must all other answers. Returns 1 if a question was refused, 0 if none; or -1 if one of them isn't as it should be. */
static int all_sums(const char *path, int order, unsigned column, int bytes, int moved)
{
    static struct wm_run run[ROWS];
    static struct sums want, got;
    struct tilefile tf;
    if (tilefile_open(path, &tf) != TILEFILE_OK)
        return -1;
    int result = 0;
    for (unsigned turn = 0u; result >= 0 && turn < 14u; turn++) {
        const unsigned its = turn % 2u, by = turn / 4u == 1u, on = turn >= 8u ? (turn - 8u) / 2u : 3u; /* on: the column of the condition */
        const struct columns *const cs = &gpt2_values(tf.v2)->columns;
        const unsigned add = turn < 8u && turn / 2u % 2u != 0u ? REACH : SPEED;
        const int here = (int)its == order, needs = here && (column == 3u || (on != 3u ? column == on : column == add || (by && column == TYPE)));
        const struct column *const of = &cs->c[add];
        struct conditions where = {0};
        char text[CONDITIONS], why[100];
        const char *unknown = NULL;
        size_t n = 0u;
        if (on != 3u) {
            text[on == TYPE ? 5u + put_name(text + 5u, 2u) : 0u] = '\0';
            memcpy(text, on == TYPE ? "type:" : on == SPEED ? "speed:..30" : "far:-1000000000..1000000000", on == TYPE ? 5u : on == SPEED ? 11u : 28u);
            if (conditions_read(cs, text, &where, &unknown, why, sizeof why) != 0)
                return -1;
        }
        struct gpt2_cursor *const c = gpt2_cursor_new(tf.v2);
        struct values_ask q = {.c = c, .order = its, .where = on != 3u ? &where : NULL, .of = of, .by = by ? &cs->c[TYPE] : NULL, .sums = {got.points, got.with, got.sum, got.least, got.most}};
        clear(&want);
        clear(&got);
        for (size_t i = 0u, k; i < ROWS; i = k) {
            for (k = i + 1u; k < ROWS && orders[its].pos[k] == orders[its].pos[k - 1u] + 1u; k++) {}
            run[n++] = (struct wm_run){orders[its].pos[i], (uint32_t)(k - i), 0u};
        }
        for (size_t i = 0u; i < ROWS; i++) {
            const uint32_t g = by ? number_in(&rows[i], &cs->c[TYPE]) : 0u, number = number_in(&rows[i], of);
            const int64_t v = on != 3u ? rows[i].v[on] : 0;
            if (on != 3u && (v == NONE || (on == TYPE ? v != 1 : on == SPEED ? v > 300 : v < -1000000000 || v > 1000000000)))
                continue;
            want.points[g]++;
            if (number == 0u)
                continue;
            want.with[g]++;
            want.sum[g] += number;
            want.least[g] = number < want.least[g] ? number : want.least[g];
            want.most[g] = number > want.most[g] ? number : want.most[g];
        }
        if (values_add(&q, run, n) != 0) /* a condition can also leave out the wrong block, so that nobody needs it */
            result = gpt2_cursor_error(c)->code == GPT2_E_CORRUPT && (needs || (here && column == add)) ? 1 : -1;
        else
            result = (!needs || bytes) && memcmp(&got, &want, moved && here && column == add ? sizeof got.points : sizeof got) == 0 ? result : -1;
        values_done(&q);
        gpt2_cursor_free(c);
        conditions_free(&where);
    }
    tilefile_close(&tf);
    return result;
}

/* Something that no block of n points can have in its page's entry, if this one can be changed to it: only that is wrong with it then. `most` is the column's largest number. */
static int contradict(unsigned what, struct values_entry *e, uint32_t n, const struct column *c)
{
    const uint64_t with = n - e->none, bit = UINT64_C(1), all = e->size == 0u ? 0u : 1u; /* all: not all points have the same number, or none */
    const uint32_t most = column_most(c);
    switch (what) {
    case 0: /* more points without a value than points */
        e->none = n + 1u;
        return 1;
    case 1: /* a number that the column can't have */
        if (with == 0u || c->bits == 32u)
            return 0;
        e->sum = c->category ? e->sum | bit << most % 64u : e->sum - e->most + most + 1u;
        e->sum = all == 0u && !c->category ? with * (most + UINT64_C(1)) : e->sum;
        e->least = all == 0u ? most + 1u : e->least;
        e->most = most + 1u;
        return 1;
    case 2: /* the least one is 0, which stands for none */
        if (with < 3u || all == 0u)
            return 0;
        e->least = 0u;
        return 1;
    case 3: /* the least is larger than the largest */
        if (all == 0u || e->least == e->most || !c->category)
            return 0;
        e->sum |= bit << e->most % 64u;
        e->least = e->most + 1u;
        return e->least <= most;
    case 4: /* different numbers, but no bytes */
        if (all == 0u || e->least == e->most)
            return 0;
        e->size = 0u;
        return 1;
    case 5: /* some have the same number and some have none, but no bytes */
        if (all == 0u || with == 0u || e->none == 0u)
            return 0;
        e->size = 0u;
        e->most = e->least;
        e->sum = c->category ? bit << (e->least - 1u) % 64u : with * e->least;
        return 1;
    case 6: /* all have the same number, and there are bytes */
        if (all == 0u || e->least == 0u)
            return 0;
        e->none = 0u;
        e->most = e->least;
        e->sum = c->category ? bit << (e->least - 1u) % 64u : (uint64_t)n * e->least;
        return 1;
    case 7: /* the sum is too small for these numbers, */
        if (with == 0u || c->category)
            return 0;
        e->sum = (with - 1u) * e->least + e->most - 1u;
        return 1;
    case 8: /* or too large, */
        if (with == 0u || c->category)
            return 0;
        e->sum = (with - 1u) * e->most + e->least + 1u;
        return 1;
    case 9: /* or of no numbers at all */
        if (with != 0u)
            return 0;
        e->sum = 1u;
        return 1;
    case 10: /* no numbers, but a largest one, */
        if (with != 0u)
            return 0;
        e->most = 1u;
        return 1;
    case 11: /* or a least one, */
        if (with != 0u)
            return 0;
        e->least = 1u;
        return 1;
    case 15: /* or bytes */
        if (with != 0u)
            return 0;
        e->size = 100u;
        return 1;
    case 12: /* the first name isn't among the names, */
        if (with == 0u || !c->category)
            return 0;
        e->sum &= ~(bit << (e->least - 1u) % 64u);
        return 1;
    case 13: /* or the last one, */
        if (with == 0u || !c->category)
            return 0;
        e->sum &= ~(bit << (e->most - 1u) % 64u);
        return 1;
    case 14: /* or one is that lies before the first or behind the last */
        if (with == 0u || !c->category || e->most - e->least >= 63u)
            return 0;
        e->sum |= bit << ((below(2u) != 0u ? e->most : e->least + 62u)) % 64u;
        return 1;
    case 16: /* more bytes than a block can have */
        if (all == 0u)
            return 0;
        e->size = VALUES_BLOCK_BYTES + 1u;
        return 1;
    case 17: /* one point, but two names: they are 64 apart, so there is one bit for both */
        if (all == 0u || !c->category || most <= 64u)
            return 0;
        e->none = n - 1u;
        e->least = 1u + (uint32_t)below(most - 64u);
        e->most = e->least + 64u;
        e->sum = bit << (e->least - 1u) % 64u;
        return 1;
    default: /* more names than points */
        if (all == 0u || !c->category || wm_popcount64(e->sum) < 3u)
            return 0;
        e->none = n - wm_popcount64(e->sum) + 1u;
        return 1;
    }
}

static void write_entry(unsigned char *p, const struct values_entry *e)
{
    store32(p, e->size | e->none << 16);
    store32(p + 4, e->crc);
    store32(p + 8, e->least);
    store32(p + 12, e->most);
    store32(p + 16, (uint32_t)e->sum);
    store32(p + 20, (uint32_t)(e->sum >> 32));
}

/* Questions about a file in which a frame's numbers in this column are wrong under right checksums. Only verify finds every such mistake, but no answer may have a number that the
 * column can't have. Returns how many questions were refused for that, or -1 if there is such an answer or another error. */
static int only_possible(const char *path, unsigned order, unsigned column)
{
    const char *const why_not = column == TYPE ? "a value stands for a name that isn't there" : "add up to what no points can have";
    int refused = 0;
    struct tilefile tf;
    if (tilefile_open(path, &tf) != TILEFILE_OK)
        return -1;
    gpt2_set_way_for_test((int)order + 1);
    for (unsigned i = 0u; refused >= 0 && i < 10u; i++) {
        const unsigned of = i % 2u != 0u ? REACH : SPEED;
        const struct measure q = {.box = i < 8u ? &route_world : NULL, .of = columns.c[of].name, .by = i / 2u == 1u ? columns.c[TYPE].name : NULL, .every = i / 2u == 2u ? 3600u : 0u,
                                  .where = i / 2u == 3u ? "type:any" : NULL, .most = UINT64_MAX};
        struct measured got;
        char why[256] = "";
        tilefile_clear_error();
        const int rc = measure(&tf, NULL, &q, &got, why, sizeof why);
        if (rc == AREA_DATA_ERROR && strstr(tilefile_last_error(), why_not) == NULL && (column == TYPE || strstr(tilefile_last_error(), "a value that its column can't have") == NULL)) {
            fprintf(stderr, "column %u: %s\n", column, tilefile_last_error());
            refused = -1;
        }
        refused += refused >= 0 && rc == AREA_DATA_ERROR;
        for (uint32_t g = 0u; rc == AREA_OK && refused >= 0 && g < got.groups; g++) {
            const struct values_sums *const s = &got.sums;
            const uint64_t with = s->with[g];
            if (with > s->points[g] || (with != 0u && (s->least[g] == 0u || s->least[g] > s->most[g] || s->most[g] > column_most(&columns.c[of]) || s->sum[g] < with * s->least[g] || s->sum[g] > with * s->most[g])))
                refused = -1;
        }
        if (rc != AREA_OK && rc != AREA_DATA_ERROR)
            refused = -1;
        measured_free(&got);
    }
    gpt2_set_way_for_test(0);
    tilefile_close(&tf);
    return refused;
}

/* What a page says about block b, and where. */
static int read_entry(int fd, const struct values *vs, unsigned order, unsigned column, uint64_t b, unsigned char page[4096], unsigned char entry[24], uint64_t *at, struct values_entry *e)
{
    const uint64_t first = vs->pages + ((order != 0u ? values_pages(vs->blocks[0], 3u) : 0u) + b / 170u * 3u + column) * 4096u;
    *at = first + 8u + b % 170u * 24u;
    if (pread(fd, page, 4096u, (off_t)first) != 4096)
        return -1;
    memcpy(entry, page + 8u + b % 170u * 24u, 24u);
    *e = (struct values_entry){load32(entry) & 0xFFFFu, load32(entry) >> 16, load32(entry + 4), load32(entry + 8), load32(entry + 12), (uint64_t)load32(entry + 16) | (uint64_t)load32(entry + 20) << 32};
    return 0;
}

/* What is changed in the next test: an entry of a page (contradict()), where a page's blocks begin, or a frame: it begins above its block's largest number, it has a bit more for each
 * number than any in its block needs and another one has a bit less, or it begins with the largest number and has others, too. */
enum { ENTRIES = 19, PLACE = ENTRIES, BASE, WIDTH, BEYOND, KINDS };

struct change {
    uint64_t at;
    uint32_t n; /* so many bytes: before, and now */
    unsigned char was[64], now[64];
};

static uint32_t bits_for(uint32_t v)
{
    uint32_t n = 0u;
    while (n < 32u && v >> n != 0u)
        n++;
    return n;
}

/* A block of so many points whose bytes begin at `from`. Returns 1 if one of its frames can be changed so. */
static int change_frame(int fd, unsigned what, const struct values_entry *e, uint32_t points, uint64_t from, struct change *it)
{
    const uint32_t frames = (points + 63u) / 64u, apart = e->most - e->least, bits_of_base = bits_for(apart), frame = (uint32_t)below(frames);
    unsigned char widths[64];
    if (e->size == 0u || pread(fd, widths, frames, (off_t)from) != (ssize_t)frames)
        return 0;
    if (what == WIDTH) {
        uint32_t more = frames, less = frames;
        for (uint32_t f = 0u; f + 1u < frames; f++) { /* the last one may be shorter */
            if (more == frames && (widths[f] & 127u) == bits_for(apart + widths[f] / 128u))
                more = f;
            else if ((widths[f] & 127u) != 0u)
                less = f;
        }
        it->at = from;
        it->n = frames;
        memcpy(it->was, widths, frames);
        memcpy(it->now, widths, frames);
        if (more == frames || less == frames)
            return 0;
        it->now[more]++;
        it->now[less]--;
        return 1;
    }
    const uint64_t first = frames * 8u + frame * bits_of_base, all = (UINT64_C(1) << bits_of_base) - 1u, base = (uint64_t)apart + (what == BASE);
    if (base > all || (what == BEYOND && (widths[frame] & 127u) <= widths[frame] / 128u)) /* there is no such base, or all of the frame's points have the same number */
        return 0;
    it->at = from + first / 8u;
    it->n = 8u;
    if (pread(fd, it->was, 8u, (off_t)it->at) != 8)
        return 0;
    const uint64_t bits = (((uint64_t)load32(it->was) | (uint64_t)load32(it->was + 4) << 32) & ~(all << first % 8u)) | base << first % 8u;
    store32(it->now, (uint32_t)bits);
    store32(it->now + 4, (uint32_t)(bits >> 32));
    return 1;
}

/* Why the sum of a whole block, for which nobody reads its bytes, is refused; or "". */
static const char *block_by_its_page(const char *path, unsigned order, unsigned column, uint64_t b, uint32_t points)
{
    uint64_t with = 0u, sum = 0u;
    struct tilefile tf;
    if (tilefile_open(path, &tf) != TILEFILE_OK)
        return "it can't be opened";
    struct gpt2_cursor *const c = gpt2_cursor_new(tf.v2);
    struct values_ask q = {.c = c, .order = order, .of = &gpt2_values(tf.v2)->columns.c[column], .sums = {.with = &with, .sum = &sum}};
    const struct wm_run run = {b * 4096u, points, 0u};
    const char *const why = values_add(&q, &run, 1u) != 0 ? gpt2_cursor_error(c)->what : "";
    values_done(&q);
    gpt2_cursor_free(c);
    tilefile_close(&tf);
    return why;
}

/* Pages and blocks that contradict themselves under right checksums: whoever reads them says so at once, and doesn't answer with numbers that the column can't have. */
static void values_that_contradict_themselves(void)
{
    static const char *const not_so[] = {"a block of values can't be as its page says", "a block of values can't have such frames", "a page of the values can't be as it is"};
    size_t done[KINDS][3] = {{0u}}, places[3] = {0u}, told[3] = {0u}, in_bytes[2] = {0u};
    for (unsigned round = 0u; round < 3u; round++) {
        struct file f;
        uint64_t off = 0u, size = 0u, of_block[2][256] = {{0u}};
        make_columns(round == 0u ? NAMES : 9u);
        make_rows(round == 0u ? NAMES : 9u, 60u, 0);
        for (size_t i = 0u; i < ROWS; i++) { /* every fifth minute no point has a value, and in the next one all have the same */
            const int64_t minute = (rows[i].when - START) / 60 % 5;
            for (unsigned c = 0u; c < 3u && minute >= 3; c++)
                rows[i].v[c] = minute == 3 ? NONE : 4;
            rows[i].values = packed(rows[i].v);
        }
        qsort(rows, ROWS, sizeof *rows, by_place);
        make_orders(60u);
        CHECK(open_file(&f, 60u, 1, 0, 0u) == 0);
        const struct values vs = *gpt2_values(f.tf.v2);
        for (unsigned order = 0u; order < 2u; order++) {
            CHECK(vs.blocks[order] <= 256u);
            for (size_t i = 0u; i < ROWS; i++)
                of_block[order][orders[order].pos[i] / 4096u]++;
        }
        const uint64_t pages = (vs.data - vs.pages) / 4096u, by_place_pages = values_pages(vs.blocks[0], 3u);
        const int fd = open(f.path, O_RDWR);
        CHECK(fd >= 0 && section_of(fd, "VALS", &off, &size) == 0 && all_values(f.path) == 0 && all_sums(f.path, -1, 0u, 0, 0) == 0);
        for (unsigned i = 0u; i < 46u * KINDS; i++) {
            const unsigned what = i % KINDS, how = i / KINDS % 3u;
            unsigned order = (unsigned)below(2u), column = (unsigned)below(3u);
            uint64_t b = below(vs.blocks[order]), at = 0u;
            unsigned char head[4096];
            struct change it = {.n = 0u};
            struct values_entry e;
            if (what == PLACE) { /* the first page's blocks begin a byte before the first one's place, the last page's a byte too late, or any page's behind the last one */
                const uint64_t page = how == 0u ? 0u : how == 1u ? pages - 1u : below(pages);
                order = page >= by_place_pages;
                column = (unsigned)((page - (order != 0u ? by_place_pages : 0u)) % 3u);
                b = how == 1u ? vs.blocks[1] - 1u : (page - (order != 0u ? by_place_pages : 0u)) / 3u * 170u;
                it.at = vs.pages + page * 4096u;
                it.n = 8u;
                CHECK(pread(fd, head, sizeof head, (off_t)it.at) == (ssize_t)sizeof head);
                memcpy(it.was, head, 8u);
                uint64_t first = (uint64_t)load32(head) | (uint64_t)load32(head + 4) << 32, end = first;
                for (unsigned k = 0u; k < 170u; k++)
                    end += load32(head + 8u + k * 24u) & 0xFFFFu;
                CHECK((how != 0u || first == vs.data) && (how != 1u || end == vs.end));
                while (how == 1u && b % 170u != 0u && (load32(head + 8u + b % 170u * 24u) & 0xFFFFu) == 0u)
                    b--; /* the last one that has bytes: they are what ends too late */
                first = how == 0u ? first - 1u : how == 1u ? first + 1u : vs.end + 1u + below(40u);
                store32(it.now, (uint32_t)first);
                store32(it.now + 4, (uint32_t)(first >> 32));
            }
            const struct column *const c = &vs.columns.c[column];
            for (uint32_t tries = 0u; it.n == 0u && tries < vs.blocks[order]; tries++, b = (b + 1u) % vs.blocks[order]) { /* a block that can be changed so, if there is one */
                const uint32_t points = (uint32_t)of_block[order][b];
                CHECK(read_entry(fd, &vs, order, column, b, head, it.was, &at, &e) == 0);
                uint64_t from = (uint64_t)load32(head) | (uint64_t)load32(head + 4) << 32;
                for (uint64_t k = 0u; k < b % 170u; k++)
                    from += load32(head + 8u + k * 24u) & 0xFFFFu;
                if (what > PLACE) {
                    it.n = change_frame(fd, what, &e, points, from, &it) ? it.n : 0u;
                } else if (contradict(what, &e, points, c)) {
                    it.at = at;
                    it.n = 24u;
                    write_entry(it.now, &e);
                }
            }
            if (it.n == 0u)
                continue;
            CHECK(pwrite(fd, it.now, it.n, (off_t)it.at) == (ssize_t)it.n);
            if (seal_values(fd, &vs, off) == 0) { /* else it points out of the file */
                const int in_block = what > PLACE, read = all_values(f.path), says = verify_says(f.path);
                const char *const why = said;
                done[what][column]++;
                places[how] += what == PLACE;
                if (what == BEYOND) {
                    const int refused = only_possible(f.path, order, column);
                    CHECK((read == 1 || (read == -1 && why[0] == '\0')) && refused >= 0 && says == 1); /* whatever is refused stays so; if nothing is, these numbers are possible ones */
                    told[column] += refused > 0;
                } else {
                    const int added = all_sums(f.path, (int)order, column, in_block, what < PLACE && ((load32(it.was) ^ load32(it.now)) & 0xFFFFu) != 0u);
                    const char *const page = what == PLACE ? block_by_its_page(f.path, order, column, b, (uint32_t)of_block[order][b]) : why; /* others may be read first, a byte too late */
                    const char *const expected = not_so[in_block ? 1u : what == PLACE && how != 1u ? 2u : 0u]; /* the first block's place is looked at with the page */
                    in_bytes[added == 1] += in_block != 0;
                    if (read != 1 || strcmp(page, expected) != 0 || added < (in_block ? 0 : 1) || says != 1)
                        fprintf(stderr, "change %u (%u), column %u, order %u: %d (%s, %s), %d, %d\n", what, how, column, order, read, why, page, added, says);
                    CHECK(read == 1 && strcmp(page, expected) == 0 && added >= (in_block ? 0 : 1) && says == 1);
                }
            }
            CHECK(pwrite(fd, it.was, it.n, (off_t)it.at) == (ssize_t)it.n && seal_values(fd, &vs, off) == 0);
        }
        for (unsigned kind = 0u; kind < 2u; kind++) {
            crc_of_nothing[kind] = 1u;
            const int written = seal_values(fd, &vs, off);
            crc_of_nothing[kind] = 0u;
            CHECK(written == 0 && all_values(f.path) == 1 && all_sums(f.path, 1, 3u, 0, 0) == 1 && verify_says(f.path) == 1);
        }
        CHECK(seal_values(fd, &vs, off) == 0 && all_values(f.path) == 0 && all_sums(f.path, -1, 0u, 0, 0) == 0 && verify_says(f.path) == 0);
        close(fd);
        close_file(&f);
    }
    for (unsigned what = 0u; what < KINDS; what++) {
        const int names_only = what == 3u || (what >= 12u && what <= 14u) || what == 17u || what == 18u, numbers_only = what == 7u || what == 8u;
        CHECK(names_only || done[what][SPEED] + done[what][REACH] > 1u);
        CHECK(numbers_only || done[what][TYPE] > 0u);
    }
    for (unsigned k = 0u; k < 3u; k++)
        CHECK(places[k] > 1u && told[k] > 1u);
    CHECK(in_bytes[1] > in_bytes[0]);
}

/* What a question for each name costs, worked out from the rows: the more names in a frame of 64 points, and the wider the numbers that are added up, the more. */
static void names_have_their_price(void)
{
    struct file f;
    struct wm_run run[ROWS / 4096u + 1u];
    static struct sums got;
    uint64_t price[2] = {0u}, names_in_all = 0u; /* without and with numbers to add up */
    make_columns(NAMES);
    make_rows(NAMES, 60u, 0);
    CHECK(open_file(&f, 60u, 0, 0, 0u) == 0);
    const struct columns *const cs = &gpt2_values(f.tf.v2)->columns;
    const uint32_t blocks = (ROWS + 4095u) / 4096u;
    for (size_t i = 0u; i < ROWS; i += 64u) {
        uint64_t seen[2] = {0u}, bits = 0u, some = 0u, in = 0u;
        uint32_t least = UINT32_MAX, most = 0u;
        for (size_t k = i; k < i + 64u && k < ROWS; k++) {
            const uint32_t name = number_in(&rows[k], &cs->c[TYPE]), number = number_in(&rows[k], &cs->c[REACH]);
            in += (seen[name / 64u] >> name % 64u & 1u) == 0u;
            seen[name / 64u] |= UINT64_C(1) << name % 64u;
            some += number == 0u;
            least = number != 0u && number < least ? number : least;
            most = number > most ? number : most;
        }
        while (most != 0u && bits < 32u && ((uint64_t)most - least + (some != 0u)) >> bits != 0u)
            bits++;
        names_in_all += in;
        price[0] += 64u + in * 64u; /* each look at a column of the frame is one at 64 numbers, and a nanosecond is as much as 8 */
        price[1] += 128u + in * (64u + 8u * bits);
    }
    CHECK(names_in_all > ROWS / 64u * 2u && price[1] > price[0] * 2u);
    for (uint32_t b = 0u; b < blocks; b++)
        run[b] = (struct wm_run){b * UINT64_C(4096), b + 1u < blocks ? 4096u : ROWS - b * 4096u, 0u};
    for (unsigned with = 0u; with < 2u; with++) {
        struct gpt2_cursor *const c = gpt2_cursor_new(f.tf.v2);
        uint64_t left = UINT64_MAX;
        struct values_ask q = {.c = c, .of = with ? &cs->c[REACH] : NULL, .by = &cs->c[TYPE], .left = &left, .sums = {got.points, got.with, got.sum, NULL, NULL}};
        memset(&got, 0, sizeof got);
        CHECK(values_add(&q, run, blocks) == 0);
        CHECK_EQ_U64(price[with] + (with + 1u) * blocks * UINT64_C(8192), UINT64_MAX - left); /* 8192: for the bytes of a block */
        values_done(&q);
        gpt2_cursor_free(c);
    }
    close_file(&f);
}

/* A wrong byte somewhere: a question in shares ends as it does without them, and the thread that asked can say what was wrong, whichever one found it. With two wrong bytes that
 * are found in different shares it says the same each time, the first one's. */
static void damage_is_told_by_shares_too(void)
{
    struct file f;
    size_t found[2] = {0u};
    uint64_t off = 0u, bytes = 0u;
    make_columns(9u);
    make_rows(9u, 60u, 1);
    CHECK(open_file(&f, 60u, 1, 1, 0u) == 0);
    const int fd = open(f.path, O_RDWR);
    const off_t size = lseek(fd, 0, SEEK_END);
    CHECK(fd >= 0 && size > 4096 && section_of(fd, "VALS", &off, &bytes) == 0);
    for (unsigned i = 0u; (i < 300u || found[0] <= 40u || found[1] <= 40u) && i < 3000u; i++) {
        const struct measure ask = {.box = &route_world, .where = i % 3u == 0u ? "speed:3.." : NULL, .of = "speed", .by = i % 5u < 2u ? "type" : NULL, .every = i % 5u < 2u ? 0u : 90u,
                                    .has_time = i % 4u == 2u, .t0 = START + 60, .t1 = START + 6659};
        const unsigned two = i % 2u, shares = i % 5u == 4u ? 300u : 2u + (unsigned)below(63u);
        unsigned char was[2] = {0u};
        off_t at[2];
        struct tilefile tf;
        for (unsigned k = 0u; k <= two; k++) {
            at[k] = below(2u) == 0u ? 512 + (off_t)below((uint64_t)size - 512u) : (off_t)(off + below(bytes)); /* about every other one in the values */
            CHECK(pread(fd, &was[k], 1u, at[k]) == 1);
            const unsigned char wrong_one = was[k] ^ (unsigned char)(1u << below(8u));
            CHECK(pwrite(fd, &wrong_one, 1u, at[k]) == 1);
        }
        if (tilefile_open(f.path, &tf) == TILEFILE_OK) {
            char told[2][192];
            int rc[2] = {0};
            for (unsigned turn = 0u; turn < (two ? 6u : 2u); turn++) {
                struct measured got;
                char why[256] = "";
                tilefile_clear_error();
                measure_set_shares_for_test(turn == 0u && !two ? 1u : shares);
                rc[turn > 0u] = measure(&tf, NULL, &ask, &got, why, sizeof why);
                measure_set_shares_for_test(0u);
                snprintf(told[turn > 0u], sizeof told[0], "%s", tilefile_last_error());
                if (rc[turn > 0u] == AREA_OK)
                    measured_free(&got);
                if (turn > 0u && (rc[0] != rc[1] || strcmp(told[0], told[1]) != 0 || (rc[0] == AREA_OK) != (told[0][0] == '\0')))
                    fprintf(stderr, "bytes %lld and %lld, %u shares: %d \"%s\" at first, then %d \"%s\"\n", (long long)at[0], (long long)at[two], shares, rc[0], told[0], rc[1], told[1]);
                CHECK(turn == 0u || (rc[0] == rc[1] && strcmp(told[0], told[1]) == 0 && (rc[0] == AREA_OK) == (told[0][0] == '\0')));
            }
            found[two] += rc[0] == AREA_DATA_ERROR;
            tilefile_close(&tf);
        }
        for (unsigned k = two + 1u; k-- > 0u;)
            CHECK(pwrite(fd, &was[k], 1u, at[k]) == 1);
    }
    CHECK(found[0] > 40u && found[1] > 40u);
    close(fd);
    close_file(&f);
}

/* ---- The list of columns, and the writer */

static void lists_of_columns(void)
{
    size_t size = 0u;
    struct columns got = {0};
    for (uint32_t types = 1u; types <= NAMES; types += 23u) {
        make_columns(types);
        unsigned char *const list = columns_encode(&columns, &size);
        CHECK(list != NULL && size % 8u == 0u && columns_size(list) == size && columns_decode(list, size, 1, &got) == 0);
        CHECK(columns_alike(&got, &columns) && got.c[SPEED].shift == 40u && got.c[TYPE].shift == 32u && got.c[REACH].shift == 0u);
        columns_free(&got);
        size_t read = 0u;
        for (size_t i = 4u; i < size; i++) { /* what is taken as a list is written in the same way */
            const unsigned char was = list[i];
            for (unsigned b = 0u; b < 8u; b++) {
                list[i] = was ^ (unsigned char)(1u << b);
                if (columns_size(list) != size || columns_decode(list, size, 1, &got) != 0)
                    continue;
                size_t other = 0u;
                unsigned char *const again = columns_encode(&got, &other);
                const int same = again != NULL && other == size && memcmp(again + 4, list + 4, size - 4u) == 0;
                free(again);
                columns_free(&got);
                CHECK(same);
                read++;
            }
            list[i] = was;
        }
        CHECK(read > 100u && read < size * 4u);
        free(list);
    }
}

struct next_a {
    const uint64_t *values;
    size_t n, at, wrong;
    uint32_t lo, hi;
};

/* Where the next point is whose a is from lo to hi, or n. */
static size_t find_a(const struct next_a *next)
{
    size_t at = next->at;
    while (at < next->n && (next->values[at] >> 32 < next->lo || next->values[at] >> 32 > next->hi))
        at++;
    return at;
}

/* Gets the rows of these points, one after the other. */
static int row_with_a(const struct area_row *row, void *ctx)
{
    struct next_a *const next = ctx;
    const size_t at = find_a(next);
    next->wrong += at == next->n || geo_code(row->x, row->y) != at * 977u || row->values != next->values[at];
    next->at = at + 1u;
    return 0;
}

/* As many blocks of points as fill a page and begin another one, each as large as can be: numbers of 32 bits without any order. */
static void pages_with_all_their_blocks(void)
{
    enum { MANY = VALUES_PAGE_BLOCKS * VALUES_BLOCK + 5 };
    static uint64_t got[VALUES_BLOCK];
    const struct wm_tmp_factory tmp = {.open = temporary};
    struct columns cs = {.n = 2u, .c = {{.name = "a", .most = UINT32_MAX}, {.name = "b", .most = UINT32_MAX}}};
    uint64_t *const values = malloc(MANY * sizeof *values);
    char path[] = "/tmp/gpstiles_ut_values_XXXXXX";
    const int fd = mkstemp(path);
    FILE *const f = fd >= 0 ? fdopen(fd, "w+b") : NULL;
    struct wm_params p;
    struct mapstats_count s;
    struct build_header h = {0};
    struct gpt2_writer *w = NULL;
    struct verify_result r;
    struct tilefile tf;
    CHECK(values != NULL && f != NULL && columns_lay_out(&cs) == 64u && wm_choose_params(START, START, 60u, &p, NULL) == 0 && mapstats_count_start(&s) == 0);
    CHECK(gpt2_writer_start_timed(f, MANY, 0u, &p, &tmp, UINT64_C(1) << 30, &w) == BUILD_OK && gpt2_writer_set_time_order(w) == BUILD_OK &&
          gpt2_writer_set_values(w, &cs) == BUILD_OK);
    for (size_t i = 0u; i < MANY; i++) { /* the first and the last number of each block's column: so its numbers need all 32 bits */
        const uint64_t ends = i % VALUES_FRAME == 0u ? UINT64_C(1) << 32 | 1u : i % VALUES_FRAME == 1u ? UINT64_MAX : check_rand();
        values[i] = ends | UINT64_C(1) << 32 | 1u;
        mapstats_count_point(&s, &h, i * 977u);
        CHECK(gpt2_writer_push_values(w, i * 977u, START, values[i]) == BUILD_OK);
    }
    mapstats_count_end(&s, &h);
    CHECK(gpt2_writer_finish(w, &h) == BUILD_OK);
    gpt2_writer_free(w);
    CHECK(fclose(f) == 0 && tilefile_verify_path(path, &r) == VERIFY_OK && r.columns == 2u && tilefile_open(path, &tf) == TILEFILE_OK);
    const struct values *const vs = gpt2_values(tf.v2);
    CHECK(vs->blocks[0] == VALUES_PAGE_BLOCKS + 1u && vs->blocks[1] == vs->blocks[0] && vs->data == vs->pages + 8u * VALUES_PAGE);
    CHECK(vs->end - vs->data > UINT64_C(4) * VALUES_PAGE_BLOCKS * (VALUES_BLOCK_BYTES - 64u)); /* two columns, twice */
    for (unsigned order = 0u; order < 2u; order++) {
        struct gpt2_cursor *const c = gpt2_cursor_new(tf.v2);
        struct values_ask q = {.c = c, .order = order};
        for (size_t i = 0u; i < MANY; i += VALUES_BLOCK) {
            const size_t n = MANY - i < VALUES_BLOCK ? MANY - i : VALUES_BLOCK;
            CHECK(values_read(&q, 3u, i, n, got) == 0 && memcmp(got, values + i, n * sizeof *got) == 0);
        }
        values_done(&q);
        gpt2_cursor_free(c);
    }
    /* And of nearly all points at once, without a cache, with one that is too small, and with one that is large enough: how many have an a in a range, and what is the sum of their b? */
    const struct number_range some = {1u, 3000000000u}; /* so in each block there is one: its first point */
    const struct conditions where = {.n = 1u, .at = {{.column = &vs->columns.c[0], .ranges = 1u, .first = 0u}}, .range = (struct number_range *)&some};
    const struct wm_run nearly_all = {.pos = 5u, .n = MANY - 9u, .prefix = 0u};
    struct values_entry want = {.least = UINT32_MAX};
    uint64_t have = 0u, bytes = 0u;
    for (size_t i = nearly_all.pos; i < nearly_all.pos + nearly_all.n; i++) {
        const uint32_t a = (uint32_t)(values[i] >> 32), b = (uint32_t)values[i];
        if (a < some.lo || a > some.hi)
            continue;
        have++;
        want.sum += b;
        want.least = b < want.least ? b : want.least;
        want.most = b > want.most ? b : want.most;
    }
    for (unsigned turn = 0u; turn < 8u; turn++) {
        struct blkcache *const cache = turn < 4u ? NULL : blkcache_new(turn < 6u ? 1u : 64u);
        tilefile_set_cache(&tf, cache);
        for (int again = 0; again < 2; again++) {
            struct gpt2_cursor *const c = gpt2_cursor_new(tf.v2);
            uint64_t points = 0u, with = 0u, sum = 0u, left = UINT64_MAX;
            uint32_t least = UINT32_MAX, most = 0u;
            struct values_ask q = {.c = c, .order = turn % 2u, .where = &where, .of = &vs->columns.c[1], .sums = {&points, &with, &sum, &least, &most}, .left = &left};
            struct tilefile_explain told;
            tilefile_explain_reset();
            CHECK(values_add(&q, &nearly_all, 1u) == 0);
            tilefile_explain_get(&told);
            CHECK(points == have && with == have && sum == want.sum && least == want.least && most == want.most);
            /* 171 blocks of each column, of which 7 fit into one read, and 2 pages: the first block is read alone, and the last one, which lies far from the others. */
            CHECK(told.chunk_reads >= 4u * (unsigned)!again && told.chunk_reads <= 2u * (2u + 1u + 25u + 1u));
            bytes += turn < 2u && again == 0 ? told.bytes_crc : 0u;
            values_done(&q);
            gpt2_cursor_free(c);
        }
        tilefile_set_cache(&tf, NULL);
        blkcache_free(cache);
    }
    CHECK_EQ_U64(vs->end - vs->pages, bytes); /* nothing was read twice, or in vain */
    /* The first rows of a list with a condition that a point in each frame meets. Whoever looks for the next ones looks at 64 blocks of a at most, and once, however many times rows are
     * read; for the rows themselves some 8 blocks of a, a again and b are enough, and as many of the points. */
    const struct measure low_a = {.box = &route_world, .where = "a:0..2999999999"};
    struct next_a next = {.values = values, .n = MANY, .lo = 1u, .hi = 3000000000u};
    const struct measure_list list = {.values = 1, .limit = 20000u, .row = row_with_a, .ctx = &next};
    struct tilefile_explain told;
    uint64_t given = 0u;
    char why[256];
    tilefile_explain_reset();
    CHECK(measure_rows(&tf, NULL, &low_a, &list, &given, why, sizeof why) == AREA_OK && given == 20000u && next.wrong == 0u && next.at > 20000u);
    tilefile_explain_get(&told);
    CHECK(told.bytes_crc > 64u * 16384u && told.bytes_crc < (64u + 4u * 14u) * VALUES_BLOCK_BYTES);
    /* The last point but two has a number that hardly another one has. Each block of a is looked at once until it is found. */
    struct next_a rare = {.values = values, .n = MANY, .lo = (uint32_t)(values[MANY - 3u] >> 32), .hi = (uint32_t)(values[MANY - 3u] >> 32)};
    char text[32];
    size_t have_it = 0u;
    snprintf(text, sizeof text, "a:%" PRIu32, rare.lo - 1u); /* 1 stands for 0 */
    for (size_t at; (at = find_a(&rare)) < MANY; rare.at = at + 1u)
        have_it++;
    rare.at = 0u;
    const struct measure one_a = {.box = &route_world, .where = text};
    const struct measure_list all_of_them = {.values = 1, .limit = 20000u, .row = row_with_a, .ctx = &rare};
    tilefile_explain_reset();
    CHECK(measure_rows(&tf, NULL, &one_a, &all_of_them, &given, why, sizeof why) == AREA_OK && given == have_it && have_it > 0u && have_it < 9u && rare.wrong == 0u && find_a(&rare) == MANY);
    tilefile_explain_get(&told);
    CHECK(told.bytes_crc > 170u * 16384u && told.bytes_crc < (171u + 4u * (unsigned)have_it) * VALUES_BLOCK_BYTES);
    tilefile_close(&tf);
    free(values);
    unlink(path);
}

/* The writer of values is told how many blocks there will be, and at the end what all points' numbers add up to. */
static void the_writer_counts(void)
{
    static const uint64_t three[VALUES_BLOCK + 1u] = {3u, 3u};
    static const struct {
        uint64_t blocks[2]; /* so many are promised by place and by time; */
        size_t points[5];   /* these come, 0: no more */
        uint64_t sum;
        enum build_status end;
    } turns[] = {{{2u, 1u}, {1u, 1u, 2u}, 6u, BUILD_OK},          {{2u, 0u}, {1u, 1u}, 6u, BUILD_OK},          {{2u, 1u}, {2u, 2u, 2u}, 12u, BUILD_TEMP_ERROR},
                 {{2u, 1u}, {2u, 2u, 2u}, 6u, BUILD_TEMP_ERROR}, {{2u, 0u}, {2u, 2u}, 6u, BUILD_TEMP_ERROR}, {{2u, 1u}, {1u, 1u}, 6u, BUILD_WRITE_ERROR},
                 {{2u, 0u}, {2u}, 6u, BUILD_WRITE_ERROR}};
    struct columns cs = {.n = 1u, .c = {{.name = "a", .most = 9u}}};
    CHECK(columns_lay_out(&cs) == 4u);
    for (size_t t = 0u; t < sizeof turns / sizeof *turns; t++) {
        FILE *const f = tmpfile();
        struct lanes *l = NULL;
        uint64_t size = 0u;
        uint32_t crc = 0u;
        CHECK(f != NULL && lanes_begin(f, 0u, &cs, turns[t].blocks, &l) == BUILD_OK);
        for (size_t b = 0u; turns[t].points[b] != 0u; b++)
            CHECK(lanes_block(l, three, turns[t].points[b]) == BUILD_OK);
        if (turns[t].end == BUILD_OK) /* all have come */
            CHECK(lanes_block(l, three, 1u) == BUILD_WRITE_ERROR);
        else if (turns[t].end == BUILD_WRITE_ERROR)
            CHECK(lanes_block(l, three, 0u) == BUILD_WRITE_ERROR && lanes_block(l, three, VALUES_BLOCK + 1u) == BUILD_WRITE_ERROR);
        errno = 0;
        const enum build_status st = lanes_end(l, turns[t].sum, &size, &crc);
        CHECK(st == turns[t].end && (st != BUILD_TEMP_ERROR || errno == EIO));
        errno = EDOM;
        lanes_free(l);
        CHECK(errno == EDOM);
        fclose(f);
    }
}

/* Whether the sums of so many points fit into 64 bits, whichever of its numbers each one has: the format's own two conditions. */
static void sums_that_fit(void)
{
    unsigned fit = 0u, not = 0u, by_numbers = 0u;
    for (unsigned round = 0u; round < 40000u; round++) {
        struct columns cs = {.n = 1u + (uint32_t)below(3u)};
        const unsigned tight = (unsigned)below(cs.n);
        uint64_t most_points = UINT64_MAX;
        for (uint32_t i = 0u; i < cs.n; i++) {
            struct column *const c = &cs.c[i];
            c->most = i == tight ? 1u + (uint32_t)(check_rand() >> (32u + below(32u))) : 1u + (uint32_t)below(9u);
            c->most = c->most == 0u ? UINT32_MAX : c->most;
            c->lowest = i == tight ? (int64_t)(check_rand() >> (2u + below(62u))) * (below(2u) != 0u ? 1 : -1) : (int64_t)below(9u) - 4;
            if (i == tight && below(8u) == 0u)
                c->lowest = below(2u) != 0u ? INT64_C(1) << 62 : -(INT64_C(1) << 62);
            if (i == tight && below(4u) == 0u) { /* as far below 0 as above: then it is how many numbers there are that says how many points can have them */
                c->most |= 1u;
                c->lowest = -(int64_t)(c->most / 2u);
            }
            const whole low = c->lowest, high = low + c->most - 1;
            const wide far = (wide)(-low > high ? -low : high), by_far = far != 0u ? (((wide)1 << 63) - 1u) / far : UINT64_MAX, by_most = UINT64_MAX / c->most;
            const uint64_t mine = by_far < by_most ? (uint64_t)by_far : (uint64_t)by_most;
            by_numbers += by_most < by_far;
            most_points = mine < most_points ? mine : most_points;
        }
        const uint64_t some[] = {most_points, most_points + 1u, most_points - 1u, below(most_points) + 1u, UINT64_MAX, 1u};
        for (size_t i = 0u; i < sizeof some / sizeof *some; i++) {
            const int want = some[i] <= most_points;
            CHECK((columns_sums_fit(&cs, some[i]) != 0) == want);
            fit += want != 0;
            not += want == 0;
        }
    }
    CHECK(fit > 9999u && not > 9999u && by_numbers > 999u);
}

static void the_writer_refuses(void)
{
    make_columns(9u);
    make_rows(9u, 60u, 0);
    FILE *f = tmpfile();
    CHECK(f != NULL);
    size_t pair = 1u;
    while (pair < ROWS && (rows[pair].code != rows[pair - 1u].code || rows[pair].when != rows[pair - 1u].when || rows[pair].values == rows[pair - 1u].values))
        pair++;
    CHECK(pair < ROWS);
    struct row was = rows[pair]; /* two points with the same place and time, in the other order of their values */
    rows[pair] = rows[pair - 1u];
    rows[pair - 1u] = was;
    CHECK(write_rows(f, 60u, 0, 0, 0u) == BUILD_WRITE_ERROR);
    rows[pair - 1u] = rows[pair];
    rows[pair] = was;
    CHECK(fseeko(f, 0, SEEK_SET) == 0 && write_rows(f, 60u, 0, 0, 0u) == BUILD_OK);
    const uint64_t values = rows[ROWS - 1u].values;
    rows[ROWS - 1u].values = (values & ~(UINT64_C(0xFF) << 32)) | UINT64_C(10) << 32 | UINT64_C(0x7FF) << 40; /* a tenth name, of nine; and a speed above 102.2 */
    CHECK(fseeko(f, 0, SEEK_SET) == 0 && write_rows(f, 60u, 0, 0, 0u) == BUILD_BAD_VALUE);
    rows[ROWS - 1u].values = values;
    fclose(f);
}

/* ---- From .pts files */

enum { PARTS = 4, ANCHOR = 17 };

/* How files are made. */
struct way {
    uint32_t types, step;
    int by_time, seconds;
    size_t parts, chunk;
    int grid; /* steps from ANCHOR on, and dense tiles as usual; 2: and each file has the points of a time of its own */
};

struct part {
    FILE *f;
    const unsigned char *names[NAMES]; /* the file's names, in an order of its own */
    struct pts_head h;
    struct columns columns; /* read again from the file */
};

/* Which file has a row. */
static size_t part_of(const struct way *w, size_t row)
{
    if (w->grid != 2)
        return (size_t)(rows[row].code * 31u + (uint64_t)rows[row].ts + (rows[row].values >> 40) % 7u) % w->parts;
    const int64_t from = START - ANCHOR, length = 7200 / (int64_t)w->parts;
    const int64_t step = (rows[row].ts - ANCHOR) / w->step, one = (rows[row].ts - ANCHOR - from) / length;
    /* whole steps: the one that a border lies in belongs to the earlier file */
    return one > 0 && (from + one * length) / w->step == step && (from + one * length) % w->step != 0 ? (size_t)one - 1u : (size_t)one;
}

/* Columns and rows, where each file lacks other names. */
static void make_way(const struct way *w)
{
    make_columns(w->types);
    columns.n = w->seconds == TRACKS ? 4u : 3u;
    make_rows(w->types, w->step, w->seconds);
    for (size_t i = 0u; i < ROWS; i++) {
        struct row *const r = &rows[i];
        if (r->v[TYPE] == NONE)
            continue;
        while ((size_t)r->v[TYPE] % (w->parts + 1u) == part_of(w, i))
            r->v[TYPE] = (r->v[TYPE] + 1) % w->types;
        r->values = packed(r->v);
    }
    qsort(rows, ROWS, sizeof *rows, by_place);
}

static void close_parts(struct part *parts, size_t n)
{
    for (size_t p = 0u; p < n; p++) {
        columns_free(&parts[p].columns);
        fclose(parts[p].f);
    }
}

/* Spreads the rows over some files. Each has the names that its points need, and some others. */
static int write_parts(struct part *parts, const struct way *w)
{
    const size_t n = w->parts;
    static uint32_t turn[ROWS];
    static unsigned char room[PTS_HEAD];
    const uint32_t types = columns.c[TYPE].names;
    for (uint32_t i = 0u; i < ROWS; i++) {
        const uint32_t k = (uint32_t)below(i + 1u);
        turn[i] = turn[k];
        turn[k] = i;
    }
    for (size_t p = 0u; p < n; p++) {
        struct part *const part = &parts[p];
        uint32_t mine[NAMES + 1u] = {0u}, order[NAMES];
        unsigned char needs[NAMES + 1u] = {0u};
        struct columns cs = columns;
        for (uint32_t i = 0u; i < ROWS; i++)
            needs[rows[i].v[TYPE] == NONE ? 0 : rows[i].v[TYPE] + 1] |= part_of(w, i) == p;
        cs.c[TYPE].name_at = part->names;
        cs.c[TYPE].names = 0u;
        for (uint32_t i = 0u; i < types; i++) {
            const uint32_t k = (uint32_t)below(i + 1u);
            order[i] = order[k];
            order[k] = i;
        }
        for (uint32_t i = 0u; i < types; i++) {
            if (needs[order[i] + 1u] == 0u && order[i] % n != p && below(3u) != 0u)
                continue;
            part->names[cs.c[TYPE].names++] = columns.c[TYPE].name_at[order[i]];
            mine[order[i] + 1u] = cs.c[TYPE].names;
        }
        part->h = (struct pts_head){.points = 0u};
        part->f = tmpfile();
        if (part->f == NULL || fwrite(room, 1u, sizeof room, part->f) != sizeof room)
            return -1;
        for (size_t i = 0u; i < ROWS; i++) {
            const struct row *const r = &rows[turn[i]];
            unsigned char rec[PTS_RECORD];
            const int64_t v[4] = {r->v[SPEED], r->v[TYPE] == NONE ? NONE : (int64_t)mine[r->v[TYPE] + 1] - 1, r->v[REACH], r->v[STATE]};
            const uint64_t word[3] = {r->code, (uint64_t)r->ts, packed(v)};
            if (part_of(w, turn[i]) != p)
                continue;
            for (unsigned b = 0u; b < sizeof rec; b++)
                rec[b] = (unsigned char)(word[b / 8u] >> 8u * (b % 8u));
            if (fwrite(rec, 1u, sizeof rec, part->f) != sizeof rec)
                return -1;
            part->h.first = part->h.points == 0u || r->ts < part->h.first ? r->ts : part->h.first;
            part->h.last = part->h.points == 0u || r->ts > part->h.last ? r->ts : part->h.last;
            part->h.points++;
        }
        if (pts_finish(part->f, &part->h, &cs) != 0 || fflush(part->f) != 0 || pts_read_columns(fileno(part->f), &part->h, &part->columns) != 0)
            return -1;
        rewind(part->f);
    }
    return 0;
}

static enum build_status build_parts(struct part *parts, size_t n, FILE *out, const struct way *w, int64_t later)
{
    const struct build_finish_opts opts = {.format = BUILD_FORMAT_V2, .pyr_thresh = w->grid ? 0u : GPT2_MIN_PYR_THRESH, .time_step = w->step, .open_tmp = temporary,
                                           .by_time = w->by_time, .seconds = w->seconds, .has_grid = w->grid != 0, .grid_anchor = ANCHOR, .tracks = w->seconds == TRACKS ? TYPE + 1u : 0u};
    const struct columns *each[PARTS];
    struct columns all;
    struct columns_map map[PARTS] = {{{0}}};
    size_t wrong = 0u, used = 0u;
    int64_t first = INT64_MAX, last = INT64_MIN;
    struct build_header h;
    for (size_t p = 0u; p < n; p++) {
        each[p] = &parts[p].columns;
        first = parts[p].h.first < first ? parts[p].h.first : first;
        last = parts[p].h.last > last ? parts[p].h.last : last;
    }
    FILE *const runs = tmpfile();
    struct build *const b = runs != NULL ? build_start(w->chunk, runs) : NULL;
    if (b == NULL || columns_join(each, n, &all, map, &wrong) != 0)
        return BUILD_NO_MEMORY;
    enum build_status st = build_set_values(b, &all, first + later, last, &opts);
    for (size_t p = 0u; st == BUILD_OK && p < n; p++)
        st = build_add_values(b, parts[p].f, PTS_HEAD + parts[p].h.points * PTS_RECORD + parts[p].h.list, &parts[p].columns, &map[p]);
    if (st == BUILD_OK)
        st = build_finish_opts(b, out, &opts, &h, &used);
    build_free(b);
    fclose(runs);
    for (size_t p = 0u; p < n; p++) {
        columns_map_free(&map[p]);
        rewind(parts[p].f);
    }
    columns_free(&all);
    return st;
}

/* A file's second time, and its last one but one: these are the times of other points than its first and last. */
static int inner_times(struct part *part, int64_t *second, int64_t *last_but_one)
{
    unsigned char record[PTS_RECORD];
    *second = INT64_MAX;
    *last_but_one = INT64_MIN;
    if (fseeko(part->f, PTS_HEAD, SEEK_SET) != 0)
        return -1;
    for (uint64_t i = 0u; i < part->h.points; i++) {
        if (fread(record, 1u, sizeof record, part->f) != sizeof record)
            return -1;
        const int64_t t = (int64_t)((uint64_t)load32(record + 8) | (uint64_t)load32(record + 12) << 32);
        *second = t > part->h.first && t < *second ? t : *second;
        *last_but_one = t < part->h.last && t > *last_but_one ? t : *last_but_one;
    }
    return *second <= *last_but_one ? 0 : -1;
}

static void built_from_several_files(void)
{
    static const struct way ways[] = {{9u, 60u, 0, 0, 1u, 100000u, 0}, {70u, 60u, 1, 0, 3u, 5000u, 0}, {70u, 1800u, 0, 1, 4u, 1000u, 0}, {33u, 7200u, 1, 1, 2u, 25000u, 0}, {33u, 60u, 1, TRACKS, 3u, 20000u, 0}};
    for (size_t w = 0u; w < sizeof ways / sizeof *ways; w++) {
        static struct part parts[PARTS];
        FILE *const want = tmpfile(), *const got = tmpfile();
        CHECK(want != NULL && got != NULL);
        make_way(&ways[w]);
        CHECK(write_rows(want, ways[w].step, ways[w].by_time, ways[w].seconds, 0u) == BUILD_OK && write_parts(parts, &ways[w]) == 0);
        CHECK(build_parts(parts, ways[w].parts, got, &ways[w], 0) == BUILD_OK);
        CHECK(fseeko(want, 0, SEEK_END) == 0 && fseeko(got, 0, SEEK_END) == 0 && ftello(want) == ftello(got) && ftello(want) > 100000);
        rewind(want);
        rewind(got);
        for (int c = 0; c != EOF;) {
            c = getc(want);
            CHECK(c == getc(got));
        }
        /* A head whose first time isn't there, and one that a point is before. */
        for (int64_t later = -1; later <= 1; later += 2)
            CHECK(fseeko(got, 0, SEEK_SET) == 0 && build_parts(parts, ways[w].parts, got, &ways[w], later) == BUILD_BAD_TIME);
        /* Another file has come into its place since its names were read, with as many points and a list of the same length. */
        const off_t list = (off_t)(PTS_HEAD + parts[0].h.points * PTS_RECORD);
        for (int turn = 0; turn < 8; turn++) { /* one byte of its checksum is another one, and then right again */
            const int byte = turn / 2, back = turn % 2;
            CHECK(fseeko(parts[0].f, list + byte, SEEK_SET) == 0 && putc(parts[0].columns.bytes[byte] ^ (back ? 0 : 1), parts[0].f) != EOF && fflush(parts[0].f) == 0);
            rewind(parts[0].f);
            CHECK(fseeko(got, 0, SEEK_SET) == 0 && build_parts(parts, ways[w].parts, got, &ways[w], 0) == (back ? BUILD_OK : BUILD_READ_ERROR));
        }
        /* Since they were read, the head of one file promises other times than its points have: one before the first, or that of a later point; the same at the end; and the right ones. */
        for (size_t p = 0u; p < ways[w].parts; p++) {
            unsigned char head[PTS_HEAD];
            int64_t second, last_but_one;
            CHECK(inner_times(&parts[p], &second, &last_but_one) == 0);
            for (unsigned lie = 0u; lie < 5u; lie++) {
                struct pts_head h = parts[p].h;
                h.first = lie == 0u ? h.first - 1 : lie == 1u ? second : h.first;
                h.last = lie == 2u ? last_but_one : lie == 3u ? h.last + 1 : h.last;
                pts_encode_head(&h, head);
                CHECK(fseeko(parts[p].f, 0, SEEK_SET) == 0 && fwrite(head, 1u, sizeof head, parts[p].f) == sizeof head && fflush(parts[p].f) == 0);
                rewind(parts[p].f);
                CHECK(fseeko(got, 0, SEEK_SET) == 0 && build_parts(parts, ways[w].parts, got, &ways[w], 0) == (lie < 4u ? BUILD_BAD_TIME : BUILD_OK));
            }
        }
        /* A point with a name that its file doesn't have. */
        const int64_t beyond[4] = {NONE, (int64_t)parts[0].columns.c[TYPE].names, NONE, NONE};
        const off_t at = (off_t)(PTS_HEAD + below(parts[0].h.points) * PTS_RECORD + 16u);
        CHECK(fseeko(parts[0].f, at, SEEK_SET) == 0);
        for (unsigned b = 0u; b < 8u; b++)
            CHECK(putc((int)(packed(beyond) >> 8u * b & 0xFFu), parts[0].f) != EOF);
        CHECK(fflush(parts[0].f) == 0);
        rewind(parts[0].f);
        CHECK(fseeko(got, 0, SEEK_SET) == 0 && build_parts(parts, ways[w].parts, got, &ways[w], 0) == BUILD_BAD_VALUE);
        /* As from a pipe: what the numbers mean stands at the end, so it is refused at the beginning. */
        FILE *const runs = tmpfile();
        struct build *const b = runs != NULL ? build_start(1000u, runs) : NULL;
        CHECK(b != NULL && build_add(b, parts[0].f) == BUILD_VALUES_NEED_FILE);
        build_free(b);
        fclose(runs);
        close_parts(parts, ways[w].parts);
        fclose(want);
        fclose(got);
    }
}

/* ---- Merged, and in a manifest */

/* The rows' times as a file with this grid knows them, and their order in it. again: it is made from a file that has only the steps' beginnings. */
static void on_grid(int64_t anchor, uint32_t step, int seconds, int again)
{
    for (size_t i = 0u; i < ROWS; i++) {
        const int64_t t = again ? rows[i].when : rows[i].ts;
        rows[i].when = seconds ? rows[i].ts : t - (t - anchor) % step;
    }
    qsort(rows, ROWS, sizeof *rows, by_place);
}

static int build_file(const char *path, struct part *parts, size_t n, const struct way *w)
{
    FILE *const f = fopen(path, "w+b");
    const enum build_status st = f != NULL ? build_parts(parts, n, f, w, 0) : BUILD_WRITE_ERROR;
    return f == NULL || fclose(f) != 0 || st != BUILD_OK ? -1 : 0;
}

static int same_bytes(const char *a, const char *b)
{
    FILE *const f = fopen(a, "rb"), *const g = fopen(b, "rb");
    int same = f != NULL && g != NULL;
    for (int c = 0; same && c != EOF;) {
        c = getc(f);
        same = c == getc(g);
    }
    if (f != NULL)
        fclose(f);
    if (g != NULL)
        fclose(g);
    return same;
}

/* Whether a file has the rows for which `mine` says `me` (or all), in the order of rows[], with these places, times and values. `map`: how its names become those of all. */
static int has_rows(const struct tilefile *tf, const struct columns_map *map, const unsigned char *mine, uint32_t me)
{
    static int64_t when[FOR64_SUPER];
    static uint64_t got[FOR64_SUPER];
    const struct values *const vs = gpt2_values(tf->v2);
    struct gpt2_cursor *const c = gpt2_cursor_new(tf->v2);
    struct wm_cursor *const wc = wm_cursor_new(tilefile_wm(tf));
    struct wm_time_filter all;
    struct values_ask q = {.c = c};
    const struct column *who = NULL;
    int same = vs != NULL && c != NULL && wc != NULL && (gpt2_tracks(tf->v2, &who) != NULL) == (columns.n == 4u);
    size_t r = 0u;
    if (same)
        wm_make_filter(wm_get_params(tilefile_wm(tf)), INT64_MIN, INT64_MAX, &all);
    for (uint64_t from = 0u; same && from < tf->header.count; from += FOR64_SUPER) {
        const size_t n = tf->header.count - from < FOR64_SUPER ? (size_t)(tf->header.count - from) : FOR64_SUPER;
        same = values_read(&q, (1u << columns.n) - 1u, from, n, got) == 0 && wm_times(wc, from, from + n, &all, 1, when) == 0;
        for (size_t i = 0u; same && i < n; i++, r++) {
            uint64_t code = 0u;
            while (r < ROWS && mine != NULL && mine[r] != me)
                r++;
            same = r < ROWS && gpt2_read_code(c, from + i, &code) == 0 && (map == NULL || columns_translate(&vs->columns, map, &got[i]) == 0) &&
                   code == rows[r].code && when[i] == rows[r].when && got[i] == rows[r].values;
        }
    }
    while (r < ROWS && mine != NULL && mine[r] != me)
        r++;
    values_done(&q);
    wm_cursor_free(wc);
    gpt2_cursor_free(c);
    return same && r == ROWS;
}

/* The columns are those of the rows, with all names in the order of their bytes. */
static int all_names(const struct columns *cs)
{
    int same = cs->n == columns.n && columns_alike(cs, &columns) && cs->c[TYPE].names == columns.c[TYPE].names;
    for (uint32_t i = 1u; same && i <= columns.c[TYPE].names; i++) {
        size_t a = 0u, b = 0u;
        const char *const x = column_text(&cs->c[TYPE], i, &a), *const y = column_text(&columns.c[TYPE], i, &b);
        same = a == b && memcmp(x, y, a) == 0;
    }
    return same;
}

/* `gpstiles merge` of files into one; says why if it doesn't work. */
static int merged(const char *const *in, size_t n, const char *out, const struct manifest_merge_opts *opts)
{
    uint64_t points = 0u, bytes = 0u;
    char err[256] = "";
    if (manifest_cmd_merge_to_gpt2(in, n, out, opts, &points, &bytes, err, sizeof err) == 0 && points == ROWS)
        return 1;
    printf("  merged %" PRIu64 " points: %s\n", points, err);
    return 0;
}

static int verified(const char *path)
{
    struct verify_result r = {.status = VERIFY_OK};
    if (tilefile_verify_path(path, &r) == VERIFY_OK)
        return 1;
    printf("  %s: %s: %s\n", path, r.section, r.message);
    return 0;
}

static void merged_from_several_files(void)
{
    static const struct way ways[] = {{70u, 60u, 0, 0, 3u, 100000u, 1}, {9u, 1800u, 1, 1, 4u, 100000u, 1}, {33u, 60u, 1, 0, 2u, 100000u, 1}, {70u, 600u, 0, 1, 4u, 100000u, 1}, {33u, 60u, 0, TRACKS, 3u, 100000u, 1}};
    char dir[] = "/tmp/gpstiles_ut_values_XXXXXX", path[PARTS + 2][64], err[256];
    CHECK(mkdtemp(dir) != NULL);
    for (size_t i = 0u; i < PARTS + 2; i++)
        snprintf(path[i], sizeof path[i], "%s/%zu.gpt2", dir, i);
    const char *const in[PARTS] = {path[0], path[1], path[2], path[3]}, *const all = path[PARTS], *const out = path[PARTS + 1];
    for (size_t k = 0u; k < sizeof ways / sizeof *ways; k++) {
        const struct way *const w = &ways[k];
        static struct part parts[PARTS];
        struct tilefile tf;
        uint64_t points = 0u, bytes = 0u;
        make_way(w);
        CHECK(write_parts(parts, w) == 0);
        for (size_t p = 0u; p < w->parts; p++)
            CHECK(build_file(path[p], &parts[p], 1u, w) == 0);
        /* Files without tracks become one that has them, if they know the seconds. One of them may have tracks already. */
        struct way with = *w;
        with.seconds = TRACKS;
        struct manifest_merge_opts add = {.has_grid = 1, .grid_anchor = ANCHOR, .grid_step = w->step, .by_time = w->by_time, .tracks = "type"};
        CHECK(build_file(all, parts, w->parts, &with) == 0 && (w->seconds == TIME_STEPS || build_file(path[0], &parts[0], 1u, &with) == 0));
        CHECK((manifest_cmd_merge_to_gpt2(in, w->parts, out, &add, &points, &bytes, err, sizeof err) == 0) == (w->seconds != TIME_STEPS));
        CHECK(w->seconds != TIME_STEPS ? same_bytes(all, out) : strcmp(err, "--tracks needs the points' seconds: build the files with --seconds") == 0);
        for (unsigned i = 0u; i < 3u; i++) {
            static const char *const no[] = {"speed", "typ", ""};
            char want[100];
            add.tracks = no[i];
            snprintf(want, sizeof want, "--tracks: the points have no column of names '%s'", no[i]);
            CHECK(manifest_cmd_merge_to_gpt2(in, w->parts, out, &add, &points, &bytes, err, sizeof err) != 0 && strcmp(err, want) == 0);
        }
        /* One file with tracks and others without: without the option the result has none. */
        CHECK(build_file(all, parts, w->parts, w) == 0);
        if (w->seconds == SECONDS) {
            add.tracks = NULL;
            CHECK(merged(in, w->parts, out, &add) && same_bytes(all, out) && build_file(path[0], &parts[0], 1u, w) == 0);
        }
        close_parts(parts, w->parts);
        /* The same grid: the bytes that build gives, also with little memory. */
        struct manifest_merge_opts opts = {.has_grid = 1, .grid_anchor = ANCHOR, .grid_step = w->step, .by_time = w->by_time};
        for (int little = 0; little < 2; little++) {
            opts.mem_bytes = little ? UINT64_C(1) << 20 : 0u;
            CHECK(merged(in, w->parts, out, &opts) && same_bytes(all, out));
        }
        /* Steps that begin elsewhere, and shorter ones. */
        for (unsigned turn = 0u; turn < 3u; turn++) {
            opts.grid_anchor = turn == 0u ? ANCHOR + 7 : START - 13; /* 65,536 short steps from there on hold all rows */
            opts.grid_step = turn == 0u ? w->step : w->step / (turn + 1u);
            on_grid(ANCHOR, w->step, w->seconds, 0);
            on_grid(opts.grid_anchor, opts.grid_step, w->seconds, 1);
            CHECK(merged(in, w->parts, out, &opts) && verified(out) && tilefile_open(out, &tf) == TILEFILE_OK);
            const int right = has_rows(&tf, NULL, NULL, 0u) && all_names(&gpt2_values(tf.v2)->columns);
            tilefile_close(&tf);
            CHECK(right);
        }
        /* Longer ones only if the files know the seconds: or else points of several steps become points of one, and their order isn't that of their values. */
        opts.grid_anchor = ANCHOR;
        opts.grid_step = 2u * w->step;
        CHECK((manifest_cmd_merge_to_gpt2(in, w->parts, out, &opts, &points, &bytes, err, sizeof err) == 0) == (w->seconds != TIME_STEPS));
        if (w->seconds) {
            on_grid(ANCHOR, 2u * w->step, 1, 0);
            CHECK(verified(out) && tilefile_open(out, &tf) == TILEFILE_OK);
            const int right = has_rows(&tf, NULL, NULL, 0u);
            tilefile_close(&tf);
            CHECK(right);
        } else {
            char want[200];
            snprintf(want, sizeof want, "points with values can't get a longer time step than the %u s they have: build them again from their .pts files", (unsigned)w->step);
            CHECK(strcmp(err, want) == 0);
        }
    }
    rm_tree_shallow(dir);
}

/* A manifest's segments have their own names; it says how they become those of all. */
static int right_segments(const char *man, const unsigned char *mine, uint32_t n, int with_rollup)
{
    struct manifest *m = NULL;
    char err[256];
    if (manifest_open(man, NULL, &m, err, sizeof err) != 0) {
        printf("  %s\n", err);
        return 0;
    }
    uint32_t covered = 0u;
    const struct manifest_seg *const rollup = manifest_rollup(m, &covered);
    int right = m->seg_count == n && all_names(&m->columns) && (rollup != NULL) == with_rollup && (rollup == NULL || (covered == n && gpt2_values(rollup->tf.v2) == NULL));
    for (uint32_t i = 0u; right && i < n; i++)
        right = has_rows(&m->segs[i].tf, &m->names[i], mine, i);
    manifest_close(m);
    return right;
}

static size_t files_in(const char *dir)
{
    size_t n = 0u;
    DIR *const d = opendir(dir);
    while (d != NULL && readdir(d) != NULL)
        n++;
    if (d != NULL)
        closedir(d);
    return n;
}

/* A few points in one step, each with the first name of its file, or without values. */
static int few_points(const char *path, struct columns *cs, uint32_t step, int64_t at)
{
    FILE *const f = fopen(path, "w+b");
    const struct wm_tmp_factory tmp = {.open = temporary};
    struct wm_params p;
    struct mapstats_count s;
    struct build_header h = {0};
    struct gpt2_writer *w = NULL;
    int64_t slot = 0, epoch = 0;
    if (f == NULL || gpt2_compute_epoch_slot(ANCHOR, step, at, &slot, &epoch) != 0 || gpt2_slot_wm_params(ANCHOR, step, slot, at, at, &p) != 0 || mapstats_count_start(&s) != 0)
        return -1;
    enum build_status st = gpt2_writer_start_timed(f, 5u, 0u, &p, &tmp, 0u, &w);
    if (st == BUILD_OK)
        gpt2_writer_set_epoch_slot(w, ANCHOR, slot, at);
    if (cs != NULL)
        columns_lay_out(cs);
    if (st == BUILD_OK && cs != NULL)
        st = gpt2_writer_set_values(w, cs);
    for (uint64_t i = 0u; st == BUILD_OK && i < 5u; i++) {
        mapstats_count_point(&s, &h, i);
        st = cs != NULL ? gpt2_writer_push_values(w, i, at, UINT64_C(1) << cs->c[TYPE].shift) : gpt2_writer_push_timed(w, i, at);
    }
    mapstats_count_end(&s, &h);
    if (st == BUILD_OK)
        st = gpt2_writer_finish(w, &h);
    gpt2_writer_free(w);
    return fclose(f) == 0 && st == BUILD_OK ? 0 : -1;
}

/* The rows in the segments of a new manifest: MAN in the folder DIR, made from path[0], path[1], ... in PARTS_DIR, where path[PARTS] is one file with all of them. */
static int make_segments(const struct way *w, char *dir, char *parts_dir, char path[PARTS + 3][64], char man[64])
{
    static struct part parts[PARTS];
    struct manifest_commit_info info;
    char err[256];
    if (mkdtemp(dir) == NULL || mkdtemp(parts_dir) == NULL)
        return -1;
    for (size_t i = 0u; i < PARTS + 3; i++)
        snprintf(path[i], 64u, "%s/%zu.gpt2", parts_dir, i);
    snprintf(man, 64u, "%s/ships.gpsm", dir);
    const char *const in[PARTS] = {path[0], path[1], path[2], path[3]};
    make_way(w);
    on_grid(ANCHOR, w->step, w->seconds, 0);
    int bad = write_parts(parts, w) != 0;
    bad = bad || build_file(path[PARTS], parts, w->parts, w) != 0;
    for (size_t p = 0u; p < w->parts; p++)
        bad = bad || build_file(path[p], &parts[p], 1u, w) != 0;
    close_parts(parts, w->parts);
    return bad || manifest_cmd_add(man, in, 1u, &info, err, sizeof err) != 0 || manifest_cmd_add(man, in + 1, w->parts - 1u, &info, err, sizeof err) != 0 ? -1 : 0;
}

static void segments_with_values(void)
{
    static const struct way ways[] = {{70u, 60u, 1, 0, 4u, 100000u, 2}, {33u, 600u, 0, 1, 3u, 100000u, 2}, {9u, 60u, 0, TRACKS, 3u, 100000u, 2}};
    for (size_t k = 0u; k < sizeof ways / sizeof *ways; k++) {
        const struct way *const w = &ways[k];
        char dir[] = "/tmp/gpstiles_ut_values_XXXXXX", parts_dir[] = "/tmp/gpstiles_ut_values_XXXXXX", path[PARTS + 3][64], man[64], err[256], only[400];
        static unsigned char mine[ROWS];
        struct manifest_commit_info info;
        uint32_t before = 0u;
        const char *const all = path[PARTS], *const other = path[PARTS + 1];
        CHECK(make_segments(w, dir, parts_dir, path, man) == 0);
        for (size_t i = 0u; i < ROWS; i++)
            mine[i] = (unsigned char)part_of(w, i);
        CHECK(right_segments(man, mine, (uint32_t)w->parts, 0));
        const struct manifest_merge_opts opts = {.mem_bytes = 0u};
        CHECK(manifest_cmd_rollup(man, &opts, &info, err, sizeof err) == 0 && right_segments(man, mine, (uint32_t)w->parts, 1));

        /* What doesn't go together is refused before anything is written. */
        const size_t files = files_in(dir);
        const int64_t later = ANCHOR + (START + 9000 - ANCHOR) / w->step * w->step;
        struct columns its[2] = {columns, columns};
        static const unsigned char *const some[2][3] = {{(const unsigned char *)"\1a", (const unsigned char *)"\1b", (const unsigned char *)"\1c"},
                                                        {(const unsigned char *)"\1b", (const unsigned char *)"\1d", (const unsigned char *)"\1e"}};
        for (unsigned i = 0u; i < 4u; i++) {
            struct columns cs = columns;
            if (i == 1u)
                cs.c[SPEED].decimals = 2u;
            else if (i == 2u)
                cs.c[REACH].most--;
            else if (i == 3u)
                cs.n = 2u;
            snprintf(only, sizeof only, "segment %zu has other columns of values than the first: all need the same names, kinds, ranges and decimals in the same order", w->parts + 1u);
            CHECK(few_points(other, i == 0u ? NULL : &cs, w->step, later) == 0);
            CHECK(manifest_cmd_add(man, &(const char *){other}, 1u, &info, err, sizeof err) != 0);
            CHECK(strcmp(err, i == 0u ? "some segments have points with values and others don't: all need the same columns" : only) == 0);
            CHECK(files_in(dir) == files && right_segments(man, mine, (uint32_t)w->parts, 1));
        }
        for (unsigned i = 0u; i < 2u; i++) {
            its[i].c[TYPE].name_at = (const unsigned char **)(uintptr_t)some[i];
            its[i].c[TYPE].names = 3u;
            its[i].c[TYPE].most = 4u;
            CHECK(few_points(path[PARTS + 1 + i], &its[i], w->step, later + w->step * (int64_t)i) == 0);
        }
        snprintf(only, sizeof only, "%s/few.gpsm", dir);
        CHECK(manifest_cmd_add(only, (const char *const[2]){path[PARTS + 1], path[PARTS + 2]}, 2u, &info, err, sizeof err) != 0 &&
              strcmp(err, "column type has more than 4 different names in all segments together") == 0 && files_in(dir) == files);

        /* Joined into one: the bytes that build gives. */
        struct manifest *m = NULL;
        CHECK(manifest_cmd_merge_compact(man, NULL, &opts, &info, &before, err, sizeof err) == 0 && before == w->parts && info.seg_count == 1u);
        memset(mine, 0, sizeof mine);
        CHECK(right_segments(man, mine, 1u, 0) && manifest_open(man, NULL, &m, err, sizeof err) == 0);
        snprintf(only, sizeof only, "%s/%s", dir, m->segs[0].filename);
        manifest_close(m);
        CHECK(same_bytes(only, all));
        rm_tree_shallow(dir);
        rm_tree_shallow(parts_dir);
    }
}

/* ---- Tracks (src/tracks.c) */

/* What a manifest's only segment has: its points type by type, by time, and the seconds. */
static unsigned has_orders(const char *man, char *file, size_t room)
{
    struct manifest *m = NULL;
    char err[256];
    const struct column *who = NULL;
    if (manifest_open(man, NULL, &m, err, sizeof err) != 0)
        return 0u;
    const struct tilefile *const tf = &m->segs[0].tf;
    const unsigned has = m->seg_count != 1u ? 0u : 8u | (gpt2_tracks(tf->v2, &who) != NULL ? 1u : 0u) | (gpt2_time_order_bytes(tf->v2) != 0u ? 2u : 0u) | (wm_get_params(tilefile_wm(tf))->seconds ? 4u : 0u);
    snprintf(file, room, "%.*s/%s", (int)(strrchr(man, '/') - man), man, m->segs[0].filename);
    manifest_close(m);
    return has;
}

/* `merge --compact --tracks`: joins segments, and gives a segment alone in its slot what it lacks. What it has stays. */
static void segments_get_tracks(void)
{
    static const struct way w = {9u, 60u, 0, SECONDS, 3u, 100000u, 2};
    char dir[] = "/tmp/gpstiles_ut_values_XXXXXX", parts_dir[] = "/tmp/gpstiles_ut_values_XXXXXX", path[PARTS + 3][64], man[64], err[256], one[2][400];
    struct manifest_commit_info info;
    uint32_t before = 0u;
    CHECK(make_segments(&w, dir, parts_dir, path, man) == 0);
    struct manifest_merge_opts opts = {.tracks = "type"};
    CHECK(manifest_cmd_merge_compact(man, NULL, &opts, &info, &before, err, sizeof err) == 0 && before == 3u && info.seg_count == 1u);
    CHECK_EQ_U64(8u | 1u | 4u, has_orders(man, one[0], sizeof one[0]));
    /* The same once more changes nothing. */
    CHECK(manifest_cmd_merge_compact(man, NULL, &opts, &info, &before, err, sizeof err) == 0 && has_orders(man, one[1], sizeof one[1]) == (8u | 1u | 4u) && strcmp(one[0], one[1]) == 0);
    /* The order of time comes, and the tracks stay. */
    opts = (struct manifest_merge_opts){.by_time = 1};
    CHECK(manifest_cmd_merge_compact(man, NULL, &opts, &info, &before, err, sizeof err) == 0 && before == 1u);
    CHECK_EQ_U64(8u | 1u | 2u | 4u, has_orders(man, one[1], sizeof one[1]));
    CHECK(verified(one[1]));
    /* Tracks by a category that there isn't. */
    opts = (struct manifest_merge_opts){.tracks = "speed"};
    CHECK(manifest_cmd_merge_compact(man, NULL, &opts, &info, &before, err, sizeof err) != 0 && strcmp(err, "--tracks: the points have no column of names 'speed'") == 0);
    CHECK_EQ_U64(8u | 1u | 2u | 4u, has_orders(man, one[0], sizeof one[0]));
    rm_tree_shallow(dir);
    rm_tree_shallow(parts_dir);
}

static uint32_t type_number(const struct row *r)
{
    return r->v[TYPE] == NONE ? 0u : (uint32_t)r->v[TYPE] + 1u;
}

/* The numbers of two rows, in the order of tracks. */
static int by_type(const void *a, const void *b)
{
    const struct row *const x = rows + *(const uint32_t *)a, *const y = rows + *(const uint32_t *)b;
    if (type_number(x) != type_number(y))
        return type_number(x) < type_number(y) ? -1 : 1;
    return x->when != y->when ? (x->when < y->when ? -1 : 1) : by_place(x, y);
}

static void every_point_type_by_type(void)
{
    static const struct {
        uint32_t types, step;
        int by_time;
    } files[] = {{NAMES, 600u, 0}, {5u, 60u, 1}, {1u, 1u, 0}, {33u, 7200u, 1}};
    static uint32_t order[ROWS];
    static uint64_t read[ROWS];
    for (size_t k = 0u; k < sizeof files / sizeof *files; k++) {
        struct file f;
        make_columns(files[k].types);
        make_rows(files[k].types, files[k].step, SECONDS);
        CHECK(open_file(&f, files[k].step, files[k].by_time, TRACKS, 0u) == 0);
        int64_t first = INT64_MAX;
        for (uint32_t i = 0u; i < ROWS; i++) {
            order[i] = i;
            first = rows[i].when < first ? rows[i].when : first;
        }
        qsort(order, ROWS, sizeof *order, by_type);
        const struct column *who = NULL;
        const struct values *const tracks = gpt2_tracks(f.tf.v2, &who);
        CHECK(tracks != NULL && who == &gpt2_values(f.tf.v2)->columns.c[TYPE] && tracks->columns.n == TRACK_VALUES + 2u);
        struct gpt2_cursor *const c = gpt2_cursor_new(f.tf.v2);
        uint64_t begin[TRACKS_BEGINS + 1u];
        CHECK(c != NULL && gpt2_track_begins(c, 0u, begin) == 0);
        for (uint32_t i = 0u, at = 0u; i <= TRACKS_BEGINS; i++) {
            while (at < ROWS && type_number(&rows[order[at]]) < i)
                at++;
            CHECK_EQ_U64(at, begin[i]);
        }
        for (int round = 0; round < 90; round++) {
            const uint32_t word = (uint32_t)round % 3u, only = word == 0u ? 1u : 1u + (uint32_t)below(3u), from = (uint32_t)below(ROWS);
            const size_t n = 1u + (size_t)below(round < 6 ? ROWS - from : (ROWS - from) / 20u + 1u);
            const uint64_t mask = word == 0u ? UINT32_MAX : word == 1u ? (only & 1u ? ~(uint64_t)UINT32_MAX : 0u) | (only & 2u ? UINT32_MAX : 0u) : (only & 1u ? UINT64_C(0x7FF) << 40 : 0u) | (only & 2u ? UINT32_MAX : 0u);
            struct values_ask q = {.c = c, .order = BY_TRACK};
            CHECK(values_read(&q, only << (word == 0u ? (unsigned)TRACK_SECOND : word == 1u ? (unsigned)TRACK_X : (unsigned)TRACK_VALUES), from, n, read) == 0);
            values_done(&q);
            for (size_t i = 0u; i < n; i++) {
                const struct row *const r = &rows[order[from + i]];
                uint32_t x, y;
                geo_split(r->code, &x, &y);
                CHECK_EQ_U64((word == 0u ? (uint64_t)(r->when - first) + 1u : word == 1u ? (uint64_t)x << 32 | y : r->values) & mask, read[i]);
            }
        }
        gpt2_cursor_free(c);
        close_file(&f);
    }
}

/* ---- Questions about a place and a time (src/measure.c) */

/* On a side of the polygon, or in it: an odd number of its sides pass to the right. */
static int in_polygon(const struct area_polygon *p, uint32_t x, uint32_t y)
{
    int inside = 0;
    for (uint32_t i = 0u; i < p->n; i++) {
        const struct area_xy a = p->v[i], b = p->v[(i + 1u) % p->n];
        const whole side = ((whole)b.x - a.x) * ((whole)y - a.y) - ((whole)b.y - a.y) * ((whole)x - a.x);
        const int beside = (a.x < x && b.x < x) || (a.x > x && b.x > x) || (a.y < y && b.y < y) || (a.y > y && b.y > y);
        if (side == 0 && !beside)
            return 1;
        if ((a.y > y) != (b.y > y))
            inside ^= (side > 0) == (b.y > a.y);
    }
    return inside;
}

/* A box, a polygon or a map tile with some of the places in it, or none; now and then its border goes right through one. */
static void some_place(struct measure *q, struct area_box *box, struct area_polygon *poly)
{
    static const double turn = 6.283185307179586;
    const unsigned form = (unsigned)below(3u);
    uint32_t x, y;
    geo_split(below(8u) == 0u ? check_rand() : rows[below(ROWS)].code, &x, &y);
    if (form == 0u) {
        const uint64_t size = (UINT64_C(1) << 32) >> below(below(3u) == 0u ? 24u : 4u);
        const uint64_t left = below(4u) == 0u ? 0u : below(size), right = below(4u) == 0u ? 0u : below(size), up = below(size), down = below(size);
        *box = (struct area_box){.x0 = left < x ? x - (uint32_t)left : 0u, .y0 = up < y ? y - (uint32_t)up : 0u,
                                 .x1 = right < UINT32_MAX - x ? x + (uint32_t)right : UINT32_MAX, .y1 = down < UINT32_MAX - y ? y + (uint32_t)down : UINT32_MAX};
        q->box = box;
        return;
    }
    if (form == 1u) {
        q->zoom = (uint32_t)below(below(4u) == 0u ? 25u : 4u);
        q->x = (uint32_t)((uint64_t)x >> (32u - q->zoom));
        q->y = (uint32_t)((uint64_t)y >> (32u - q->zoom));
        return;
    }
    poly->n = 3u;
    int wide_enough = 0;
    if (below(3u) == 0u) { /* between three places */
        for (uint32_t i = 0u; i < 3u; i++)
            geo_split(rows[below(ROWS)].code, &poly->v[i].x, &poly->v[i].y);
        wide_enough = area_orient(poly->v[0], poly->v[1], poly->v[2]) != 0;
    }
    if (!wide_enough) { /* a star around the place */
        const double far = (double)((UINT64_C(1) << 30) >> below(8u));
        poly->n = 3u + (uint32_t)below(9u);
        for (uint32_t i = 0u; i < poly->n; i++) {
            const double angle = turn * (i + 0.1 + (double)below(800u) / 1000.0) / poly->n, r = far * (0.2 + (double)below(800u) / 1000.0);
            const double px = x + r * cos(angle), py = y + r * sin(angle);
            poly->v[i] = (struct area_xy){px < 0.0 ? 0u : px > 4294967295.0 ? UINT32_MAX : (uint32_t)px, py < 0.0 ? 0u : py > 4294967295.0 ? UINT32_MAX : (uint32_t)py};
        }
    }
    poly->bounds = (struct area_box){.x0 = UINT32_MAX, .y0 = UINT32_MAX};
    for (uint32_t i = 0u; i < poly->n; i++) {
        poly->bounds.x0 = poly->v[i].x < poly->bounds.x0 ? poly->v[i].x : poly->bounds.x0;
        poly->bounds.x1 = poly->v[i].x > poly->bounds.x1 ? poly->v[i].x : poly->bounds.x1;
        poly->bounds.y0 = poly->v[i].y < poly->bounds.y0 ? poly->v[i].y : poly->bounds.y0;
        poly->bounds.y1 = poly->v[i].y > poly->bounds.y1 ? poly->v[i].y : poly->bounds.y1;
    }
    q->poly = poly;
}

static int in_place(const struct measure *q, uint64_t code, size_t *pixel)
{
    uint32_t x, y;
    geo_split(code, &x, &y);
    *pixel = 0u;
    if (q->box != NULL)
        return x >= q->box->x0 && x <= q->box->x1 && y >= q->box->y0 && y <= q->box->y1;
    if (q->poly != NULL)
        return in_polygon(q->poly, x, y);
    *pixel = (size_t)(y >> (24u - q->zoom) & 255u) * 256u + (x >> (24u - q->zoom) & 255u);
    return (uint64_t)x >> (32u - q->zoom) == q->x && (uint64_t)y >> (32u - q->zoom) == q->y;
}

struct groups {
    uint32_t n;
    uint64_t points[MEASURE_GROUPS], with[MEASURE_GROUPS], sum[MEASURE_GROUPS];
    uint32_t least[MEASURE_GROUPS], most[MEASURE_GROUPS];
};

/* The answer from a look at every row. If `of` is a category, sum is how many different names there are. */
static void from_rows(const struct measure *q, const struct want_column cond[3], int of, int64_t begin, uint32_t groups, struct groups *want)
{
    static uint64_t there[MEASURE_GROUPS][2];
    const int count = of >= 0 && columns.c[of].category, by = q->by == NULL ? -1 : strcmp(q->by, "type") == 0 ? TYPE : STATE;
    memset(there, 0, count ? groups * sizeof *there : 0u);
    want->n = groups;
    memset(want->points, 0, groups * sizeof *want->points);
    memset(want->with, 0, groups * sizeof *want->with);
    memset(want->sum, 0, groups * sizeof *want->sum);
    memset(want->least, 0xFF, groups * sizeof *want->least);
    memset(want->most, 0, groups * sizeof *want->most);
    for (size_t i = 0u; i < ROWS; i++) {
        const struct row *const r = &rows[i];
        size_t group = 0u;
        if (!in_place(q, r->code, &group) || (q->has_time && (r->when < q->t0 || r->when > q->t1)) || !lets(cond, r))
            continue;
        if (by >= 0)
            group = r->v[by] == NONE ? 0u : (size_t)r->v[by] + 1u;
        if (q->every != 0u)
            group = (size_t)((uint64_t)(r->when - begin) / q->every);
        if (group >= groups) {
            fprintf(stderr, "a point in group %zu of %u\n", group, (unsigned)groups);
            return;
        }
        want->points[group]++;
        if (of < 0 || r->v[of] == NONE)
            continue;
        const uint32_t number = (uint32_t)(r->v[of] - columns.c[of].lowest + 1);
        want->with[group]++;
        if (count) {
            want->sum[group] += (there[group][number / 64u] >> number % 64u & 1u) == 0u;
            there[group][number / 64u] |= UINT64_C(1) << number % 64u;
            continue;
        }
        want->sum[group] += number;
        want->least[group] = number < want->least[group] ? number : want->least[group];
        want->most[group] = number > want->most[group] ? number : want->most[group];
    }
}

static int same_groups(const struct measured *got, const struct groups *want, int of)
{
    const size_t n = want->n;
    return got->groups == n && memcmp(got->sums.points, want->points, n * sizeof *want->points) == 0 &&
           (of < 0 ? got->sums.with == NULL
                   : memcmp(got->sums.with, want->with, n * sizeof *want->with) == 0 && memcmp(got->sums.sum, want->sum, n * sizeof *want->sum) == 0 &&
                         (columns.c[of].category || (memcmp(got->sums.least, want->least, n * sizeof *want->least) == 0 && memcmp(got->sums.most, want->most, n * sizeof *want->most) == 0)));
}

/* A listing: each point that comes must be the next one of rows[] that the question means. */
struct listed {
    const struct measure *q;
    const struct want_column *cond;
    size_t at;            /* in rows[] */
    uint64_t rows, stops; /* so many came; after so many the receiver has enough */
    int times, values, wrong, over; /* over: it has said that it has enough */
    int names;                      /* an export's receiver has got the names of its columns */
};

static int is_meant(const struct listed *l, const struct row *r)
{
    size_t pixel;
    return in_place(l->q, r->code, &pixel) && (!l->q->has_time || (r->when >= l->q->t0 && r->when <= l->q->t1)) && lets(l->cond, r);
}

static int next_listed(const struct area_row *row, void *ctx)
{
    struct listed *const l = ctx;
    while (l->at < ROWS && !is_meant(l, &rows[l->at]))
        l->at++;
    if (l->over || l->at == ROWS || geo_code(row->x, row->y) != rows[l->at].code || (l->times && row->time != rows[l->at].when) || (l->values && row->values != rows[l->at].values)) {
        l->wrong = 1;
        return 1;
    }
    l->at++;
    l->over = l->rows == l->stops;
    l->rows += l->over == 0;
    return l->over;
}

/* The rows of tracks: each one that comes must be the next one in by_tracks[] that the question means, and with `every` the first one of its name in a span of time. */
static uint32_t by_tracks[ROWS]; /* the numbers of all rows in the order of tracks */

struct tracked {
    struct listed l;
    int64_t every, begin; /* of spans; or 0 */
    int64_t span;         /* that of the last one, */
    uint32_t type;        /* and its name's number */
};

static const struct row *next_of_track(struct tracked *t)
{
    while (t->l.at < ROWS) {
        const struct row *const r = &rows[by_tracks[t->l.at++]];
        const int64_t since = r->when - t->begin, span = t->every == 0 ? (int64_t)t->l.at : since >= 0 ? since / t->every : -((t->every - 1 - since) / t->every);
        if (!is_meant(&t->l, r) || (t->span == span && t->type == type_number(r)))
            continue;
        t->span = span;
        t->type = type_number(r);
        return r;
    }
    return NULL;
}

static int next_tracked(const struct area_row *row, void *ctx)
{
    struct tracked *const t = ctx;
    const struct row *const r = next_of_track(t);
    if (t->l.over || r == NULL || geo_code(row->x, row->y) != r->code || row->time != r->when || (t->l.values && row->values != r->values)) {
        t->l.wrong = 1;
        return 1;
    }
    t->l.over = t->l.rows == t->l.stops;
    t->l.rows += t->l.over == 0;
    return t->l.over;
}

static size_t paid[4]; /* questions with a limit that were refused, only given, only counted, or both */
static size_t timely, named; /* questions that the program chose to answer by time, and name by name */

/* The points of a question about a box or a polygon, name by name. */
static int as_tracks(const struct tilefile *tf, const struct manifest *m, const struct measure *q, const struct want_column cond[3])
{
    char why[256] = "";
    uint64_t n = 99u, bytes = 0u, all = 0u;
    const struct tracked from = {.l = {.q = q, .cond = cond, .stops = UINT64_MAX, .values = below(3u) != 0u}, .every = below(2u) != 0u ? 0 : 1 + (int64_t)below(((const uint32_t[]){4000u, 40u, 2u})[below(3u)]),
                                 .begin = q->has_time && q->t0 != INT64_MIN ? q->t0 : 0, .span = INT64_MIN};
    struct tracked t = from;
    struct measure_list list = {.times = 1, .values = t.l.values, .tracks = 1, .every = (uint64_t)t.every, .limit = UINT64_MAX};
    if (measure_tracks(tf, m, &bytes) == NULL)
        return bytes == 0u && measure_rows(tf, m, q, &list, &n, why, sizeof why) == MEASURE_WRONG && n == 0u && strstr(why, "no tracks") != NULL;
    while (next_of_track(&t) != NULL)
        all++;
    const uint64_t limit = below(3u) != 0u ? UINT64_MAX : below(all + 2u), least = all < limit ? all : limit;
    t = from;
    list.limit = limit;
    if (measure_rows(tf, m, q, &list, &n, why, sizeof why) != AREA_OK || n != least) { /* only their number */
        fprintf(stderr, "tracks: %" PRIu64 " rows %s, want %" PRIu64 "\n", n, why, least);
        return 0;
    }
    t.l.stops = below(4u) != 0u ? UINT64_MAX : below(least + 1u);
    list.row = next_tracked;
    list.ctx = &t;
    const int rc = measure_rows(tf, m, q, &list, &n, why, sizeof why);
    if (rc != AREA_OK || t.l.wrong || n != t.l.rows || n != (t.l.stops < least ? t.l.stops : least)) {
        fprintf(stderr, "tracks: %d %s, %" PRIu64 " rows, %" PRIu64 " came%s; every %" PRId64 ", limit %" PRIu64 ", enough after %" PRIu64 ", there are %" PRIu64 "\n", rc, why, n, t.l.rows,
                t.l.wrong ? ", the last one wrong" : "", t.every, limit, t.l.stops, all);
        return 0;
    }
    /* If only so much work is allowed, all rows come or none. What they may take is known before the first one, and it isn't less than what they take if they are only counted; but for a
     * polygon, whose sides nobody has looked at. */
    struct measure frugal = *q;
    uint64_t counted = 99u;
    frugal.most = (UINT64_C(1) << below(31u)) + below(1000u);
    t = from;
    t.l.q = &frugal;
    list.limit = UINT64_MAX;
    const int given = measure_rows(tf, m, &frugal, &list, &n, why, sizeof why);
    const int right = given == AREA_OK ? t.l.wrong == 0 && t.l.rows == all && n == all : given == AREA_LIMIT && t.l.rows == 0u && n == 0u;
    list.row = NULL;
    const int counts = measure_rows(tf, m, &frugal, &list, &counted, why, sizeof why);
    paid[(given == AREA_OK) + 2 * (counts == AREA_OK)]++;
    if (!right || (counts == AREA_OK ? counted != all : counts != AREA_LIMIT || (given == AREA_OK && q->poly == NULL))) {
        fprintf(stderr, "tracks for %" PRIu64 " numbers: %d and %d, %" PRIu64 " rows of %" PRIu64 ", counted %" PRIu64 "\n", frugal.most, given, counts, t.l.rows, all, counted);
        return 0;
    }
    return 1;
}

/* The same question by the other ways in: only the number of points, the points themselves, or a map tile. want: for each group of from_rows(); all: the points that the
 * question means. */
static int other_ways(const struct tilefile *tf, const struct manifest *m, const struct measure *question, const struct want_column cond[3], const struct groups *want, int of, uint64_t all)
{
    struct measure q = *question;
    char why[256] = "";
    uint64_t n = 99u;
    q.most = 0u;
    if (q.box == NULL && q.poly == NULL) {
        static uint64_t counts[65536];
        struct measured numbers = {0};
        const int rc = measure_tile(tf, m, &q, counts, &n, &numbers, why, sizeof why);
        int right = rc == AREA_OK;
        for (size_t i = 0u; right && i < 65536u; i++) {
            right = counts[i] == (of < 0 ? want->points[i] : want->with[i]) && (of < 0 || numbers.sums.sum[i] == want->sum[i] - (columns.c[of].category ? 0u : want->with[i]));
            n -= counts[i];
        }
        measured_free(&numbers);
        if (!right || n != 0u)
            fprintf(stderr, "tile: %d %s, of %d, where %s\n", rc, why, of, q.where != NULL ? q.where : "-");
        return right && n == 0u;
    }
    q.of = q.by = NULL;
    q.every = 0u;
    if (measure_points(tf, m, &q, &n, why, sizeof why) != AREA_OK || n != all) {
        fprintf(stderr, "plain count: %" PRIu64 " %s, not %" PRIu64 "; t %d %" PRId64 " %" PRId64 ", where %s\n", n, why, all, q.has_time, q.t0, q.t1, q.where != NULL ? q.where : "-");
        return 0;
    }
    struct listed l = {.q = &q, .cond = cond, .stops = UINT64_MAX, .times = below(2u) != 0u, .values = columns.n != 0u && below(3u) != 0u};
    const struct measure_list list = {.times = l.times, .values = l.values, .limit = below(3u) != 0u ? UINT64_MAX : below(all + 2u), .row = next_listed, .ctx = &l};
    const uint64_t least = all < list.limit ? all : list.limit;
    l.stops = below(4u) != 0u ? UINT64_MAX : below(least + 1u);
    const int rc = measure_rows(tf, m, &q, &list, &n, why, sizeof why);
    if (rc != AREA_OK || l.wrong || n != l.rows || n != (l.stops < least ? l.stops : least)) {
        fprintf(stderr, "listing: %d %s, %" PRIu64 " rows, %" PRIu64 " came%s; limit %" PRIu64 ", enough after %" PRIu64 ", there are %" PRIu64 "\n", rc, why, n, l.rows,
                l.wrong ? ", the last one wrong" : "", list.limit, l.stops, all);
        return 0;
    }
    return columns.n == 0u || as_tracks(tf, m, &q, cond);
}

/* A random question, with its memory. About which column it is (-1: only about the points), and where the answer's first group begins and how many there are */
struct question {
    struct measure q;
    struct area_box box;
    struct area_polygon poly;
    struct want_column cond[3];
    char text[CONDITIONS];
    int of, by;
    int64_t begin;
    uint32_t groups;
};

static void some_question(struct question *a, uint32_t step, int64_t origin, int64_t first, int64_t last)
{
    const int bare = columns.n == 0u;
    struct measure *const q = &a->q;
    *q = (struct measure){.has_time = below(4u) != 0u};
    memset(a->cond, 0, sizeof a->cond);
    const unsigned group = bare ? 2u * (unsigned)below(2u) : (unsigned)below(3u);
    a->of = (int)below(columns.n + 1u) - 1;
    a->by = columns.n > 3u && below(2u) != 0u ? STATE : TYPE;
    some_place(q, &a->box, &a->poly);
    q->where = !bare && make_conditions(a->cond, a->text) != 0 ? a->text : NULL;
    q->of = a->of < 0 ? NULL : columns.c[a->of].name;
    if (q->has_time) {
        q->t0 = START - 200 + (int64_t)below(7500u);
        q->t1 = q->t0 + (int64_t)below(below(2u) != 0u ? 7500u : 200u);
        if (below(2u) != 0u)
            q->t0 -= (q->t0 - origin) % step;
        if (below(2u) != 0u)
            q->t1 += step - 1 - (q->t1 - origin) % step;
        q->t1 = q->t1 < q->t0 ? q->t0 : q->t1; /* before `origin` both got later */
        if (below(6u) == 0u) /* open at one end, or at both */
            q->t0 = INT64_MIN;
        if (below(6u) == 0u)
            q->t1 = INT64_MAX;
    }
    const int tile = q->box == NULL && q->poly == NULL;
    if (!tile && group == 1u)
        q->by = columns.c[a->by].name;
    else if (!tile && group == 2u)
        q->every = below(2u) != 0u ? step * (1u + below(4u)) : 1u + below(below(2u) != 0u ? 3000u : 30u);
    a->begin = q->has_time && q->t0 != INT64_MIN ? q->t0 : q->every != 0u ? first - first % (int64_t)q->every : first;
    const int64_t end = q->has_time && q->t1 < last ? q->t1 : last;
    a->groups = q->by != NULL ? columns.c[a->by].names + 1u : q->every != 0u ? (end < a->begin ? 1u : (uint32_t)((uint64_t)(end - a->begin) / q->every) + 1u) : tile ? 65536u : 1u;
}

/* Random questions to one file or a manifest that has the rows, and where time steps begin: by place, by time and type by type if it can, and as it chooses. (Without columns:
 * only about the points.) */
static void measure_anything(const struct tilefile *tf, const struct manifest *m, uint32_t step, int64_t origin, int seconds, int by_time, int rounds)
{
    static struct groups want;
    const int bare = columns.n == 0u;
    size_t some = 0u, times = 0u, places = 0u, tracks = 0u, chosen[3] = {0u}, cut = 0u, spans = 0u;
    int64_t first = INT64_MAX, last = INT64_MIN;
    for (size_t i = 0u; i < ROWS; i++) {
        first = rows[i].when < first ? rows[i].when : first;
        last = rows[i].when > last ? rows[i].when : last;
        by_tracks[i] = (uint32_t)i;
    }
    qsort(by_tracks, ROWS, sizeof *by_tracks, by_type);
    for (int round = 0; round < rounds; round++) {
        static struct question a;
        some_question(&a, step, origin, first, last);
        struct measure q = a.q;
        const struct want_column *const cond = a.cond;
        const int of = a.of;
        const int64_t begin = a.begin;
        const uint32_t groups = a.groups;
        from_rows(&q, cond, of, begin, groups, &want);
        uint64_t work = 0u, by_time_alone[6] = {0u}, by_track_alone[6] = {0u};
        const unsigned shares = below(9u) == 0u ? 1000u : 2u + (unsigned)below(63u);
        /* As it chooses, by place, by time, type by type; with just enough work for its choice, and with one number less. Then all this in shares: whoever begins with a block that another one ends with
         * looks at it, too, so by place that is a little more work. */
        for (int all_turns = 0; all_turns < 12; all_turns++) {
            const int turn = all_turns % 6, shared = all_turns >= 6;
            struct measured got;
            struct tilefile_explain told;
            char why[256] = "";
            if (turn == 5 && work <= 1u)
                continue;
            q.most = turn < 4 ? 0u : turn == 4 ? work : work - 1u;
            gpt2_set_way_for_test(turn < 4 ? turn : 0);
            measure_set_shares_for_test(shared ? shares : 0u);
            tilefile_explain_reset();
            const int rc = measure(tf, m, &q, &got, why, sizeof why);
            tilefile_explain_get(&told);
            gpt2_set_way_for_test(0);
            measure_set_shares_for_test(0u);
            if (turn == 5) {
                CHECK(rc == AREA_LIMIT && strstr(why, "too much work") != NULL);
                continue;
            }
            if (rc != AREA_OK || !same_groups(&got, &want, of))
                fprintf(stderr, "round %d, turn %d: %d %s; step %u, %s, t %d %" PRId64 " %" PRId64 ", where %s, of %d, by %d, every %" PRIu64 ": %u groups, want %u\n", round, all_turns, rc, why,
                        (unsigned)step, q.box != NULL ? "box" : q.poly != NULL ? "polygon" : "tile", q.has_time, q.t0, q.t1, q.where != NULL ? q.where : "-", of, q.by != NULL, q.every,
                        (unsigned)got.groups, (unsigned)groups);
            for (uint32_t i = 0u; rc == AREA_OK && i < groups && i < got.groups; i++) {
                const uint64_t with = of < 0 ? 0u : got.sums.with[i], sum = of < 0 ? 0u : got.sums.sum[i];
                if (got.sums.points[i] != want.points[i] || with != want.with[i] || sum != want.sum[i])
                    fprintf(stderr, "group %u: %" PRIu64 " points, %" PRIu64 " with a value, sum %" PRIu64 "; want %" PRIu64 ", %" PRIu64 ", %" PRIu64 "\n", (unsigned)i, got.sums.points[i], with,
                            sum, want.points[i], want.with[i], want.sum[i]);
            }
            CHECK(rc == AREA_OK && same_groups(&got, &want, of));
            CHECK(q.every == 0u || got.begin == begin);
            CHECK((got.of == NULL) == (of < 0) && (got.by == NULL) == (q.by == NULL));
            CHECK(turn != 4 || got.work == work);
            spans += all_turns == 1 && q.every != 0u && q.where == NULL && of < 0 && got.work > work; /* at first the time index alone counted them */
            work = turn == 0 ? got.work : work;
            chosen[told.by_track != 0u ? 2 : told.by_time != 0u ? 1 : 0] += all_turns == 0;
            places += all_turns == 1 && told.by_time == 0u;
            times += all_turns == 2 && told.by_time != 0u;
            tracks += all_turns == 3 && told.by_track != 0u && told.by_time == 0u;
            CHECK(!shared || (told.by_time == by_time_alone[turn] && told.by_track == by_track_alone[turn])); /* it is one question for a file, however many shares it has */
            by_time_alone[turn] = told.by_time;
            by_track_alone[turn] = told.by_track;
            CHECK(turn != 1 || (told.by_time == 0u && told.by_track == 0u));
            CHECK(turn != 2 || told.by_track == 0u);
            measured_free(&got);
        }
        uint64_t all = 0u;
        for (uint32_t i = 0u; i < groups; i++)
            all += want.points[i];
        some += all != 0u;
        CHECK(other_ways(tf, m, &q, cond, &want, of, all));
        cut += seconds && q.has_time && q.t0 != INT64_MIN && (q.t0 - origin) % step != 0;
    }
    const int right = places == (size_t)rounds && some > (size_t)rounds / 5u && chosen[0] > 0u && (by_time ? times > (size_t)rounds / 20u : times == 0u && chosen[1] == 0u) &&
                      (seconds == TRACKS ? tracks > (size_t)rounds * 9u / 10u && chosen[2] > 0u : tracks == 0u && chosen[2] == 0u);
    if (!right)
        fprintf(stderr, "step %u%s%s: of %d questions %zu had points, %zu were answered by place, %zu by time and %zu type by type if told so, by choice %zu, %zu and %zu; %zu cut a step\n",
                (unsigned)step, seconds ? ", with seconds" : "", by_time ? ", by time" : "", rounds, some, places, times, tracks, chosen[0], chosen[1], chosen[2], cut);
    CHECK(right);
    timely += chosen[1];
    named += chosen[2];
    CHECK(!seconds || step == 1u || cut > (size_t)rounds / 10u);
    CHECK(!bare || spans > (size_t)rounds / 20u);
}

static void measured_in_a_file(void)
{
    static const struct {
        uint32_t types, step;
        int by_time, seconds;
    } files[] = {{NAMES, 60u, 0, TIME_STEPS}, {5u, 60u, 0, SECONDS}, {33u, 60u, 1, TIME_STEPS},   {NAMES, 600u, 1, SECONDS}, {7u, 7u, 1, SECONDS}, {1u, 7200u, 1, TIME_STEPS},
                 {0u, 60u, 0, SECONDS},  {0u, 60u, 1, TIME_STEPS},   {0u, 7u, 1, SECONDS}, {NAMES, 60u, 0, TRACKS},   {9u, 600u, 1, TRACKS}, {1u, 1u, 0, TRACKS}};
    size_t four = 0u;
    for (size_t k = 0u; k < sizeof files / sizeof *files; k++) {
        struct file f;
        const uint32_t types = files[k].types != 0u ? files[k].types : 1u;
        make_columns(types);
        columns.n = (four += files[k].types > 1u) % 2u != 0u || files[k].types == 1u ? 4u : 3u; /* of each kind of file some */
        make_rows(types, files[k].step, files[k].seconds);
        columns.n = files[k].types != 0u ? columns.n : 0u;
        CHECK(open_file(&f, files[k].step, files[k].by_time, files[k].seconds, 0u) == 0);
        int64_t origin = INT64_MAX;
        for (size_t i = 0u; i < ROWS; i++)
            origin = rows[i].when < origin ? rows[i].when : origin;
        measure_anything(&f.tf, NULL, files[k].step, origin, files[k].seconds, files[k].by_time, 160);
        close_file(&f);
    }
    CHECK(paid[0] > 50u && paid[2] > 5u && paid[3] > 50u); /* with 80 seeds these were 154 to 200, 20 to 47 and 91 to 133 */
    CHECK(timely > 90u); /* 167 to 219 */
    CHECK(named > 40u); /* 72 to 129 in all three files with tracks, and 8 to 66 in one of them */
}

/* How many of a polygon's sides are looked at to find its places. */
static uint64_t search_looks(const struct file *f, const struct area_polygon *poly, uint32_t effort)
{
    struct area_poly_limits most, left;
    struct wm_interval *places = NULL;
    uint32_t n = 0u;
    const char *no = NULL;
    area_poly_default_limits(&most);
    area_poly_grow_limits(&most, effort > 1u ? effort : 1u, 1u);
    left = most;
    (void)area_poly_walk_budget(&f->tf, poly, &left, &places, &n, &no);
    free(places);
    return most.max_geom_ops - left.max_geom_ops;
}

/* The same question by place (1), by time (2) and type by type (3), and as the program chooses (0). takes: how much work each is, in numbers to look at, or INFINITY if this file can't be
 * asked so. By place the search for a polygon's places, which has limits of its own, counts, too. In tracks each number counts 2.5 times, for it takes so much longer than elsewhere
 * if the tracks are in the cache. (Without a cache, as most of these tests are, the program expects 4.5 times.)
 * Returns what the program chose, or 0 if one of the answers is wrong. */
static unsigned in_each_way(const struct file *f, const struct measure *question, const struct groups *want, int of, double takes[4])
{
    struct measure q = *question;
    unsigned chosen = 1u;
    const double search = q.poly != NULL ? 16.0 * (double)search_looks(f, q.poly, q.effort) : 0.0;
    q.most = q.most != 0u ? q.most : UINT64_MAX / 2u;
    for (int way = 0; way < 4 && chosen != 0u; way++) {
        struct measured got;
        struct tilefile_explain told;
        char why[256] = "";
        gpt2_set_way_for_test(way);
        tilefile_explain_reset();
        const int rc = measure(&f->tf, NULL, &q, &got, why, sizeof why);
        tilefile_explain_get(&told);
        gpt2_set_way_for_test(0);
        const unsigned its = told.by_track != 0u ? 3u : told.by_time != 0u ? 2u : 1u;
        chosen = rc != AREA_OK || !same_groups(&got, want, of) ? 0u : way == 0 ? its : chosen;
        takes[way] = way == 0 || its == (unsigned)way ? (double)got.work * (its == 3u ? 2.5 : 1.0) + (its == 1u ? search : 0.0) : INFINITY;
        if (chosen == 0u)
            fprintf(stderr, "way %d: %d %s\n", way, rc, why);
        if (rc == AREA_OK)
            measured_free(&got);
    }
    return chosen;
}

/* An import may find no name at all in a category's column. Then there is nobody, in no span of time and in no pixel, whoever looks for them. */
static void a_category_without_names(void)
{
    static struct groups want;
    const struct area_box most = {.x0 = 1u, .y0 = 1u, .x1 = UINT32_MAX - 1u, .y1 = UINT32_MAX - 1u};
    const struct want_column cond[3] = {{0}, {0}, {0}};
    make_columns(1u);
    make_rows(1u, 60u, SECONDS);
    columns.c[TYPE].names = 0u;
    int64_t first = INT64_MAX, last = INT64_MIN;
    for (size_t i = 0u; i < ROWS; i++) {
        rows[i].v[TYPE] = NONE;
        rows[i].values = packed(rows[i].v);
        first = rows[i].when < first ? rows[i].when : first;
        last = rows[i].when > last ? rows[i].when : last;
    }
    qsort(rows, ROWS, sizeof *rows, by_place);
    for (int kind = 0; kind < 4; kind++) { /* without and with tracks, and both once more with the points in the order of time */
        struct file f;
        CHECK(open_file(&f, 60u, kind / 2, kind % 2 ? TRACKS : SECONDS, 0u) == 0);
        for (unsigned ask = 0u; ask < 16u; ask++) { /* how many names, and which speed on average: in all, in each ten minutes, for each name, in each pixel of the world; at any time, or in an hour */
            const int of = ask % 2u == 0u ? TYPE : SPEED;
            const unsigned split = ask / 2u % 4u;
            const struct measure q = {.box = split != 3u ? &most : NULL, .of = columns.c[of].name, .by = split == 2u ? "type" : NULL, .every = split == 1u ? 600u : 0u,
                                      .has_time = ask >= 8u, .t0 = first + 60, .t1 = first + 3659};
            const int64_t begin = q.has_time ? q.t0 : first - first % 600;
            const uint32_t groups = split == 1u ? (uint32_t)(((q.has_time ? q.t1 : last) - begin) / 600) + 1u : split == 3u ? 65536u : 1u;
            double takes[4];
            from_rows(&q, cond, of, begin, groups, &want);
            CHECK(in_each_way(&f, &q, &want, of, takes) != 0u);
        }
        close_file(&f);
    }
}

/* Gets first NULL, for the names of the columns, and then each row. */
static int next_of_export(const struct area_row *row, void *ctx)
{
    struct listed *const l = ctx;
    if ((row == NULL) != (l->names == 0))
        l->wrong = 1;
    l->names = 1;
    return row != NULL ? next_listed(row, ctx) : 0;
}

/* The rows of an export, as the web server and the browser reader ask for them: how many there are is known before the first one. */
static void exports_of_a_polygon(void)
{
    static const char *const shapes[] = {"-179,-84,-1,-84.5,-1.5,84,-179.5,84.5", "-5,-80,170,-70,60,80", "10,10,11,10,10.5,11"};
    make_columns(9u);
    make_rows(9u, 60u, 1);
    struct file f;
    CHECK(open_file(&f, 60u, 1, 1, 0u) == 0);
    const struct source src = {.id = "ships", .file = &f.tf};
    size_t some = 0u, cut = 0u;
    for (unsigned round = 0u; round < 60u || ((some <= 10u || cut <= 5u) && round < 1000u); round++) {
        static char text[CONDITIONS];
        struct want_column cond[3] = {{0}, {0}, {0}};
        struct answer_rows x;
        char why[ANSWER_WHY];
        const int with = below(3u) != 0u && make_conditions(cond, text) != 0;
        struct route r = {.kind = ROUTE_EXPORT, .box = route_world, .has_poly = round % 5u != 0u, .poly_text = shapes[round % 3u], .limit = below(2u) != 0u ? 65536u : 1u + below(9000u), .where = with ? text : NULL,
                          .include_time = below(2u) != 0u, .include_values = below(2u) != 0u, .has_time = below(2u) != 0u};
        r.t0 = START + (int64_t)below(3600u);
        r.t1 = r.t0 + (int64_t)below(7200u);
        CHECK(answer_rows_begin(&src, &r, &x, why) == AREA_OK);
        struct listed l = {.q = &x.ask, .cond = cond, .stops = UINT64_MAX, .times = r.include_time, .values = r.include_values};
        uint64_t all = 0u;
        for (size_t i = 0u; i < ROWS; i++)
            all += is_meant(&l, &rows[i]) != 0;
        CHECK(x.total == all && x.rows == (all < r.limit ? all : r.limit) && (x.form.values != NULL) == (r.include_values != 0) && x.form.times == r.include_time);
        /* They are gone through a second time. By then the cache may have lost what the first time needed, and what was little work is more. */
        CHECK(!r.has_poly || x.found.rows != NULL || x.rows == 0u || x.ask.effort >= 1000u);
        CHECK(answer_rows_give(&src, &x, next_of_export, &l) == AREA_OK && l.wrong == 0 && l.names == 1 && l.rows == x.rows);
        some += all > 1000u;
        cut += x.rows < all;
        answer_rows_end(&x);
    }
    CHECK(some > 10u && cut > 5u);
    close_file(&f);
}

/* 1 if the program's choice takes at most `times` the work of the best way, and so much more. */
static int good_choice(const double takes[4], double times, double more)
{
    const double best = fmin(takes[1], fmin(takes[2], takes[3]));
    if (takes[0] <= times * best + more)
        return 1;
    fprintf(stderr, "chosen: %.0f; by place %.0f, by time %.0f, type by type %.0f\n", takes[0], takes[1], takes[2], takes[3]);
    return 0;
}

/* What a question costs depends on the cache, so these tests do without. */
static void without_cache(struct file *f)
{
    tilefile_set_cache(&f->tf, NULL);
    blkcache_free(f->cache);
    f->cache = NULL;
}

/* Ships that sail straight on for two hours, each at its own speed, and some that lie in a port. Whatever is asked about them: the way that the program chooses may not be the best one,
 * because it only knows that afterwards. But it's never a bad one. */
static void no_bad_way_is_chosen(void)
{
    static struct groups want;
    enum { PORTS = 5, QUESTIONS = 150 };
    double x[NAMES], y[NAMES], east[NAMES], south[NAMES];
    static const struct {
        uint32_t step;
        int by_time;
    } files[] = {{60u, 0}, {60u, 1}, {600u, 1}};
    double all = 0.0, all_best = 0.0;
    unsigned bad = 0u;
    make_columns(NAMES);
    for (size_t i = 0u; i < NAMES; i++) {
        const double speed = i % 4u == 0u ? 0.0 : pow(2.0, 10.0 + (double)below(700u) / 100.0), angle = (double)below(6283u) / 1000.0;
        x[i] = 1e9 + (double)below(i % 4u == 0u ? PORTS : 1000u) * 2e6;
        y[i] = 1e9 + (double)below(1000u) * 2e6;
        east[i] = speed * cos(angle);
        south[i] = speed * sin(angle);
    }
    for (size_t i = 0u; i < ROWS; i++) {
        const size_t ship = i % NAMES;
        struct row *const r = &rows[i];
        r->when = r->ts = START + (int64_t)(i / NAMES * 21u + below(21u));
        r->code = geo_code((uint32_t)(x[ship] + east[ship] * (double)(r->ts - START)), (uint32_t)(y[ship] + south[ship] * (double)(r->ts - START)));
        r->v[SPEED] = below(20u) == 0u ? NONE : (int64_t)(ship * 14u + below(20u));
        r->v[TYPE] = (int64_t)ship;
        r->v[REACH] = below(3u) == 0u ? NONE : (int64_t)below(1000000u);
        r->v[STATE] = NONE;
        r->values = packed(r->v);
    }
    qsort(rows, ROWS, sizeof *rows, by_place);
    int64_t first = INT64_MAX, last = INT64_MIN;
    for (size_t i = 0u; i < ROWS; i++) {
        first = rows[i].when < first ? rows[i].when : first;
        last = rows[i].when > last ? rows[i].when : last;
    }
    for (size_t k = 0u; k < sizeof files / sizeof *files; k++) {
        struct file f;
        CHECK(open_file(&f, files[k].step, files[k].by_time, TRACKS, 0u) == 0);
        without_cache(&f);
        for (int round = 0; round < QUESTIONS; round++) {
            static struct question a;
            double takes[4], most = 0.0;
            some_question(&a, files[k].step, first, first, last);
            from_rows(&a.q, a.cond, a.of, a.begin, a.groups, &want);
            const unsigned chosen = in_each_way(&f, &a.q, &want, a.of, takes);
            CHECK(chosen != 0u && good_choice(takes, 2.5, 3e6)); /* with 60 seeds 1.5e6 at most; 3e6 take a third of a millisecond */
            const double best = fmin(takes[1], fmin(takes[2], takes[3]));
            for (int way = 1; way < 4; way++)
                most = takes[way] < INFINITY ? fmax(most, takes[way]) : most;
            all += takes[0];
            all_best += best;
            bad += most > 2.5 * best + 3e6;
        }
        close_file(&f);
    }
    if (all > 1.6 * all_best || bad == 0u)
        fprintf(stderr, "%.3f times the work of the best ways; %u questions have a bad way\n", all / all_best, bad);
    CHECK(all <= 1.6 * all_best && bad != 0u); /* with 60 seeds 1.24 to 1.40 times, and 3 to 13 questions. Always type by type it would be 3.6 to 5.2 times */
}

/* Types ask for a fifth of the points, or for all: to read their times by place takes longer than to go through the types, one after the other, and that only looks at those in the
 * window. For a few points it doesn't. */
static void many_points_are_asked_by_track(void)
{
    static struct groups want;
    make_columns(12u);
    make_rows(12u, 60u, SECONDS);
    for (size_t i = 0u; i < ROWS; i++) {
        rows[i].code = i % 5u != 0u ? check_rand() | UINT64_C(1) << 62 : i < 100u ? i : check_rand() >> 2; /* four of five are in the east, and the others in the northwest; 20 in one spot */
        rows[i].when = rows[i].ts = START + (int64_t)below(36000u);
    }
    qsort(rows, ROWS, sizeof *rows, by_place);
    int64_t first = INT64_MAX, last = INT64_MIN;
    for (size_t i = 0u; i < ROWS; i++) {
        first = rows[i].when < first ? rows[i].when : first;
        last = rows[i].when > last ? rows[i].when : last;
    }
    const struct area_box places[3] = {{.x1 = 1000u, .y1 = 1000u}, {.x1 = INT32_MAX - 1000u, .y1 = INT32_MAX - 1000u}, {.x1 = UINT32_MAX - 1000u, .y1 = UINT32_MAX - 1000u}};
    const struct want_column cond[3] = {{0}, {0}, {0}};
    for (int by_time = 0; by_time < 2; by_time++) {
        struct file f;
        CHECK(open_file(&f, 60u, by_time, TRACKS, 0u) == 0);
        without_cache(&f);
        for (unsigned ask = 0u; ask < 18u; ask++) { /* how many points, how many types, and which speed on average: in each minute, or in the spot altogether; at any time, or in an hour */
            const int of = ask / 3u % 3u == 0u ? -1 : ask / 3u % 3u == 1u ? TYPE : SPEED, few = ask % 3u == 0u;
            const struct measure q = {.box = &places[ask % 3u], .of = of < 0 ? NULL : columns.c[of].name, .every = few ? 0u : 60u, .where = of < 0 ? "speed:any," : NULL,
                                      .has_time = ask >= 9u, .t0 = first + 7200, .t1 = first + 7200 + 3599};
            const int64_t begin = q.has_time ? q.t0 : first - first % 60;
            const uint32_t groups = few ? 1u : q.has_time ? 60u : (uint32_t)((last - begin) / 60) + 1u;
            double takes[4];
            from_rows(&q, cond, of, begin, groups, &want);
            const unsigned chosen = in_each_way(&f, &q, &want, of, takes);
            CHECK(chosen != 0u && good_choice(takes, 2.5, 1e5));
            CHECK(few ? chosen != 3u : by_time != 0 || ask % 3u != 2u || chosen == 3u);
        }
        close_file(&f);
    }
}

/* How many points there are in each minute can be told by the time index alone. But of two ships that sail side by side one is in the place, whose border cuts the file into as many
 * pieces as it has points there: the tracks tell it with a third of the work, and so they do if that is all that is allowed. */
static void spans_of_many_pieces_are_asked_by_track(void)
{
    enum { WEST = 0x4A000000, NORTH = 0x52000000, MINUTES = ROWS / 2 * 3 / 60 };
    const struct area_box box = {.x0 = WEST - 500u, .x1 = WEST, .y1 = UINT32_MAX};
    make_columns(2u);
    for (size_t i = 0u; i < ROWS; i++) {
        const int64_t when = START + (int64_t)(i / 2u) * 3;
        rows[i] = (struct row){.code = geo_code(WEST + i % 2u, NORTH + (uint32_t)(i / 2u)), .when = when, .ts = when, .v = {NONE, (int64_t)(i % 2u), NONE, NONE}};
        rows[i].values = packed(rows[i].v);
    }
    qsort(rows, ROWS, sizeof *rows, by_place);
    for (int by_time = 0; by_time < 2; by_time++) {
        const struct measure q = {.box = &box, .every = 60u, .has_time = 1, .t0 = START, .t1 = START + MINUTES * 60 - 1, .most = 1000000u};
        struct measured got = {0};
        struct tilefile_explain told;
        struct file f;
        char why[256] = "";
        CHECK(open_file(&f, 60u, by_time, TRACKS, 0u) == 0);
        tilefile_explain_reset();
        CHECK(measure(&f.tf, NULL, &q, &got, why, sizeof why) == AREA_OK && got.groups == MINUTES);
        tilefile_explain_get(&told);
        CHECK(told.by_track == 1u);
        for (uint32_t i = 0u; i < got.groups; i++)
            CHECK_EQ_U64(20u, got.sums.points[i]);
        measured_free(&got);
        /* So it is without times: if the cache keeps the tracks, to go along both takes less than only to look for 12,000 places. */
        if (f.cache == NULL)
            tilefile_set_cache(&f.tf, f.cache = blkcache_new(4u));
        tilefile_explain_reset();
        CHECK(measure(&f.tf, NULL, &(struct measure){.box = &box, .of = "type", .where = "speed:any,"}, &got, why, sizeof why) == AREA_OK);
        tilefile_explain_get(&told);
        CHECK(told.by_track == 1u && got.sums.points[0] == ROWS / 2u && got.sums.sum[0] == 1u);
        measured_free(&got);
        close_file(&f);
    }
}

/* The time index alone has to compare each point with the borders of spans in its step: with the middle one of them, then with the middle one of the half that is left, and so on. The price counts
 * that 11 times for 600 s in spans of 1 s, and 3 times in spans of 300 s. So whoever asks for every 2 s of all day about a single ship goes along its track instead. */
static void narrow_spans_have_their_price(void)
{
    const struct wm_time_filter all = {.hi = UINT32_MAX, .share = 1.0};
    struct file f;
    make_columns(1u);
    for (size_t i = 0u; i < ROWS; i++) {
        const int64_t when = START + (int64_t)i * 3;
        rows[i] = (struct row){.code = check_rand(), .when = when, .ts = when, .v = {NONE, 0, NONE, NONE}};
        rows[i].values = packed(rows[i].v);
    }
    qsort(rows, ROWS, sizeof *rows, by_place);
    CHECK(open_file(&f, 600u, 0, TRACKS, 0u) == 0);
    const struct wm_index *const wm = tilefile_wm(&f.tf);
    const uint64_t in_wide = wm_walk_ns(wm, &all, START, 300u, ROWS, 1u, ROWS, 1u), in_narrow = wm_walk_ns(wm, &all, START, 1u, ROWS, 1u, ROWS, 1u);
    const uint64_t compared = 8u * ROWS * 3u / 2u, borders = ROWS * 3u * 7u / 3u; /* 8 times more, 3 ns for two; and 72,000 borders at 7 levels, 3 in a ns */
    CHECK(in_narrow > in_wide + (compared + borders) * 9u / 10u && in_narrow < in_wide + (compared + borders) * 11u / 10u);
    const struct area_box box = {.y0 = 1000u, .x1 = UINT32_MAX, .y1 = UINT32_MAX};
    struct measured got = {0};
    struct tilefile_explain told;
    char why[256] = "";
    uint64_t in = 0u, want = 0u;
    for (size_t i = 0u; i < ROWS; i++) {
        uint32_t x, y;
        geo_split(rows[i].code, &x, &y);
        want += y >= box.y0;
    }
    tilefile_explain_reset();
    CHECK(measure(&f.tf, NULL, &(struct measure){.box = &box, .every = 2u}, &got, why, sizeof why) == AREA_OK && got.groups == ROWS / 2u * 3u - 1u + START % 2);
    tilefile_explain_get(&told);
    for (uint32_t i = 0u; i < got.groups; i++) {
        in += got.sums.points[i];
        CHECK(got.sums.points[i] <= 1u);
    }
    CHECK_EQ_U64(want, in);
    CHECK_EQ_U64(1u, told.by_track);
    measured_free(&got);
    close_file(&f);
}

/* A narrow strip across all points: name by name every point in its bounds would be looked at, and that is all there are. So its own are found by place, or counted by the time index
 * alone, with as much work as in a file without tracks. A polygon with nearly all points of its bounds is asked by track, as a box is. */
static void strips_are_asked_by_place(void)
{
    /* A narrow strip, nearly all points, and nearly all of the tile 3/1/3, where one point of six lies */
    static const double corners[3][8] = {{-179.0, -80.0, -169.0, -80.0, -1.0, 80.0, -11.0, 80.0}, {-179.9, -85.0, -0.1, -85.0, -0.1, 85.0, -179.9, 85.0}, {-134.9, 0.1, -90.1, 0.1, -90.2, 40.8, -134.8, 40.8}};
    const struct want_column cond[3] = {{0}, {0}, {0}};
    static struct groups want;
    struct area_polygon poly[3];
    const char *no = NULL;
    int64_t first = INT64_MAX, last = INT64_MIN;
    make_columns(2u);
    make_rows(2u, 60u, SECONDS);
    for (size_t i = 0u; i < ROWS; i++) {
        rows[i].code = check_rand() & ~(UINT64_C(1) << 62); /* in the west */
        if (i % 6u == 0u)
            rows[i].code = rows[i].code >> 6 | UINT64_C(11) << 58;
        rows[i].when = rows[i].ts = START + (int64_t)(i != 0u ? below(1200000u) : 0u); /* the first one not at a whole minute, or the time index alone is faster */
        first = rows[i].when < first ? rows[i].when : first;
        last = rows[i].when > last ? rows[i].when : last;
    }
    qsort(rows, ROWS, sizeof *rows, by_place);
    CHECK(area_make_poly(corners[0], 4u, &poly[0], &no) == 0 && area_make_poly(corners[1], 4u, &poly[1], &no) == 0 && area_make_poly(corners[2], 4u, &poly[2], &no) == 0);
    double without_tracks[18];
    for (int kind = 0; kind < 4; kind++) { /* without and with tracks, and both once more with the points in the order of time */
        struct file f;
        CHECK(open_file(&f, 60u, kind / 2, kind % 2 ? TRACKS : SECONDS, 0u) == 0);
        without_cache(&f);
        for (unsigned ask = 0u; ask < 18u; ask++) { /* how many points in each minute, how many types, and which speed on average; in the tile in each minute and a half; at any time, or in an hour */
            const int of = ask / 3u % 3u == 0u ? -1 : ask / 3u % 3u == 1u ? TYPE : SPEED;
            const struct measure q = {.poly = &poly[ask % 3u], .of = of < 0 ? NULL : columns.c[of].name, .every = ask % 3u == 2u ? 90u : 60u, .has_time = ask >= 9u, .t0 = first + 7200, .t1 = first + 7200 + 3599};
            const int64_t begin = q.has_time ? q.t0 : first - first % (int64_t)q.every;
            const uint32_t groups = (uint32_t)((uint64_t)((q.has_time ? q.t1 : last) - begin) / q.every) + 1u;
            double takes[4];
            from_rows(&q, cond, of, begin, groups, &want);
            const unsigned chosen = in_each_way(&f, &q, &want, of, takes);
            CHECK(chosen != 0u && good_choice(takes, ask == 13u || ask == 16u ? 2.5 : 1.25, 25e4)); /* (of an hour's many types it is known only that their tracks are short) */
            if (ask < 9u && ask % 3u == 0u)
                CHECK(chosen == 1u && (kind % 2 == 0 || takes[0] <= without_tracks[ask] + 2e5)); /* some of the tracks are looked at first, and some points' names */
            CHECK(kind % 2 == 0 || ask != 4u || chosen == 3u);
            without_tracks[ask] = kind % 2 == 0 ? takes[0] : 0.0;
        }
        close_file(&f);
    }
}

/* A ship's points in one step follow each other in the order of time, and mostly in the same pixel of a map tile. So it takes little more to find out how many ships were in each pixel
 * than how many points: by time a third or a quarter of what it takes to read the times of all points by place. */
static void ships_in_pixels_are_asked_by_time(void)
{
    static const struct {
        uint32_t steps, asked;
    } spans[] = {{4u, 1u}, {32u, 4u}};
    const struct want_column cond[3] = {{0}, {0}, {0}};
    static struct groups want;
    for (unsigned k = 0u; k < 4u; k++) {
        const struct measure q = {.of = "type", .has_time = 1, .t0 = START, .t1 = START + (int64_t)spans[k / 2u].asked * 600 - 1}; /* the tile with the whole world */
        struct file f;
        double takes[4];
        make_columns(NAMES);
        make_rows(NAMES, 600u, 0);
        for (size_t i = 0u; i < ROWS; i++) {
            rows[i].code = (uint64_t)(i % NAMES) << 57 | below(UINT64_C(1) << 48); /* each ship in a pixel of its own */
            rows[i].when = rows[i].ts = START + (int64_t)(i / NAMES % spans[k / 2u].steps) * 600;
            rows[i].v[TYPE] = (int64_t)(i % NAMES);
            rows[i].values = packed(rows[i].v);
        }
        qsort(rows, ROWS, sizeof *rows, by_place);
        CHECK(open_file(&f, 600u, 1, k % 2u != 0u ? TRACKS : 0, 0u) == 0);
        without_cache(&f);
        from_rows(&q, cond, TYPE, START, 65536u, &want);
        const unsigned chosen = in_each_way(&f, &q, &want, TYPE, takes);
        CHECK(chosen == 2u && takes[2] * 3.0 < takes[1] && good_choice(takes, 1.1, 1e5)); /* the names of some points are looked at first */
        close_file(&f);
    }
}

/* If each ship has one position in a step, 64 points that follow each other are 64 ships, each in a pixel of its own. But there it was a step ago, too. So each ship is written down once, and
 * not once for each of its points: by time that takes three fifths of what it takes to read the times of all points by place. */
static void ships_that_stay_in_their_pixels_are_asked_by_time(void)
{
    enum { SHIPS = 500, STEPS = ROWS / SHIPS, ASKED = 8 };
    static unsigned char text[SHIPS][5];
    static const unsigned char *at[SHIPS];
    static struct groups want;
    const struct measure q = {.of = "ship", .has_time = 1, .t0 = START, .t1 = START + ASKED * 600 - 1}; /* the tile with the whole world */
    for (uint32_t i = 0u; i < SHIPS; i++) {
        char name[8];
        snprintf(name, sizeof name, "s%03u", (unsigned)i);
        text[i][0] = 4u;
        memcpy(text[i] + 1, name, 4u);
        at[i] = text[i];
    }
    columns = (struct columns){.n = 2u, .c = {{.name = "speed", .decimals = 1u, .lowest = 0, .most = 1023u}, {.name = "ship", .category = 1, .lowest = 1, .most = 1023u, .names = SHIPS, .name_at = at}}};
    for (size_t i = 0u; i < ROWS; i++) {
        rows[i].code = (uint64_t)(i % SHIPS) << 48 | below(UINT64_C(1) << 48);
        rows[i].when = rows[i].ts = START + (int64_t)(i / SHIPS) * 600;
        rows[i].values = i % SHIPS + 1u; /* no speed */
    }
    CHECK(rows[ROWS - 1].when == START + (STEPS - 1) * 600);
    qsort(rows, ROWS, sizeof *rows, by_place);
    memset(&want, 0, sizeof want);
    want.n = 65536u;
    for (size_t i = 0u, pixel = 0u; i < ROWS; i++) {
        if (!in_place(&q, rows[i].code, &pixel) || rows[i].when > q.t1)
            continue;
        want.points[pixel]++;
        want.with[pixel]++;
        want.sum[pixel] = 1u; /* ship */
    }
    for (unsigned k = 0u; k < 2u; k++) {
        struct file f;
        double takes[4];
        CHECK(open_file(&f, 600u, 1, k != 0u ? TRACKS : 0, 0u) == 0);
        without_cache(&f);
        CHECK(in_each_way(&f, &q, &want, TYPE, takes) == 2u && takes[2] * 1.5 < takes[1] && good_choice(takes, 1.1, 1e5));
        close_file(&f);
    }
}

/* A trip has only two points, so no 16 of a trip can follow each other in a pixel, as a ship's do: by time each trip has to be written down. That is little work for one step of eight, but for
 * seven it is half as much again as to read the times of all points by place. */
static void short_trips_in_pixels_are_asked_by_place(void)
{
    enum { TRIPS = ROWS / 2 };
    static unsigned char text[TRIPS][7];
    static const unsigned char *at[TRIPS];
    static struct groups want;
    for (uint32_t i = 0u; i < TRIPS; i++) {
        char name[8];
        snprintf(name, sizeof name, "t%05u", (unsigned)i);
        text[i][0] = 6u;
        memcpy(text[i] + 1, name, 6u);
        at[i] = text[i];
    }
    static const unsigned char *kinds[] = {(const unsigned char *)"\1a", (const unsigned char *)"\1b", (const unsigned char *)"\1c"};
    columns = (struct columns){.n = 3u, .c = {{.name = "speed", .decimals = 1u, .lowest = -50, .most = 1073u},
                                              {.name = "trip", .category = 1, .lowest = 1, .most = 65535u, .names = TRIPS, .name_at = at},
                                              {.name = "kind", .category = 1, .lowest = 1, .most = 3u, .names = 3u, .name_at = kinds}}};
    for (size_t i = 0u; i < ROWS; i++) {
        rows[i].code = (uint64_t)(i / 2u) << 48 | below(UINT64_C(1) << 48); /* each trip in a pixel of its own */
        rows[i].when = rows[i].ts = START + (int64_t)(i / 2u % 8u) * 600;
        rows[i].values = (i / 2u + 1u) << 2 | (i / 2u % 3u + 1u); /* no speed */
    }
    qsort(rows, ROWS, sizeof *rows, by_place);
    for (unsigned k = 0u; k < 2u; k++) {
        struct file f;
        CHECK(open_file(&f, 600u, 1, k != 0u ? TRACKS : 0, 0u) == 0);
        without_cache(&f);
        for (int64_t asked = 1; asked < 8; asked += 6) {
            const struct measure q = {.of = "trip", .has_time = 1, .t0 = START, .t1 = START + asked * 600 - 1}; /* the tile with the whole world */
            double takes[4];
            memset(&want, 0, sizeof want);
            want.n = 65536u;
            for (size_t i = 0u, pixel = 0u; i < ROWS; i++) {
                if (!in_place(&q, rows[i].code, &pixel) || rows[i].when > q.t1)
                    continue;
                want.points[pixel]++;
                want.with[pixel]++;
                want.sum[pixel] = 1u; /* trip */
            }
            CHECK(in_each_way(&f, &q, &want, TYPE, takes) == (asked == 1 ? 2u : 1u) && good_choice(takes, 1.1, 1e5));
            CHECK(asked == 1 ? takes[2] * 2.0 < takes[1] : takes[1] * 1.3 < takes[2]);
        }
        struct measured got = {0}; /* How many trips of each kind: there are only three kinds, but 64 points have many different trips. So that goes trip by trip if it can */
        struct tilefile_explain told;
        char why[256] = "";
        tilefile_explain_reset();
        CHECK(measure(&f.tf, NULL, &(struct measure){.box = &route_world, .of = "trip", .by = "kind"}, &got, why, sizeof why) == AREA_OK && got.groups == 4u);
        tilefile_explain_get(&told);
        CHECK_EQ_U64(k, told.by_track);
        for (uint32_t i = 0u; i < 4u; i++)
            CHECK(got.sums.points[i] == (i != 0u ? ROWS / 3u : 0u) && got.sums.sum[i] == (i != 0u ? TRIPS / 3u : 0u));
        measured_free(&got);
        close_file(&f);
    }
}

/* A state isn't one ship's: if many ships are everywhere, 64 points that follow each other in the order of time have as many pairs of a pixel and a state, and each one is written down. By
 * place only the times have to be read, in half to three quarters of the time. If all of them are in one pixel, 64 points have six such pairs, and by time it takes a sixth of what it takes if they
 * are everywhere. */
static void states_in_pixels_are_asked_by_place(void)
{
    const struct want_column cond[3] = {{0}, {0}, {0}};
    static struct groups want;
    static const struct {
        unsigned zoom, one, steps, asked;
    } kinds[] = {{0u, 0u, 100u, 60u}, /* everywhere in the tile with the whole world; */
                 {0u, 1u, 100u, 90u}, /* in one of its pixels; */
                 {0u, 0u, 4u, 3u},    /* in few steps with many points each: then the pairs are nearly all that it takes by time; */
                 {8u, 0u, 100u, 50u}}; /* and everywhere in a tile that is one of 65,536: its pixels are 256 times as fine */
    for (unsigned k = 0u; k < sizeof kinds / sizeof *kinds; k++) {
        const unsigned one = kinds[k].one, zoom = kinds[k].zoom;
        const uint64_t tile = zoom == 0u ? 0u : UINT64_C(0xB2D7) << 48;
        uint32_t x, y;
        geo_split(tile, &x, &y);
        const struct measure q = {.of = "state", .has_time = 1, .t0 = START, .t1 = START + (int64_t)kinds[k].asked * 600 - 1, .zoom = zoom, .x = zoom == 0u ? 0u : x >> 24, .y = zoom == 0u ? 0u : y >> 24};
        struct file f;
        double takes[4];
        make_columns(NAMES);
        columns.n = 4u;
        make_rows(NAMES, 600u, 0);
        for (size_t i = 0u; i < ROWS; i++) {
            rows[i].code = one ? below(UINT64_C(1) << 48) : tile | check_rand() >> 2u * zoom;
            rows[i].when = rows[i].ts = START + (int64_t)(i % kinds[k].steps) * 600;
            rows[i].v[STATE] = (int64_t)below(STATES);
            rows[i].values = packed(rows[i].v);
        }
        qsort(rows, ROWS, sizeof *rows, by_place);
        CHECK(open_file(&f, 600u, 1, 0, 0u) == 0);
        without_cache(&f);
        from_rows(&q, cond, STATE, START, 65536u, &want);
        const unsigned chosen = in_each_way(&f, &q, &want, STATE, takes);
        CHECK(chosen != 0u && (one || (chosen == 1u && takes[1] * 1.3 < takes[2])) && good_choice(takes, 1.1, 1e5));
        close_file(&f);
    }
}

/* Points that lie side by side and have a name of 4,000 each, and one of five kinds: how many names there are of each kind, how many kinds of each name, and each name's speed. Half of the
 * places hold too few points for a look at the names. Then it is known only that a name has six points: so its neighbors have other names. */
static void many_names_among_neighbors(void)
{
    enum { SHIPS = 4000, FEW = 5 };
    static unsigned char text[SHIPS][6];
    static const unsigned char *at[SHIPS], *kinds[FEW] = {(const unsigned char *)"\1a", (const unsigned char *)"\1b", (const unsigned char *)"\1c", (const unsigned char *)"\1d", (const unsigned char *)"\1e"};
    static unsigned char there[SHIPS + 1][FEW + 1];
    static uint32_t number[ROWS][3]; /* each point's speed, ship and kind, 0: none */
    static struct groups want;
    const struct area_box boxes[] = {{.x0 = 1000u, .y0 = 1000u, .x1 = UINT32_MAX / 2u, .y1 = UINT32_MAX - 1000u}, {.x0 = 1000u, .y0 = 1000u, .x1 = UINT32_MAX - 1000u, .y1 = UINT32_MAX - 1000u}};
    static const struct {
        const char *of, *by;
        unsigned counted, group; /* columns */
    } asks[] = {{"ship", "kind", 1u, 2u}, {"kind", "ship", 2u, 1u}, {"speed", "ship", 0u, 1u}};
    for (uint32_t i = 0u; i < SHIPS; i++) {
        char name[8];
        snprintf(name, sizeof name, "s%04u", (unsigned)i);
        text[i][0] = 5u;
        memcpy(text[i] + 1, name, 5u);
        at[i] = text[i];
    }
    columns = (struct columns){.n = 3u, .c = {{.name = "speed", .decimals = 1u, .lowest = 0, .most = 1023u},
                                              {.name = "ship", .category = 1, .lowest = 1, .most = 4095u, .names = SHIPS, .name_at = at},
                                              {.name = "kind", .category = 1, .lowest = 1, .most = 7u, .names = FEW, .name_at = kinds}}};
    for (size_t i = 0u; i < ROWS; i++) {
        rows[i].code = check_rand();
        rows[i].when = rows[i].ts = START + (int64_t)(i % 100u) * 600;
        rows[i].values = (below(1000u) + 1u) << 15 | (1u + below(SHIPS)) << 3 | (1u + below(FEW));
    }
    qsort(rows, ROWS, sizeof *rows, by_place);
    for (size_t i = 0u; i < ROWS; i++) {
        number[i][0] = (uint32_t)(rows[i].values >> 15);
        number[i][1] = (uint32_t)(rows[i].values >> 3 & 4095u);
        number[i][2] = (uint32_t)(rows[i].values & 7u);
    }
    for (unsigned kind = 0u; kind < 4u; kind++) {
        struct file f;
        CHECK(open_file(&f, 600u, kind % 2u != 0u, kind / 2u != 0u ? TRACKS : 0, 0u) == 0);
        without_cache(&f);
        for (size_t ask = 0u; ask < 18u; ask++) {
            const size_t a = ask % 3u;
            const int64_t steps = ask / 3u % 3u == 0u ? 100 : ask / 3u % 3u == 1u ? 50 : 5;
            const struct measure q = {.box = &boxes[ask / 9u], .of = asks[a].of, .by = asks[a].by, .has_time = steps != 100, .t0 = START, .t1 = START + steps * 600 - 1};
            double takes[4];
            memset(&want, 0, sizeof want);
            memset(want.least, 0xFF, sizeof want.least);
            memset(there, 0, sizeof there);
            want.n = (asks[a].group == 1u ? SHIPS : FEW) + 1u;
            for (size_t i = 0u, pixel = 0u; i < ROWS; i++) {
                if (!in_place(&q, rows[i].code, &pixel) || (q.has_time && rows[i].when > q.t1))
                    continue;
                const uint32_t group = number[i][asks[a].group], its = number[i][asks[a].counted];
                unsigned char *const seen = &there[number[i][1]][number[i][2]];
                want.points[group]++;
                want.with[group]++;
                want.sum[group] += asks[a].counted == 0u ? its : *seen == 0u;
                *seen = 1u;
                want.least[group] = its < want.least[group] ? its : want.least[group];
                want.most[group] = its > want.most[group] ? its : want.most[group];
            }
            const unsigned chosen = in_each_way(&f, &q, &want, (int)asks[a].counted, takes);
            takes[0] /= chosen == 3u ? 2.5 : 1.0; /* nearly all of this work is for the names, and that doesn't take longer in tracks than elsewhere */
            takes[3] /= 2.5;
            CHECK(chosen != 0u && good_choice(takes, steps == 5 ? 2.5 : 1.1, 1e5)); /* of a few points in tracks the program expects too much */
        }
        close_file(&f);
    }
}

/* One receiver said 1980 before it knew the date. So the file has 63,000 steps of six hours, and all other points lie in 112 of them: in a window of 28 days, which are a 560th of the time, all points
 * have to be looked at. That is what such a question costs, and what is reckoned with. (How fast on average, in half the world: ship by ship, a fifth to a ninth of what it takes by place. By the
 * clock it would seem to be less by place.) */
static void one_wrong_date(void)
{
    enum { HOURS = 28 * 24, YEARS = 43 * 365 * 24 };
    const struct area_box half = {.x0 = 1000u, .y0 = 1000u, .x1 = UINT32_MAX / 2u, .y1 = UINT32_MAX - 1000u};
    const struct want_column cond[3] = {{0}, {0}, {0}};
    static struct groups want;
    const int64_t begin = START - START % 21600;
    make_columns(NAMES);
    make_rows(NAMES, 21600u, SECONDS);
    for (size_t i = 0u; i < ROWS; i++) {
        rows[i].code = check_rand();
        rows[i].when = rows[i].ts = i == 0u ? begin - YEARS * INT64_C(3600) : begin + (int64_t)below(HOURS * 3600u);
        rows[i].v[TYPE] = (int64_t)below(NAMES); /* not one that most points have: they would be a single stretch of the tracks */
        rows[i].values = packed(rows[i].v);
    }
    qsort(rows, ROWS, sizeof *rows, by_place);
    for (int kind = 0; kind < 4; kind++) { /* without and with the order of time, and both with tracks */
        struct file f;
        CHECK(open_file(&f, 21600u, kind % 2, kind / 2 != 0 ? TRACKS : SECONDS, 0u) == 0);
        without_cache(&f);
        const struct measure alone = {.every = 3600u, .has_time = 1, .t0 = begin, .t1 = begin + HOURS * 3600 - 1, .box = &route_world}; /* the time index tells this by itself */
        uint64_t work = UINT64_MAX / 2u;
        for (int turn = 0; turn < 3; turn++) { /* with all that there is, with just enough, and with one unit less */
            struct measure q = alone;
            struct measured got;
            char why[256] = "";
            q.most = turn == 2 ? work - 1u : work;
            const int rc = measure(&f.tf, NULL, &q, &got, why, sizeof why);
            CHECK(rc == (turn == 2 ? AREA_LIMIT : AREA_OK));
            if (rc != AREA_OK)
                continue;
            uint64_t sum = 0u;
            for (uint32_t i = 0u; i < got.groups; i++)
                sum += got.sums.points[i];
            CHECK(got.groups == HOURS && sum == ROWS - 1u);
            work = got.work;
            measured_free(&got);
        }
        CHECK(work > (ROWS - 1u) * UINT64_C(40)); /* the seconds of so many points are read, not of the few that would be in the window if the 43 years had as many points each */
        for (unsigned ask = 0u; kind % 2 != 0 && ask < 6u; ask++) { /* and which types there are in each hour, or how fast they are, in 28 days or in one, and in all the 28: with the order of time it
                                                                      * is known, also of so few points, how many of them are in a window */
            const int of = ask % 2u == 0u ? TYPE : SPEED;
            const int64_t hours = ask / 2u == 1u ? 24 : HOURS;
            const struct measure q = {.box = &half, .of = columns.c[of].name, .every = ask < 4u ? 3600u : 0u, .has_time = 1, .t0 = begin, .t1 = begin + hours * 3600 - 1};
            double takes[4];
            from_rows(&q, cond, of, begin, ask < 4u ? (uint32_t)hours : 1u, &want);
            const unsigned chosen = in_each_way(&f, &q, &want, of, takes);
            CHECK(chosen != 0u && good_choice(takes, 1.5, 1e5));
        }
        close_file(&f);
    }
}

/* By time a question takes about half as long if the cache keeps these points, and by place nearly as long as without: so a longer window is asked by time. */
static void a_cache_favors_the_order_of_time(void)
{
    const struct area_box most = {.x0 = 1000u, .y0 = 1000u, .x1 = UINT32_MAX - 1000u, .y1 = UINT32_MAX - 1000u}; /* its edges cut every step's block */
    static const unsigned ways[][3] = {{80u, 2u, 2u}, {142u, 1u, 2u}, {250u, 1u, 1u}}; /* minutes, and the way without a cache (by time up to 115 minutes) and with one (178) */
    const struct want_column cond[3] = {{0}, {0}, {0}};
    static struct groups want;
    struct file f;
    double takes[4];
    make_columns(NAMES);
    make_rows(NAMES, 60u, 0);
    for (size_t i = 0u; i < ROWS; i++) {
        rows[i].code = check_rand();
        rows[i].when = rows[i].ts = START + (int64_t)(i % 480u) * 60;
    }
    qsort(rows, ROWS, sizeof *rows, by_place);
    CHECK(open_file(&f, 60u, 1, 0, 0u) == 0);
    without_cache(&f);
    for (int kept = 0; kept < 2; kept++) {
        for (size_t i = 0u; i < sizeof ways / sizeof *ways; i++) {
            const struct measure q = {.box = &most, .of = "speed", .has_time = 1, .t0 = START, .t1 = START + ways[i][0] * 60 - 1};
            from_rows(&q, cond, SPEED, START, 1u, &want);
            CHECK(in_each_way(&f, &q, &want, SPEED, takes) == ways[i][1 + kept]);
        }
        if (!kept)
            tilefile_set_cache(&f.tf, f.cache = blkcache_new(16u));
        CHECK(f.cache != NULL);
    }
    close_file(&f);
}

static void few_points_are_asked_by_place(void)
{
    const struct area_box most = {.x0 = 1000u, .y0 = 1000u, .x1 = UINT32_MAX - 1000u, .y1 = UINT32_MAX - 1000u}; /* its edges cut every step's block */
    enum { CORNERS = 64 };
    struct area_polygon poly, round;
    static const double corners[8] = {-179.0, -84.0, -1.0, -84.5, -1.5, 84.0, -179.5, 84.5};
    double many[2 * CORNERS];
    static struct groups want;
    const char *no = NULL;
    make_columns(1u);
    make_rows(1u, 60u, 0);
    for (size_t i = 0u; i < ROWS; i++)
        rows[i].code = check_rand() & ~(UINT64_C(1) << 62); /* in the west */
    qsort(rows, ROWS, sizeof *rows, by_place);
    for (size_t i = 0u; i < ROWS; i++) { /* 200 points close to each other are fast, and 40 in each block; the others are slow, but not in the first block */
        rows[i].v[SPEED] = i >= 9000u && i < 9200u ? 900 : i % 4096u >= 2000u && i % 4096u < 2040u ? 800 : (int64_t)(i % 100u + (i < 4096u ? 500u : 0u));
        rows[i].values = (uint64_t)(rows[i].v[SPEED] + 51) << 40;
        rows[i].v[TYPE] = rows[i].v[REACH] = NONE;
    }
    struct file f;
    CHECK(open_file(&f, 60u, 1, 0, 0u) == 0 && area_make_poly(corners, 4u, &poly, &no) == 0);
    without_cache(&f);
    for (unsigned i = 0u; i < CORNERS; i++) {
        const double angle = (double)i * 6.283185307179586 / (double)CORNERS;
        many[2u * i] = -90.0 + 85.0 * cos(angle);
        many[2u * i + 1u] = 80.0 * sin(angle);
    }
    CHECK(area_make_poly(many, CORNERS, &round, &no) == 0);
    int64_t first = INT64_MAX;
    for (size_t i = 0u; i < ROWS; i++)
        first = rows[i].when < first ? rows[i].when : first;
    static const struct {
        const char *text;
        int64_t lo, hi;
        int few;
    } conditions[] = {{"speed:0..9.9", 0, 99, 0}, {"speed:90", 900, 900, 1}, {"speed:80", 800, 800, 1}, {"speed:95", 950, 950, 1}};
    /* A box, a polygon, a tile, and a polygon with so many sides that looking at them for the points of 65 minutes takes longer than to find its places and read all times there. */
    static const int64_t lasts[2][4] = {{299, 299, 299, 3899}, {3899, 3899, 3899, 3899}};
    for (unsigned kind = 0u; kind < 4u; kind++) {
        for (size_t i = 0u; i < sizeof conditions / sizeof *conditions; i++) {
            const int few = conditions[i].few || kind == 3u;
            const struct want_column cond[3] = {{.asked = 1, .n = 1, .lo = {conditions[i].lo}, .hi = {conditions[i].hi}}, {0}, {0}};
            const struct measure q = {.box = kind == 0u ? &most : NULL, .poly = kind == 1u ? &poly : kind == 3u ? &round : NULL, .where = conditions[i].text, .of = "speed", .has_time = 1,
                                      .t0 = first, .t1 = first + lasts[few][kind], .every = kind != 2u ? 60u : 0u};
            const uint32_t groups = kind != 2u ? (uint32_t)(lasts[few][kind] + 1) / 60u : 65536u;
            double takes[4];
            from_rows(&q, cond, SPEED, first, groups, &want);
            const unsigned chosen = in_each_way(&f, &q, &want, SPEED, takes);
            CHECK(chosen == (few ? 1u : 2u) && good_choice(takes, 2.5, 1e5));
        }
    }
    struct gpt2_cursor *const c = gpt2_cursor_acquire(f.tf.v2);
    for (unsigned i = 0u; c != NULL && i < 200u; i++) { /* where a tile's points begin and end */
        const unsigned zoom = i % 7u;
        const uint32_t x = (uint32_t)below(UINT64_C(1) << zoom), y = (uint32_t)below(UINT64_C(1) << zoom);
        uint64_t from = 1u, to = 0u, before = 0u, in = 0u;
        for (size_t k = 0u; k < ROWS; k++) {
            const struct geo_tile at = geo_tile_of(rows[k].code, zoom);
            in += at.x == x && at.y == y;
            before += rows[k].code < geo_code((uint32_t)((uint64_t)x << (32u - zoom)), (uint32_t)((uint64_t)y << (32u - zoom)));
        }
        CHECK(gpt2_tile_range(c, zoom, x, y, &from, &to) == 0 && to - from == in && (in == 0u || from == before));
    }
    CHECK(c != NULL && gpt2_tile_range(c, 3u, 8u, 0u, &(uint64_t){0}, &(uint64_t){0}) != 0 && gpt2_cursor_error(c)->code == GPT2_E_ARG);
    gpt2_cursor_release(c);
    struct tilefile fresh = {0};
    struct tilefile_explain looks_at;
    uint64_t begins = 1u, ends = 0u;
    CHECK(tilefile_open(f.path, &fresh) == TILEFILE_OK);
    struct gpt2_cursor *const world = gpt2_cursor_new(fresh.v2);
    tilefile_explain_reset();
    CHECK(world != NULL && gpt2_tile_range(world, 0u, 0u, 0u, &begins, &ends) == 0 && begins == 0u && ends == ROWS);
    tilefile_explain_get(&looks_at);
    CHECK(looks_at.chunk_reads == 0u && looks_at.cache_hits == 0u); /* all points are in it */
    gpt2_cursor_free(world);
    tilefile_close(&fresh);
    /* What a question costs: to read all of its points' times, whether that is known from the start or found out batch by batch. */
    struct measured one, batches;
    char why[256];
    gpt2_set_way_for_test(1);
    const struct measure q = {.box = &most, .has_time = 1, .t0 = first, .t1 = first + 3899, .every = 60u};
    struct measure any = q;
    any.where = "speed:any,";
    CHECK(measure(&f.tf, NULL, &q, &one, why, sizeof why) == AREA_OK && measure(&f.tf, NULL, &any, &batches, why, sizeof why) == AREA_OK);
    gpt2_set_way_for_test(0);
    uint64_t in = 0u, through = 0u;
    for (uint32_t g = 0u; g < batches.groups; g++)
        in += batches.sums.points[g];
    const uint64_t apart = UINT64_C(32) * in; /* so much more costs each of 64 points if they belong to several groups. Without a condition nobody looks at 64 at a time */
    CHECK(one.work > ROWS && in > 5000u && batches.work > one.work / 10u * 9u + apart && batches.work < one.work / 10u * 12u + apart);
    measured_free(&one);
    measured_free(&batches);
    /* All points' numbers in one run, or pixel by pixel in some 20,000 runs: then each point that the condition lets through costs 32 numbers more, but for those of a frame's
     * first pixel. */
    uint64_t others = 0u, pixel = UINT64_MAX;
    for (size_t i = 0u, apart_now = 0u; i < ROWS; i++) {
        if (i % 64u == 0u) {
            pixel = UINT64_MAX;
            apart_now = 0u;
        }
        if (rows[i].v[SPEED] < 0 || rows[i].v[SPEED] > 50)
            continue;
        apart_now |= pixel != UINT64_MAX && pixel != rows[i].code >> 48;
        pixel = rows[i].code >> 48;
        others += apart_now;
    }
    const struct measure at_once = {.box = &route_world, .where = "speed:0..5", .of = "speed"}, pixels = {.where = "speed:0..5", .of = "speed"};
    CHECK(measure(&f.tf, NULL, &at_once, &one, why, sizeof why) == AREA_OK && measure(&f.tf, NULL, &pixels, &batches, why, sizeof why) == AREA_OK);
    for (uint32_t g = 0u; g < batches.groups; g++)
        through += batches.sums.points[g];
    CHECK(one.work > ROWS && through > 9000u && through == one.sums.points[0]);
    CHECK(others > through / 2u && others < through);
    CHECK_EQ_U64(one.work + 32u * others, batches.work);
    measured_free(&one);
    measured_free(&batches);
    /* The polygon's points of ten minutes are found by time. But to know that most points meet the condition its places were looked for first, and that is work, too. */
    const struct measure minutes = {.poly = &poly, .where = "speed:0..9.9", .of = "speed", .has_time = 1, .t0 = first, .t1 = first + 599, .every = 60u};
    struct tilefile_explain told;
    const uint64_t looks = search_looks(&f, &poly, 1u);
    tilefile_explain_reset();
    CHECK(measure(&f.tf, NULL, &minutes, &one, why, sizeof why) == AREA_OK);
    tilefile_explain_get(&told);
    CHECK(told.by_time == 1u && looks > 10000u && one.groups == 10u && one.sums.points[0] > 100u);
    gpt2_set_way_for_test(2);
    CHECK(measure(&f.tf, NULL, &minutes, &batches, why, sizeof why) == AREA_OK && batches.groups == 10u && memcmp(batches.sums.points, one.sums.points, 10u * sizeof *one.sums.points) == 0 &&
          memcmp(batches.sums.sum, one.sums.sum, 10u * sizeof *one.sums.sum) == 0);
    gpt2_set_way_for_test(0);
    const uint64_t both = batches.work + looks * 16u, sample = 2u * (8192u + 4096u * 2u); /* of the six blocks two are looked at first, if the places are known */
    if (one.work + sample < both || one.work > both + sample)
        fprintf(stderr, "work %" PRIu64 ", without the places %" PRIu64 ", looks %" PRIu64 "\n", one.work, batches.work, looks);
    CHECK(one.work + sample >= both && one.work <= both + sample);
    measured_free(&one);
    measured_free(&batches);
    close_file(&f);
}

/* Points in the order of times in a polygon that cuts nearly every square: each look at one of its sides is work, for one share or many. If all points are of one step, one share
 * has all of it. */
static void looks_at_sides_are_work(void)
{
    enum { POINTS = 170000, STEPS = 40, CORNERS = 64 };
    char path[] = "/tmp/gpstiles_ut_sides_XXXXXX", why[256];
    struct pt_rec *const pts = malloc(POINTS * sizeof *pts);
    double corners[2 * CORNERS];
    struct area_polygon poly;
    const char *no = NULL;
    const int fd = mkstemp(path);
    CHECK(pts != NULL && fd >= 0 && close(fd) == 0);
    for (unsigned i = 0u; i < CORNERS; i++) { /* a comb with 31 teeth */
        corners[2u * i] = -80.0 + 160.0 * (double)i / (double)(CORNERS - 3);
        corners[2u * i + 1u] = i % 2u == 0u ? -60.0 : 70.0;
    }
    corners[2u * CORNERS - 4u] = 80.0;
    corners[2u * CORNERS - 2u] = -80.0;
    corners[2u * CORNERS - 3u] = corners[2u * CORNERS - 1u] = -70.0;
    CHECK(area_make_poly(corners, CORNERS, &poly, &no) == 0);
    for (unsigned steps = 1u; steps <= STEPS; steps += STEPS - 1u) {
        uint64_t in[STEPS] = {0u};
        struct tilefile tf;
        for (size_t i = 0u; i < POINTS; i++) {
            const double lon = -90.0 + 180.0 * (double)below(1000000u) / 1e6, lat = -75.0 + 150.0 * (double)below(1000000u) / 1e6;
            pts[i] = (struct pt_rec){.code = geo_code(geo_world_x(lon), geo_world_y(lat)), .ts = START + (int64_t)(i % steps) * 60};
            in[i % steps] += in_polygon(&poly, geo_world_x(lon), geo_world_y(lat)) != 0;
        }
        CHECK(build_by_time_file(path, pts, POINTS, 60u) == 0 && tilefile_open(path, &tf) == TILEFILE_OK);
        gpt2_set_way_for_test(2);
        uint64_t work = 0u;
        for (unsigned shares = 1u; shares <= 64u; shares *= 8u) {
            struct measure q = {.poly = &poly, .every = 60u};
            measure_set_shares_for_test(shares);
            for (unsigned turn = 0u; turn < 7u; turn++) { /* as much as is usual; just enough, and one number less; half of it twice; far more than there can be; hardly any */
                static const struct {
                    uint32_t effort;
                    int enough;
                } how[7] = {{0u, 1}, {1u, 1}, {1u, 0}, {2u, 1}, {1u, 0}, {4u, 1}, {1u, 0}};
                struct measured got;
                q.effort = how[turn].effort;
                q.most = turn == 0u ? 0u : turn == 1u ? work : turn == 2u ? work - 1u : turn < 5u ? work / 2u + 1u : turn == 5u ? (UINT64_C(1) << 62) + 1u : 10000u;
                const int rc = measure(&tf, NULL, &q, &got, why, sizeof why);
                if (rc != (how[turn].enough ? AREA_OK : AREA_LIMIT) || (rc == AREA_OK && work != 0u && got.work != work))
                    fprintf(stderr, "steps %u, shares %u, turn %u: %d %s; work %" PRIu64 ", before %" PRIu64 "\n", steps, shares, turn, rc, why, got.work, work);
                CHECK(rc == (how[turn].enough ? AREA_OK : AREA_LIMIT));
                CHECK(rc == AREA_OK || shares > 1u || got.work <= q.most); /* it ends before it would be too much; several shares find out a little later */
                if (rc != AREA_OK)
                    continue;
                /* Five of six points lie in the polygon's box, and each is compared with all sides: 2 ns, or 16 numbers, for each of them. */
                CHECK(got.groups == steps && got.work > (uint64_t)POINTS / 5u * 4u * CORNERS * 16u && (work == 0u || got.work == work));
                for (unsigned i = 0u; i < steps; i++)
                    CHECK_EQ_U64(in[i], got.sums.points[i]);
                work = got.work;
                measured_free(&got);
            }
        }
        measure_set_shares_for_test(0u);
        gpt2_set_way_for_test(0);
        tilefile_close(&tf);
    }
    free(pts);
    (void)unlink(path);
}

/* However many points there are, and in however few steps: each is in one share. */
static void each_point_is_in_one_share(void)
{
    static const size_t sizes[] = {1u, 7u, 4095u, 4096u, 4097u, 8192u, 8197u, 12295u};
    static struct pt_rec pts[12295];
    char path[] = "/tmp/gpstiles_ut_shares_XXXXXX", why[256];
    const int fd = mkstemp(path);
    CHECK(fd >= 0 && close(fd) == 0);
    for (size_t s = 0u; s < sizeof sizes / sizeof *sizes; s++) {
        struct tilefile tf;
        for (size_t i = 0u; i < sizes[s]; i++)
            pts[i] = (struct pt_rec){.code = check_rand(), .ts = START + (int64_t)(i % 5u) * 60};
        CHECK(build_by_time_file(path, pts, sizes[s], 60u) == 0 && tilefile_open(path, &tf) == TILEFILE_OK);
        for (int way = 1; way <= 2; way++) {
            for (unsigned shares = 1u; shares <= 90u; shares += shares < 10u ? 1u : 16u) {
                struct measured got;
                const struct measure q = {.box = &route_world, .every = 60u};
                gpt2_set_way_for_test(way);
                measure_set_shares_for_test(shares);
                CHECK(measure(&tf, NULL, &q, &got, why, sizeof why) == AREA_OK && got.groups == (sizes[s] < 5u ? sizes[s] : 5u));
                for (uint32_t i = 0u; i < got.groups; i++)
                    CHECK_EQ_U64((sizes[s] + 4u - i) / 5u, got.sums.points[i]);
                measured_free(&got);
            }
        }
        measure_set_shares_for_test(0u);
        gpt2_set_way_for_test(0);
        tilefile_close(&tf);
    }
    (void)unlink(path);
}

/* Files whose points have no values: without times, with them, and a .gpt. */
static void points_without_values(void)
{
    const struct area_box all = {.x1 = UINT32_MAX, .y1 = UINT32_MAX};
    struct measured got;
    struct measure q;
    char why[256], path[] = "/tmp/gpstiles_ut_values_XXXXXX";
    make_columns(1u);
    make_rows(1u, 60u, 0);
    static struct pt_rec pts[ROWS];
    for (size_t i = 0u; i < ROWS; i++)
        pts[i] = (struct pt_rec){rows[i].code, rows[i].ts};
    const int fd = mkstemp(path);
    CHECK(fd >= 0 && close(fd) == 0);
    for (unsigned kind = 0u; kind < 3u; kind++) {
        const struct measure about[] = {{.box = &all, .of = "speed"}, {.box = &all, .by = "type"}, {.box = &all, .where = "speed:1"}, {.of = "speed"}};
        const struct measure_list list = {.values = 1, .limit = 1u};
        uint64_t given = 0u;
        struct tilefile tf;
        CHECK((kind == 2u ? build_by_time_file(path, pts, ROWS, 60u) : build_plain_file(path, pts, ROWS, kind == 0u ? 1 : 2)) == 0 && tilefile_open(path, &tf) == TILEFILE_OK);
        CHECK(measure_columns(&tf, NULL) == NULL);
        for (size_t i = 0u; i < sizeof about / sizeof *about; i++)
            CHECK(measure(&tf, NULL, &about[i], &got, why, sizeof why) == MEASURE_WRONG && strcmp(why, MEASURE_NO_VALUES) == 0);
        q = (struct measure){.box = &all};
        CHECK(measure_rows(&tf, NULL, &q, &list, &given, why, sizeof why) == MEASURE_WRONG && strcmp(why, MEASURE_NO_VALUES) == 0);
        int rc = measure(&tf, NULL, &q, &got, why, sizeof why);
        CHECK(kind == 0u ? rc == MEASURE_WRONG && strcmp(why, MEASURE_NO_VALUES) == 0 : rc == AREA_OK && got.groups == 1u && got.sums.points[0] == ROWS);
        if (kind != 0u)
            measured_free(&got);
        q.every = 3600u;
        rc = measure(&tf, NULL, &q, &got, why, sizeof why);
        CHECK(kind != 2u ? rc == MEASURE_WRONG && strcmp(why, kind == 0u ? MEASURE_NO_VALUES : "the points have no times") == 0
                         : rc == AREA_OK && got.groups == 3u && got.begin % 3600 == 0 && got.sums.points[0] + got.sums.points[1] + got.sums.points[2] == ROWS);
        if (kind == 2u)
            measured_free(&got);
        q = (struct measure){.box = &all, .has_time = 1, .t0 = START, .t1 = INT64_MAX};
        CHECK(kind == 2u || measure(&tf, NULL, &q, &got, why, sizeof why) == MEASURE_WRONG);
        tilefile_close(&tf);
    }
    unlink(path);
}

/* Two points, and where the spans of time that a question without a window asks for begin. */
static void spans_begin_at_multiples(void)
{
    static const struct {
        int64_t first, last;
        uint64_t every;
        int64_t begin;
        uint32_t groups;
    } its[] = {
        {1700000123, 1700003723, 86400u, 1699920000, 1u}, /* midnight */
        {1700000123, 1700003723, 3600u, 1699999200, 2u},
        {86399, 86400, 86400u, 0, 2u},
        {86400, 86401, 86400u, 86400, 1u},
        {-1, 0, 60u, -60, 2u},
        {-60, -1, 60u, -60, 1u},
        {-61, 59, 60u, -120, 3u},
        {-7, 7, 1u, -7, 15u},
        {-1, 1, UINT64_C(1) << 36, -(INT64_C(1) << 36), 2u},
        {1, 2, UINT64_C(1) << 36, 0, 1u},
        {-1, 1, (UINT64_C(1) << 36) + 1u, 0, 0u}, /* refused */
        {1, 2, UINT64_MAX, 0, 0u},
    };
    const struct area_box all = {.x1 = UINT32_MAX, .y1 = UINT32_MAX};
    char path[] = "/tmp/gpstiles_ut_values_XXXXXX";
    const int fd = mkstemp(path);
    CHECK(fd >= 0 && close(fd) == 0);
    for (size_t i = 0u; i < sizeof its / sizeof *its; i++) {
        struct pt_rec pts[2] = {{.code = 5u, .ts = its[i].first}, {.code = 9u, .ts = its[i].last}};
        struct tilefile tf;
        struct measured got;
        char why[256];
        CHECK(build_by_time_file(path, pts, 2u, 1u) == 0 && tilefile_open(path, &tf) == TILEFILE_OK);
        for (int turn = 0; turn < 6; turn++) { /* without a window, or with one that has no beginning */
            const int way = turn % 3;
            const struct measure q = {.box = &all, .every = its[i].every, .has_time = turn >= 3, .t0 = INT64_MIN, .t1 = INT64_MAX - turn};
            gpt2_set_way_for_test(way);
            const int rc = measure(&tf, NULL, &q, &got, why, sizeof why);
            gpt2_set_way_for_test(0);
            if (its[i].groups == 0u) {
                CHECK(rc == MEASURE_WRONG && strcmp(why, "every: more than 68719476736 seconds") == 0);
                continue;
            }
            if (rc != AREA_OK || got.begin != its[i].begin || got.groups != its[i].groups)
                fprintf(stderr, "question %zu, way %d: %d, begin %" PRId64 ", %u groups\n", i, way, rc, got.begin, (unsigned)got.groups);
            CHECK(rc == AREA_OK && got.begin == its[i].begin && got.groups == its[i].groups);
            CHECK(got.sums.points[0] == (got.groups == 1u ? 2u : 1u) && got.sums.points[got.groups - 1u] == got.sums.points[0]);
            measured_free(&got);
        }
        tilefile_close(&tf);
    }
    unlink(path);
}

static void questions_without_an_answer(void)
{
    static const struct {
        const char *where, *of, *by, *why;
    } wrong[] = {
        {NULL, "sped", NULL, "of: the points have no column 'sped'"},
        {NULL, "typ", NULL, "of: the points have no column 'typ'"},
        {NULL, NULL, "speed", "by: the points have no column of names 'speed'"},
        {NULL, NULL, "typ", "by: the points have no column of names 'typ'"},
        {"type:tanker", NULL, NULL, "where: no point has the name 'tanker'"},
        {"speed:1..2;type:a%3Bb,tanker%21;far:7", "speed", "type", "where: no point has the name 'tanker%21'"},
        {"speed:x", "speed", NULL, "where: 'x' is no number and no LOW..HIGH for speed"},
        {"depth:1", NULL, NULL, "where: the points have no column 'depth'"},
    };
    const struct area_box all = {.x1 = UINT32_MAX, .y1 = UINT32_MAX};
    struct measured got;
    struct file f;
    char why[256];
    make_columns(NAMES);
    make_rows(NAMES, 60u, 1);
    CHECK(open_file(&f, 60u, 1, 1, 0u) == 0);
    int64_t last = INT64_MIN;
    for (size_t i = 0u; i < ROWS; i++)
        last = rows[i].when > last ? rows[i].when : last;
    for (size_t i = 0u; i < sizeof wrong / sizeof *wrong; i++) {
        const struct measure q = {.box = &all, .where = wrong[i].where, .of = wrong[i].of, .by = wrong[i].by};
        why[0] = '\0';
        const int rc = measure(&f.tf, NULL, &q, &got, why, sizeof why);
        if (rc != MEASURE_WRONG || strcmp(why, wrong[i].why) != 0)
            fprintf(stderr, "%d '%s', not '%s'\n", rc, why, wrong[i].why);
        CHECK(rc == MEASURE_WRONG && strcmp(why, wrong[i].why) == 0);
    }
    struct measure q;
    for (unsigned i = 0u; i < 3u; i++) { /* they would be groups of groups */
        q = (struct measure){.box = i == 0u ? &all : NULL, .by = i != 1u ? "type" : NULL, .every = i != 2u ? 60u : 0u};
        CHECK(measure(&f.tf, NULL, &q, &got, why, sizeof why) == MEASURE_WRONG && strcmp(why, "by and every: ask for one of them") == 0);
    }
    /* The largest number of spans, and one more. */
    q = (struct measure){.box = &all, .every = 1u, .has_time = 1, .t0 = last - 65535, .t1 = INT64_MAX};
    CHECK(measure(&f.tf, NULL, &q, &got, why, sizeof why) == AREA_OK && got.groups == 65536u && got.begin == q.t0 && got.sums.points[65535] > 0u);
    measured_free(&got);
    q.t0--;
    CHECK(measure(&f.tf, NULL, &q, &got, why, sizeof why) == MEASURE_WRONG && strcmp(why, "every: more than 65536 spans of time") == 0);
    /* Of all points, at any time, the answer is in the pages: less work than one look at each point. */
    q = (struct measure){.box = &all, .of = "speed"};
    CHECK(measure(&f.tf, NULL, &q, &got, why, sizeof why) == AREA_OK && got.sums.points[0] == ROWS && got.work < ROWS);
    measured_free(&got);
    q.box = NULL;
    q.zoom = GEO_MAX_ZOOM + 1u;
    CHECK(measure(&f.tf, NULL, &q, &got, why, sizeof why) < 0);
    close_file(&f);
}

static void measured_in_segments(void)
{
    static const struct way ways[] = {{NAMES, 60u, 1, 0, 4u, 100000u, 2}, {33u, 600u, 0, 1, 3u, 100000u, 2}, {NAMES, 60u, 1, 1, 2u, 100000u, 2}, {NAMES, 60u, 0, TRACKS, 4u, 100000u, 2}, {5u, 600u, 1, TRACKS, 3u, 100000u, 2}};
    for (size_t k = 0u; k < sizeof ways / sizeof *ways; k++) {
        const struct way *const w = &ways[k];
        const struct manifest_merge_opts opts = {.mem_bytes = 0u};
        char dir[] = "/tmp/gpstiles_ut_values_XXXXXX", parts_dir[] = "/tmp/gpstiles_ut_values_XXXXXX", path[PARTS + 3][64], man[64], err[256];
        struct manifest_commit_info info;
        struct manifest *m = NULL;
        CHECK(make_segments(w, dir, parts_dir, path, man) == 0);
        CHECK(k == 1u || manifest_cmd_rollup(man, &opts, &info, err, sizeof err) == 0); /* it has no values: never asked */
        struct blkcache *const cache = k != 0u ? blkcache_new(8u) : NULL;
        CHECK(manifest_open(man, cache, &m, err, sizeof err) == 0 && m->seg_count == w->parts);
        measure_anything(NULL, m, w->step, ANCHOR, w->seconds, w->by_time, 160);
        manifest_close(m);
        blkcache_free(cache);
        rm_tree_shallow(dir);
        rm_tree_shallow(parts_dir);
    }
}

/* ---- Through the library (include/gpstiles.h) */

/* Where each of the dataset's rows stands in rows[]: segment by segment. */
static uint32_t given[ROWS];

static double lon_of(uint32_t x)
{
    return geo_lon(x + 0.5);
}

static double lat_of(uint32_t y)
{
    return geo_lat(y + 0.5);
}

/* The question's place, time and conditions as the library wants them. Returns 0 if it can't: the library refuses polygons whose sides cross. */
static int to_library(const struct measure *q, gpstiles_where *w, double corners[2u * AREA_POLY_MAX_VERTS])
{
    *w = (gpstiles_where){.struct_size = sizeof *w, .t0 = q->t0, .t1 = q->t1, .values = q->where, .corners = corners};
    w->use = (q->has_time ? GPSTILES_WHERE_TIME : 0u) | (q->where != NULL ? GPSTILES_WHERE_VALUES : 0u);
    if (q->box != NULL) {
        w->use |= GPSTILES_WHERE_BBOX;
        w->west = lon_of(q->box->x0);
        w->east = lon_of(q->box->x1);
        w->north = lat_of(q->box->y0);
        w->south = lat_of(q->box->y1);
    }
    if (q->poly == NULL)
        return 1;
    struct area_polygon same;
    const char *why;
    w->use |= GPSTILES_WHERE_POLYGON;
    w->corner_count = q->poly->n;
    for (uint32_t i = 0u; i < q->poly->n; i++) {
        corners[2u * i] = lon_of(q->poly->v[i].x);
        corners[2u * i + 1u] = lat_of(q->poly->v[i].y);
    }
    return area_make_poly(corners, q->poly->n, &same, &why) == AREA_OK;
}

/* What the library must say of a group: values, not the numbers that stand for them. */
static int is_sum(const gpstiles_sums *got, const struct groups *want, uint32_t group, int of)
{
    const uint64_t with = of < 0 ? 0u : want->with[group];
    const int64_t below = of < 0 ? 0 : columns.c[of].lowest - 1;
    if (of >= 0 && columns.c[of].category)
        return got->points == want->points[group] && got->with_value == with && got->sum == (int64_t)want->sum[group] && got->least == 0 && got->most == 0;
    return got->points == want->points[group] && got->with_value == with && got->sum == (with == 0u ? 0 : below * (int64_t)with + (int64_t)want->sum[group]) &&
           got->least == (with == 0u ? 0 : below + (int64_t)want->least[group]) && got->most == (with == 0u ? 0 : below + (int64_t)want->most[group]);
}

/* Whether a row's numbers in the columns that a batch had are the ones of rows[]. */
static int has_numbers(const struct row *r, uint32_t *const numbers[3], uint32_t i)
{
    const uint32_t want[3] = {r->v[SPEED] == NONE ? 0u : (uint32_t)(r->v[SPEED] + 51), r->v[TYPE] == NONE ? 0u : (uint32_t)(r->v[TYPE] + 1),
                              r->v[REACH] == NONE ? 0u : (uint32_t)(r->v[REACH] + INT64_C(2147483648))};
    for (unsigned c = 0u; c < 3u; c++) {
        if (numbers[c] != NULL && numbers[c][i] != want[c])
            return 0;
    }
    return 1;
}

/* All rows of a question, read by one to three handles with batches of any size and columns; and once more as an Arrow stream. Each must come once, and no other. */
static int same_rows(gpstiles_dataset *ds, const gpstiles_where *where, const struct measure *q, const struct want_column cond[3])
{
    enum { MOST = 5000 };
    static unsigned char wanted[ROWS], seen[ROWS];
    static uint32_t number[3][MOST], x[MOST], y[MOST];
    static int64_t when[MOST];
    static uint64_t row[MOST];
    gpstiles_scan *scan[3] = {NULL};
    uint64_t most = 0u, n = 0u, want = 0u;
    size_t pixel;
    for (size_t i = 0u; i < ROWS; i++) {
        const struct row *const r = &rows[given[i]];
        wanted[i] = in_place(q, r->code, &pixel) && !(q->has_time && (r->when < q->t0 || r->when > q->t1)) && lets(cond, r);
        want += wanted[i];
    }
    memset(seen, 0, sizeof seen);
    const uint32_t handles = 1u + (uint32_t)below(3u);
    if (gpstiles_scan_open(ds, where, &scan[0], &most, NULL) != GPSTILES_OK || most < want || (q->where == NULL && most != want))
        return 0;
    for (uint32_t i = 1u; i < handles; i++) {
        if (gpstiles_scan_fork(scan[0], &scan[i], NULL) != GPSTILES_OK)
            return 0;
    }
    int ok = 1;
    for (uint32_t open = handles; ok && open > 0u;) {
        const uint32_t h = (uint32_t)below(open), look = (uint32_t)below(256u);
        uint32_t *const numbers[3] = {(look & 1u) != 0u ? number[0] : NULL, (look & 2u) != 0u ? number[1] : NULL, (look & 4u) != 0u ? number[2] : NULL};
        gpstiles_batch b = {.struct_size = sizeof b, .capacity = 1u + (uint32_t)below(below(2u) != 0u ? MOST : 40u), .row = row};
        b.values = (look & 7u) != 0u || (look & 8u) != 0u ? numbers : NULL;
        b.x = (look & 16u) != 0u ? x : NULL;
        b.y = (look & 32u) != 0u ? y : NULL;
        b.time = (look & 64u) != 0u ? when : NULL;
        const int rc = gpstiles_scan_next(scan[h], &b, NULL);
        ok = rc == GPSTILES_DONE || (rc == GPSTILES_OK && b.rows > 0u && b.first_row == row[0]);
        for (uint32_t i = 0u; ok && rc == GPSTILES_OK && i < b.rows; i++) {
            const uint64_t at = row[i];
            ok = at < ROWS && wanted[at] && !seen[at] && (i == 0u || at > row[i - 1u]);
            if (!ok)
                break;
            const struct row *const r = &rows[given[at]];
            uint32_t rx, ry;
            geo_split(r->code, &rx, &ry);
            seen[at] = 1u;
            ok = (b.x == NULL || x[i] == rx) && (b.y == NULL || y[i] == ry) && (b.time == NULL || when[i] == r->when) && (b.values == NULL || has_numbers(r, numbers, i));
            n++;
        }
        if (rc == GPSTILES_DONE) {
            gpstiles_scan_close(scan[h]);
            scan[h] = scan[--open];
            scan[open] = NULL;
        }
    }
    for (uint32_t i = 0u; i < handles; i++)
        gpstiles_scan_close(scan[i]);
    return ok && n == want;
}

static int bit_of(const struct ArrowArray *a, int64_t i)
{
    return a->buffers[0] == NULL || ((unsigned)((const unsigned char *)a->buffers[0])[i / 8] >> (i % 8) & 1u) != 0u;
}

/* The decimal text is what a reader of the file would see. */
static double from_text(int64_t units, uint32_t decimals)
{
    char text[DECIMAL_TEXT + 1u];
    text[decimal_text(units, decimals, text)] = '\0';
    return strtod(text, NULL);
}

/* Whether a batch has these values: `wanted` columns of values (bits), behind the row numbers. */
static int arrow_is_right(const struct ArrowArray *a, uint32_t which, uint64_t *rows_seen)
{
    int64_t none[3] = {0, 0, 0}, k = 1;
    const struct ArrowArray *of[3] = {NULL, NULL, NULL};
    if (a->children[0]->null_count != 0)
        return 0;
    const uint64_t *const row = a->children[0]->buffers[1];
    for (unsigned c = 0u; c < 3u; c++)
        of[c] = (which >> c & 1u) != 0u ? a->children[k++] : NULL;
    if (k != a->n_children)
        return 0;
    for (int64_t i = 0; i < a->length; i++) {
        const struct row *const r = &rows[given[row[i]]];
        for (unsigned c = 0u; c < 3u; c++) {
            if (of[c] == NULL)
                continue;
            if (bit_of(of[c], i) != (r->v[c] != NONE))
                return 0;
            none[c] += r->v[c] == NONE;
            if (r->v[c] == NONE)
                continue;
            if (c == SPEED && ((const double *)of[c]->buffers[1])[i] != from_text(r->v[c], 1u))
                return 0;
            if (c == REACH && ((const int64_t *)of[c]->buffers[1])[i] != r->v[c])
                return 0;
            if (c == TYPE) {
                const int32_t at = ((const int32_t *)of[c]->buffers[1])[i];
                const struct ArrowArray *const d = of[c]->dictionary;
                size_t size;
                const char *const name = column_text(&columns.c[TYPE], (uint32_t)r->v[c] + 1u, &size);
                const int32_t *const from = d->buffers[1];
                if (at < 0 || at >= d->length || (size_t)(from[at + 1] - from[at]) != size || memcmp((const char *)d->buffers[2] + from[at], name, size) != 0)
                    return 0;
            }
        }
    }
    for (unsigned c = 0u; c < 3u; c++) {
        if (of[c] != NULL && (of[c]->null_count != none[c] || of[c]->length != a->length || of[c]->n_buffers != 2 || (uintptr_t)of[c]->buffers[1] % 64u != 0u ||
                              (of[c]->dictionary != NULL) != (c == TYPE)))
            return 0;
    }
    *rows_seen += (uint64_t)a->length;
    return 1;
}

/* The same rows as a stream; the last batch and its columns are released when all else is closed. */
static int same_stream(const char *path, const gpstiles_where *where, uint64_t want)
{
    static const char *const formats[3] = {"g", "i", "l"};
    const uint32_t which = (uint32_t)below(8u);
    gpstiles_dataset *ds;
    gpstiles_scan *scan;
    struct ArrowArrayStream s;
    struct ArrowSchema schema;
    struct ArrowArray kept = {.release = NULL}, next;
    uint64_t n = 0u;
    if (gpstiles_open(path, NULL, &ds, NULL) != GPSTILES_OK || gpstiles_scan_open(ds, where, &scan, NULL, NULL) != GPSTILES_OK ||
        gpstiles_scan_to_arrow(scan, GPSTILES_COLUMN_ROW | which * GPSTILES_COLUMN_VALUES, 1u + (uint32_t)below(3000u), &s, NULL) != GPSTILES_OK ||
        s.get_schema(&s, &schema) != 0)
        return 0;
    gpstiles_close(ds);
    int ok = 1;
    while (ok && s.get_next(&s, &next) == 0 && next.release != NULL) {
        ok = arrow_is_right(&next, which, &n);
        if (kept.release != NULL)
            kept.release(&kept);
        kept = next;
    }
    ok = ok && next.release == NULL && s.get_last_error(&s) == NULL;
    s.release(&s);
    int64_t k = 1;
    for (unsigned c = 0u; ok && c < 3u; c++) {
        if ((which >> c & 1u) == 0u)
            continue;
        const struct ArrowSchema *const a = schema.children[k++];
        ok = strcmp(a->name, columns.c[c].name) == 0 && strcmp(a->format, formats[c]) == 0 && a->flags == ARROW_FLAG_NULLABLE && (a->dictionary != NULL) == (c == TYPE) &&
             (c != TYPE || strcmp(a->dictionary->format, "u") == 0);
    }
    ok = ok && k == schema.n_children;
    schema.release(&schema);
    if (kept.release != NULL && (which & 2u) != 0u) { /* the names are taken out of the batch, and used when that is gone */
        struct ArrowArray types = *kept.children[1 + (int)(which & 1u)];
        kept.children[1 + (int)(which & 1u)]->release = NULL;
        kept.release(&kept);
        ok = ok && types.dictionary->length == columns.c[TYPE].names && ((const int32_t *)types.dictionary->buffers[1])[0] == 0;
        types.release(&types);
    } else if (kept.release != NULL) {
        kept.release(&kept);
    }
    return ok && n == want;
}

static void ask_the_library(const char *path, uint32_t step, int64_t origin, int rounds)
{
    static struct groups want;
    static gpstiles_sums sums[65536];
    static uint64_t counts[65536];
    static int64_t added[65536];
    static char text[CONDITIONS];
    double corners[2u * AREA_POLY_MAX_VERTS];
    gpstiles_dataset *ds;
    gpstiles_error e;
    gpstiles_info info = {.struct_size = sizeof info};
    int64_t first = INT64_MAX, last = INT64_MIN;
    int some = 0, asked = 0;
    CHECK(gpstiles_open(path, NULL, &ds, NULL) == GPSTILES_OK && gpstiles_get_info(ds, &info, NULL) == GPSTILES_OK && info.columns == 3u && info.points == ROWS);
    for (uint32_t c = 0u; c < 3u; c++) {
        gpstiles_column got = {.struct_size = sizeof got};
        const struct column *const its = &columns.c[c];
        CHECK(gpstiles_get_column(ds, c, &got, NULL) == GPSTILES_OK && strcmp(got.name, its->name) == 0 && got.decimals == its->decimals);
        CHECK(got.kind == (c == TYPE ? GPSTILES_NAMES : GPSTILES_NUMBERS) && got.names == (c == TYPE ? its->names : 0u));
        CHECK(got.lowest == (c == TYPE ? 0 : its->lowest) && got.highest == (c == TYPE ? 0 : its->lowest + (int64_t)its->most - 1));
        for (uint32_t k = 1u; k <= got.names; k++) {
            const char *name = NULL;
            uint32_t size = 0u;
            size_t its_size;
            const char *const its_name = column_text(its, k, &its_size);
            CHECK(gpstiles_get_name(ds, c, k, &name, &size, NULL) == GPSTILES_OK && size == its_size && memcmp(name, its_name, size) == 0);
        }
    }
    for (size_t i = 0u; i < ROWS; i++) {
        first = rows[i].when < first ? rows[i].when : first;
        last = rows[i].when > last ? rows[i].when : last;
    }
    for (int round = 0; round < rounds; round++) {
        struct measure q = {.has_time = below(4u) != 0u};
        struct area_box box;
        struct area_polygon poly;
        struct want_column cond[3] = {{0}};
        gpstiles_where w;
        const int column = (int)below(4u) - 1; /* or none */
        uint64_t n = 77u;
        const int everywhere = below(6u) == 0u;
        some_place(&q, &box, &poly);
        if (everywhere) {
            box = (struct area_box){.x1 = UINT32_MAX, .y1 = UINT32_MAX};
            q.box = &box;
            q.poly = NULL;
        }
        q.where = below(4u) != 0u && make_conditions(cond, text) != 0 ? text : NULL;
        if (q.has_time) {
            q.t0 = START - 200 + (int64_t)below(7500u);
            q.t1 = q.t0 + (int64_t)below(below(2u) != 0u ? 7500u : 200u) - (below(12u) == 0u ? 300 : 0); /* now and then it ends before it begins */
        }
        if (!to_library(&q, &w, corners))
            continue;
        if (everywhere)
            w.use &= ~(uint32_t)GPSTILES_WHERE_BBOX;
        asked++;
        if (q.box == NULL && q.poly == NULL) {
            from_rows(&q, cond, -1, first, 65536u, &want);
            CHECK(gpstiles_tile_counts(ds, q.zoom, q.x, q.y, &w, counts, &n, &e) == GPSTILES_OK && memcmp(counts, want.points, sizeof counts) == 0);
            for (uint32_t i = 0u; i < 65536u; i++)
                n -= counts[i];
            CHECK(n == 0u);
            if (column < 0)
                continue;
            from_rows(&q, cond, column, first, 65536u, &want);
            CHECK(gpstiles_tile_sums(ds, q.zoom, q.x, q.y, &w, columns.c[column].name, counts, added, &n, &e) == GPSTILES_OK && memcmp(counts, want.with, sizeof counts) == 0);
            for (uint32_t i = 0u; i < 65536u; i++) {
                CHECK(added[i] == (columns.c[column].category ? 0 : (columns.c[column].lowest - 1) * (int64_t)counts[i]) + (int64_t)want.sum[i]);
                n -= counts[i];
            }
            CHECK(n == 0u);
            continue;
        }
        gpstiles_measure m = {.struct_size = sizeof m, .capacity = 65536u, .sums = sums, .of = column < 0 ? NULL : columns.c[column].name};
        const unsigned group = (unsigned)below(3u);
        if (group == 1u)
            m.by = q.by = "type";
        else if (group == 2u)
            m.every = q.every = below(2u) != 0u ? step * (1u + below(4u)) : 1u + below(3000u);
        const int64_t begin = q.has_time ? q.t0 : q.every != 0u ? first - first % (int64_t)q.every : first, end = q.has_time && q.t1 < last ? q.t1 : last;
        const uint32_t groups = q.by != NULL ? columns.c[TYPE].names + 1u : q.every != 0u ? (end < begin ? 1u : (uint32_t)((uint64_t)(end - begin) / q.every) + 1u) : 1u;
        from_rows(&q, cond, column, begin, groups, &want);
        const int rc = gpstiles_measure_points(ds, &w, &m, &e);
        if (rc != GPSTILES_OK || m.groups != groups)
            fprintf(stderr, "round %d: %d %s, %u groups, want %u; where %s\n", round, rc, rc != 0 ? e.message : "", (unsigned)m.groups, (unsigned)groups, q.where != NULL ? text : "-");
        CHECK(rc == GPSTILES_OK && m.groups == groups && (q.every == 0u || m.begin == begin));
        uint64_t all = 0u;
        for (uint32_t i = 0u; i < groups; i++) {
            CHECK(is_sum(&sums[i], &want, i, column));
            all += want.points[i];
        }
        CHECK(gpstiles_count(ds, &w, &n, &e) == GPSTILES_OK && n == all);
        CHECK(same_rows(ds, &w, &q, cond) && same_stream(path, &w, all));
        some += all != 0u;
    }
    CHECK(some > rounds / 5 && asked > rounds * 4 / 5 && origin <= first);
    gpstiles_close(ds);
}

static void asked_through_the_library(void)
{
    static const struct {
        uint32_t types, step;
        int by_time, seconds;
    } files[] = {{NAMES, 60u, 0, 1}, {5u, 600u, 1, 0}};
    char path[] = "/tmp/gpstiles_ut_values_XXXXXX";
    const int fd = mkstemp(path);
    CHECK(fd >= 0 && close(fd) == 0);
    for (size_t k = 0u; k < sizeof files / sizeof *files; k++) {
        make_columns(files[k].types);
        make_rows(files[k].types, files[k].step, files[k].seconds);
        FILE *const f = fopen(path, "w+b");
        CHECK(f != NULL && write_rows(f, files[k].step, files[k].by_time, files[k].seconds, 0u) == BUILD_OK && fclose(f) == 0);
        int64_t origin = INT64_MAX;
        for (uint32_t i = 0u; i < ROWS; i++) {
            origin = rows[i].when < origin ? rows[i].when : origin;
            given[i] = i;
        }
        ask_the_library(path, files[k].step, origin, 100);
    }
    unlink(path);
    static const struct way ways[] = {{NAMES, 60u, 1, 0, 4u, 100000u, 2}, {33u, 600u, 0, 1, 3u, 100000u, 2}};
    for (size_t k = 0u; k < sizeof ways / sizeof *ways; k++) {
        const struct way *const w = &ways[k];
        const struct manifest_merge_opts opts = {.mem_bytes = 0u};
        char dir[] = "/tmp/gpstiles_ut_values_XXXXXX", parts_dir[] = "/tmp/gpstiles_ut_values_XXXXXX", files_of[PARTS + 3][64], man[64], err[256];
        struct manifest_commit_info info;
        CHECK(make_segments(w, dir, parts_dir, files_of, man) == 0);
        CHECK(k == 1u || manifest_cmd_rollup(man, &opts, &info, err, sizeof err) == 0);
        uint32_t n = 0u;
        for (size_t p = 0u; p < w->parts; p++) {
            for (uint32_t i = 0u; i < ROWS; i++) {
                if (part_of(w, i) == p)
                    given[n++] = i;
            }
        }
        ask_the_library(man, w->step, ANCHOR, 100);
        rm_tree_shallow(dir);
        rm_tree_shallow(parts_dir);
    }
}

/* A file with one column: point i has the place code[i], or i, and the number values[i]. when: its time, to the second, and if the column is a category the file has its points name by name, too;
 * NULL: they are all at 0. by_time: it has them in the order of time, too. */
static int one_column(const char *path, struct columns *cs, const uint64_t *code, const uint64_t *values, const int64_t *when, int by_time, uint32_t n)
{
    const struct wm_tmp_factory tmp = {.open = temporary};
    FILE *const f = fopen(path, "w+b");
    struct wm_params p;
    struct mapstats_count s;
    struct build_header h = {0};
    struct gpt2_writer *w = NULL;
    int64_t first = 0, last = 0;
    for (uint32_t i = 0u; when != NULL && i < n; i++) {
        first = i == 0u || when[i] < first ? when[i] : first;
        last = i == 0u || when[i] > last ? when[i] : last;
    }
    if (f == NULL || wm_choose_params(first, last, when != NULL ? 3600u : 1u, &p, NULL) != 0 || mapstats_count_start(&s) != 0)
        return -1;
    columns_lay_out(cs);
    enum build_status st = gpt2_writer_start_timed(f, n, 0u, &p, &tmp, 0u, &w);
    if (st == BUILD_OK && by_time)
        st = gpt2_writer_set_time_order(w);
    if (st == BUILD_OK && when != NULL)
        st = gpt2_writer_set_seconds(w);
    if (st == BUILD_OK)
        st = gpt2_writer_set_values(w, cs);
    if (st == BUILD_OK && when != NULL && cs->c[0].category)
        st = gpt2_writer_set_tracks(w, 0u, 1u << 16);
    for (uint32_t i = 0u; st == BUILD_OK && i < n; i++) {
        const uint64_t place = code != NULL ? code[i] : i;
        mapstats_count_point(&s, &h, place);
        st = gpt2_writer_push_values(w, place, when != NULL ? when[i] : 0, values[i]);
    }
    mapstats_count_end(&s, &h);
    if (st == BUILD_OK)
        st = gpt2_writer_finish(w, &h);
    gpt2_writer_free(w);
    return fclose(f) == 0 && st == BUILD_OK ? 0 : -1;
}

enum { MANY_POINTS = 2000000 };
static uint64_t many_codes[MANY_POINTS], many_values[MANY_POINTS]; /* for the files of the next four tests */
static int64_t many_times[MANY_POINTS];

/* A place in two pieces: a large one, whose points are all from the first 250 hours, and a small one with points from the last 250. What a question about these hours takes depends on them, and not
 * on the points that lie between the two, which are all late, nor on the clock, for which each of both windows is a quarter of the time. So it costs the same in a file without the others, and
 * whether the file has the order of time or not; and about the early hours it costs twice as much as about the late ones. */
static void a_place_has_its_own_share_of_a_window(void)
{
    enum { LARGE = 70000, SMALL = 10000, ELSEWHERE = 400000, HOURS = 1000, PART = 250 };
    uint64_t *const code = many_codes, *const values = many_values;
    int64_t *const when = many_times;
    struct columns cs = {.n = 1u, .c = {{.name = "v", .lowest = 0, .most = 100u}}};
    const struct area_box here = {.x1 = (1u << 16) - 1u, .y1 = (1u << 17) - 1u}; /* the codes below 2^32, and those from 2^33 on, as many */
    uint64_t work[4][2];
    for (unsigned file = 0u; file < 4u; file++) {
        const uint32_t between = file < 2u ? 0u : ELSEWHERE, n = LARGE + between + SMALL;
        char path[] = "/tmp/gpstiles_ut_values_XXXXXX", why[256] = "";
        const int fd = mkstemp(path);
        struct tilefile tf;
        for (uint32_t i = 0u; i < n; i++) {
            code[i] = i < LARGE ? (uint64_t)i << 15 : i < LARGE + between ? UINT64_C(1) << 32 | (uint64_t)(i - LARGE) << 13 : UINT64_C(1) << 33 | (uint64_t)(i - LARGE - between) << 15;
            when[i] = (i < LARGE ? 0 : (HOURS - PART) * 3600) + (int64_t)below(PART * 3600u);
            values[i] = 1u + below(100u);
        }
        when[0] = 0; /* so that all files have the same steps */
        when[n - 1u] = HOURS * 3600 - 1;
        CHECK(fd >= 0 && close(fd) == 0 && one_column(path, &cs, code, values, when, file % 2u != 0u, n) == 0 && tilefile_open(path, &tf) == TILEFILE_OK);
        for (unsigned late = 0u; late < 2u; late++) {
            const int64_t from = late ? (HOURS - PART) * 3600 : 0;
            const struct measure q = {.box = &here, .of = "v", .every = 3600u, .has_time = 1, .t0 = from, .t1 = from + PART * 3600 - 1};
            struct measured got = {0};
            uint64_t sum = 0u;
            gpt2_set_way_for_test(1);
            CHECK(measure(&tf, NULL, &q, &got, why, sizeof why) == AREA_OK);
            gpt2_set_way_for_test(0);
            for (uint32_t g = 0u; g < got.groups; g++)
                sum += got.sums.points[g];
            CHECK(got.groups == PART && sum == (late ? SMALL : LARGE));
            work[file][late] = got.work;
            measured_free(&got);
        }
        tilefile_close(&tf);
        (void)unlink(path);
    }
    for (unsigned file = 0u; file < 4u; file++) {
        CHECK(work[file][0] * 10u > work[file][1] * 17u);
        for (unsigned other = 0u; other < 4u; other++) /* (what the few late points take is worth fewer looks) */
            CHECK(work[file][0] * 6u < work[other][0] * 7u && work[file][1] * 2u < work[other][1] * 3u);
    }
}

/* One point has a wrong date, years before all others, and the file has no order of time: so it isn't known how many points are in the last four weeks. By the clock that would be one in 90. But it's
 * all of them, and for so many to read the times one by one takes longer than to go along each name's track. */
static void a_window_is_counted_without_the_order_of_time(void)
{
    enum { POINTS = 200000, HOURS = 28 * 24, YEARS = 7 * 365 * 24 };
    uint64_t *const code = many_codes, *const values = many_values;
    int64_t *const when = many_times;
    static unsigned char letter[NAMES][2];
    static const unsigned char *letters[NAMES];
    struct columns cs = {.n = 1u, .c = {{.name = "v", .category = 1, .lowest = 1, .most = NAMES, .names = NAMES, .name_at = letters}}};
    const struct area_box half = {.x1 = UINT32_MAX / 2u, .y1 = UINT32_MAX};
    const struct measure q = {.box = &half, .of = "v", .every = 3600u, .has_time = 1, .t0 = YEARS * INT64_C(3600), .t1 = (YEARS + HOURS) * INT64_C(3600) - 1};
    char path[] = "/tmp/gpstiles_ut_values_XXXXXX", why[256] = "";
    const int fd = mkstemp(path);
    struct tilefile tf;
    struct tilefile_explain told;
    double takes[4] = {0.0, 0.0, INFINITY, 0.0};
    for (unsigned i = 0u; i < NAMES; i++) {
        letter[i][0] = 1u;
        letter[i][1] = (unsigned char)(' ' + 1 + i);
        letters[i] = letter[i];
    }
    for (uint32_t i = 0u; i < POINTS; i++) {
        code[i] = i * (UINT64_MAX / POINTS);
        when[i] = i == 0u ? 0 : q.t0 + (int64_t)below(HOURS * 3600u);
        values[i] = 1u + below(NAMES);
    }
    CHECK(fd >= 0 && close(fd) == 0 && one_column(path, &cs, code, values, when, 0, POINTS) == 0 && tilefile_open(path, &tf) == TILEFILE_OK);
    tilefile_set_cache(&tf, NULL);
    for (int way = 0; way < 4; way += way == 1 ? 2 : 1) {
        struct measured got = {0};
        gpt2_set_way_for_test(way);
        tilefile_explain_reset();
        CHECK(measure(&tf, NULL, &q, &got, why, sizeof why) == AREA_OK);
        tilefile_explain_get(&told);
        gpt2_set_way_for_test(0);
        CHECK(got.groups == HOURS && told.by_track == (way != 1 ? 1u : 0u));
        takes[way] = (double)got.work;
        measured_free(&got);
    }
    CHECK(good_choice(takes, 1.3, 1e5) && takes[3] * 1.5 < takes[1]);
    tilefile_close(&tf);
    (void)unlink(path);
}

/* The same wrong date, and a question that can be answered in only one way: the times of all points that fit are read from the time index. What that costs must not be guessed from the length of the
 * window, or a question that takes much longer than is allowed would be answered. Without that date it's the same question, and it takes less: the index has 10 levels then, and not 16. */
static void a_condition_costs_the_times_that_are_read(void)
{
    enum { POINTS = 200000, HOURS = 28 * 24, YEARS = 7 * 365 * 24, LOOK = 64 * 4096 };
    struct columns cs = {.n = 1u, .c = {{.name = "n", .lowest = 1, .most = 200u}}};
    const struct area_box west = {.x1 = UINT32_MAX / 2u, .y1 = UINT32_MAX};
    const int64_t lately = YEARS * INT64_C(3600);
    const struct measure q = {.box = &route_world, .where = "n:2..", .has_time = 1, .t0 = lately + HOURS / 2 * INT64_C(3600), .t1 = lately + HOURS * INT64_C(3600) - 1}; /* half of the points */
    uint64_t work[2];
    for (uint32_t i = 0u; i < POINTS; i++) {
        many_codes[i] = i * (UINT64_MAX / POINTS);
        many_times[i] = lately + (int64_t)below(HOURS * 3600u);
        many_values[i] = 1u + below(100u);
    }
    many_values[0] = 1u; /* it doesn't count, whenever it was */
    for (int wrong = 0; wrong < 2; wrong++) {
        char path[] = "/tmp/gpstiles_ut_values_XXXXXX", why[256] = "";
        const int fd = mkstemp(path);
        struct tilefile tf;
        struct measured got = {0};
        uint64_t fit = 0u;
        many_times[0] = wrong ? 0 : lately;
        for (uint32_t i = 0u; i < POINTS; i++)
            fit += many_values[i] >= 2u && many_times[i] >= q.t0;
        CHECK(fd >= 0 && close(fd) == 0 && one_column(path, &cs, many_codes, many_values, many_times, 0, POINTS) == 0 && tilefile_open(path, &tf) == TILEFILE_OK);
        tilefile_set_cache(&tf, NULL);
        CHECK(measure(&tf, NULL, &q, &got, why, sizeof why) == AREA_OK && got.sums.points[0] == fit);
        work[wrong] = got.work;
        measured_free(&got);
        for (uint64_t pieces = 1u; pieces < 3u; pieces++) { /* If no point fits, no times are read. Then a window costs no more than the looks at how many points it has: one in each piece. */
            uint64_t none[2];
            for (int window = 0; window < 2; window++) {
                const struct measure no = {.box = pieces == 1u ? &route_world : &west, .where = "n:101..", .has_time = window, .t0 = q.t0, .t1 = q.t1};
                CHECK(measure(&tf, NULL, &no, &got, why, sizeof why) == AREA_OK && got.sums.points[0] == 0u);
                none[window] = got.work;
                measured_free(&got);
            }
            CHECK(none[1] - none[0] == pieces * LOOK);
        }
        tilefile_close(&tf);
        (void)unlink(path);
    }
    CHECK(work[1] * 4u > work[0] * 5u && work[1] < work[0] * 2u);
}

/* By time a place's edge cuts some groups of 64 points in each step, but not as many as in the whole file: a step has fewer points, which are farther from each other. And by place several pieces can
 * lie in one group: here about three. If either were forgotten, this box would seem to take about four times as long by time as it does, and would be asked by place, which takes up to 3.4 times as
 * long. The longer the window, the closer are both ways, and the more exactly the groups have to be counted. */
static void a_step_has_fewer_pieces_than_the_file(void)
{
    enum { POINTS = MANY_POINTS, STEPS = 60 };
    static const struct { int hours; double slower; } asks[] = {{12, 2.0}, {20, 1.5}, {30, 1.2}}; /* and by place takes so many times as long at least */
    uint64_t *const code = many_codes, *const values = many_values;
    int64_t *const when = many_times;
    struct columns cs = {.n = 1u, .c = {{.name = "v", .lowest = 1, .most = 100u}}};
    const struct area_box box = {.x0 = UINT32_C(1000000000), .y0 = UINT32_C(1000000000), .x1 = UINT32_C(2000000000), .y1 = UINT32_C(2000000000)}; /* one in 18 */
    char path[] = "/tmp/gpstiles_ut_values_XXXXXX", why[256] = "", odd[300] = "v:1"; /* each group of 64 is compared 50 times: they make the difference */
    const int fd = mkstemp(path);
    struct tilefile tf;
    struct tilefile_explain told;
    uint64_t want[3] = {0u};
    for (unsigned v = 3u; v < 100u; v += 2u)
        (void)snprintf(odd + strlen(odd), sizeof odd - strlen(odd), ",%u", v);
    for (uint32_t i = 0u; i < POINTS; i++) {
        uint32_t x, y;
        code[i] = i * (UINT64_MAX / POINTS) + below(UINT64_MAX / POINTS);
        when[i] = i == 0u ? 0 : i == 1u ? STEPS * 3600 - 1 : (int64_t)below(STEPS * 3600u);
        values[i] = 1u + below(100u);
        geo_split(code[i], &x, &y);
        for (size_t k = 0u; k < 3u; k++)
            want[k] += when[i] < asks[k].hours * INT64_C(3600) && values[i] % 2u == 1u && x >= box.x0 && x <= box.x1 && y >= box.y0 && y <= box.y1;
    }
    CHECK(fd >= 0 && close(fd) == 0 && one_column(path, &cs, code, values, when, 1, POINTS) == 0 && tilefile_open(path, &tf) == TILEFILE_OK);
    tilefile_set_cache(&tf, NULL);
    for (size_t k = 0u; k < 3u; k++) {
        const struct measure q = {.box = &box, .where = odd, .has_time = 1, .t0 = 0, .t1 = asks[k].hours * INT64_C(3600) - 1};
        double takes[4] = {0.0, 0.0, 0.0, INFINITY};
        for (int way = 0; way < 3; way++) {
            struct measured got = {0};
            gpt2_set_way_for_test(way);
            tilefile_explain_reset();
            CHECK(measure(&tf, NULL, &q, &got, why, sizeof why) == AREA_OK);
            tilefile_explain_get(&told);
            gpt2_set_way_for_test(0);
            CHECK(got.groups == 1u && got.sums.points[0] == want[k] && told.by_time == (way != 1 ? 1u : 0u));
            takes[way] = (double)got.work;
            measured_free(&got);
        }
        CHECK(good_choice(takes, 1.3, 1e5) && takes[2] * asks[k].slower < takes[1]);
    }
    tilefile_close(&tf);
    (void)unlink(path);
}

/* A night in which all stand in the same hour, and four hours with a few of them each. What a window takes is judged from 16 of its steps. If they were chosen only by their blocks of points, all 16
 * would be that one hour, and the four others, which take as long each, would seem to cost nothing. */
static void few_points_have_their_price_beside_many(void)
{
    enum { BLOCK = 4096, MANY = 72 * BLOCK, FEW = 4, HOURS = 18, POINTS = MANY + FEW * BLOCK };
    uint64_t *const code = many_codes, *const values = many_values;
    int64_t *const when = many_times;
    struct columns cs = {.n = 1u, .c = {{.name = "v", .lowest = 1, .most = 1u}}};
    const uint32_t x = UINT32_C(3000000000), y = UINT32_C(2000000000); /* a street, in the middle of each hour's points */
    const struct gpt2_box box = {geo_code(x, 0u), geo_code(x + 900u, 0u), geo_code(0u, y), geo_code(0u, y + 900u)};
    const struct gpt2_where where = {.box = &box};
    char path[] = "/tmp/gpstiles_ut_values_XXXXXX";
    const int fd = mkstemp(path);
    struct tilefile tf;
    struct wm_time_filter in = {.active = 1, .lo = 0u, .hi = HOURS - 1u, .share = 1.0};
    uint64_t points, find, sum = 0u;
    for (uint32_t i = 0u; i < POINTS; i++) {
        code[i] = i * (UINT64_MAX / POINTS);
        const uint32_t few = i % (POINTS / BLOCK), hour = few < FEW ? HOURS - 1u - few : 0u;
        when[i] = i == 0u ? 0 : (int64_t)(hour * 3600u + (i < POINTS / 2u ? 0u : below(3600u)));
        values[i] = 1u;
    }
    CHECK(fd >= 0 && close(fd) == 0 && one_column(path, &cs, code, values, when, 1, POINTS) == 0 && tilefile_open(path, &tf) == TILEFILE_OK);
    const uint64_t all = gpt2_time_order_cost(tf.v2, &in, &where, &points, &find);
    for (uint32_t k = 0u; k < HOURS; k++) {
        in.lo = in.hi = k;
        const uint64_t its = gpt2_time_order_cost(tf.v2, &in, &where, &points, &find);
        CHECK(k > 0u && k < HOURS - FEW ? its < 100u : its > 1000u);
        sum += its;
    }
    if (all > sum * 5u / 4u || all < sum / 5u * 4u)
        fprintf(stderr, "%" PRIu64 " ns for all, %" PRIu64 " one by one\n", all, sum);
    CHECK(all <= sum * 5u / 4u && all >= sum / 5u * 4u);
    tilefile_close(&tf);
    (void)unlink(path);
}

/* Points in pairs side by side, each pair a row further south, and a border that goes down between the two: so the points beside it lie in as many pieces of the file as there are pairs, more than
 * are looked for. Without a window of time and without a condition only the tracks are left then, and there is nothing to choose. */
static void too_many_pieces_are_asked_ship_by_ship(void)
{
    enum { PAIRS = 17000, EAST = 0x4A000001, NORTH = 0x52000000 };
    static const unsigned char *some[] = {(const unsigned char *)"\1a", (const unsigned char *)"\1b"};
    static uint64_t code[2 * PAIRS], values[2 * PAIRS];
    static int64_t when[2 * PAIRS];
    const struct area_polygon beside = {.v = {{EAST - 500u, NORTH - 100u}, {EAST - 1u, NORTH - 100u}, {EAST - 1u, NORTH + PAIRS}, {EAST - 500u, NORTH + PAIRS}},
                                        .n = 4u,
                                        .bounds = {.x0 = EAST - 500u, .x1 = EAST - 1u, .y0 = NORTH - 100u, .y1 = NORTH + PAIRS}};
    struct columns cs = {.n = 1u, .c = {{.name = "v", .category = 1, .lowest = 1, .most = 2u, .names = 2u, .name_at = some}}};
    const struct measure asks[] = {{.poly = &beside}, {.poly = &beside, .by = "v"}, {.poly = &beside, .of = "v"}};
    char path[] = "/tmp/gpstiles_ut_values_XXXXXX", why[256] = "";
    const int fd = mkstemp(path);
    struct tilefile tf;
    CHECK(fd >= 0 && close(fd) == 0);
    for (uint32_t i = 0u; i < 2u * PAIRS; i++) {
        code[i] = geo_code(EAST - 1u + i % 2u, NORTH + i / 2u);
        when[i] = i;
        values[i] = 1u + i / 2u % 2u;
    }
    CHECK(one_column(path, &cs, code, values, when, 0, 2u * PAIRS) == 0 && tilefile_open(path, &tf) == TILEFILE_OK);
    for (size_t i = 0u; i < sizeof asks / sizeof *asks; i++) {
        struct measured got = {0};
        struct tilefile_explain told;
        gpt2_set_way_for_test(1); /* by place it can't be done */
        CHECK(measure(&tf, NULL, &asks[i], &got, why, sizeof why) == AREA_LIMIT);
        gpt2_set_way_for_test(0);
        tilefile_explain_reset();
        CHECK(measure(&tf, NULL, &asks[i], &got, why, sizeof why) == AREA_OK);
        tilefile_explain_get(&told);
        CHECK(told.by_track == 1u && got.groups == (i == 1u ? 3u : 1u));
        CHECK(i == 1u ? got.sums.points[1] == PAIRS / 2u && got.sums.points[2] == PAIRS / 2u : got.sums.points[0] == PAIRS);
        CHECK(i != 2u || got.sums.sum[0] == 2u);
        measured_free(&got);
    }
    tilefile_close(&tf);
    (void)unlink(path);
}

/* If there are several ways, a few of the place's blocks, or of the tracks', tell how many points count: every fourth one, 64 at most (or 256), and for no more than a tenth of the time
 * that the answer takes at most. Here the pages can't rule out a block: each one has small numbers and large ones, and in tracks points from everywhere. So each block that is looked at
 * costs what it takes to get it, and 4,096 numbers for each range: what is asked for in both ways tells how many they are. And for names up to 8 times 64 points are read, by place and by
 * time. */
static void only_a_few_blocks_are_looked_at_first(void)
{
    enum { POINTS = 2200000, STEPS = 64, NUMBERS = 60000, RANGES = 150, BLOCK = 4096, GET = 8192, COUNT = 64 * BLOCK, HARBOUR = 227, HERS = 12000, CORNERS = 64 };
    static const unsigned char *some[] = {(const unsigned char *)"\1a", (const unsigned char *)"\1b", (const unsigned char *)"\1c"};
    const struct wm_tmp_factory tmp = {.open = temporary};
    const struct area_box west = {.x1 = UINT32_MAX / 2u, .y1 = UINT32_MAX}, corner = {.x1 = UINT32_MAX / 4u, .y1 = UINT32_MAX / 4u}, near_east = {.x0 = UINT32_C(1) << 31, .x1 = UINT32_MAX / 4u * 3u, .y1 = UINT32_MAX};
    const struct area_box strip = {.x0 = UINT32_C(40) << 25, .x1 = (UINT32_C(41) << 25) - 1u, .y1 = UINT32_MAX};
    char path[] = "/tmp/gpstiles_ut_values_XXXXXX", why[256], ranges[1000] = "n:";
    for (unsigned i = 0u; i < RANGES; i++)
        (void)snprintf(ranges + strlen(ranges), sizeof ranges - strlen(ranges), "%s%u", i != 0u ? "," : "", 30000u + 150u * i);
    const int64_t steps_48 = START + 48 * 3600 - 1;
    double round[2 * CORNERS];
    struct area_polygon harbour; /* around the tile 5/9/13 */
    const char *no = NULL;
    for (unsigned i = 0u; i < CORNERS; i++) {
        const double angle = (double)i * 6.283185307179586 / (double)CORNERS;
        round[2u * i] = -67.5 + 18.0 * cos(angle);
        round[2u * i + 1u] = 20.0 + 18.0 * sin(angle);
    }
    CHECK(area_make_poly(round, CORNERS, &harbour, &no) == 0);
    const struct {
        struct measure q;
        uint64_t least, most; /* so many blocks are looked at first, */
        uint64_t each;        /* and each one costs so much; */
        unsigned names;       /* and so often 64 points for their names, each time in another block; */
        unsigned pieces;      /* and in so many pieces it's counted how many points are in the window: more than are counted if the way is known from the start */
        int tracks;
    } asks[] = {
        {{.where = "n:20000,20300", .has_time = 1, .t0 = START, .t1 = steps_48}, 64u, 64u, GET + 2 * BLOCK, 0u, 0u, 0}, /* the tile with the whole world */
        {{.box = &west, .where = "n:20000,20300", .has_time = 1, .t0 = START, .t1 = steps_48}, 64u, 64u, GET + 2 * BLOCK, 0u, 0u, 0},
        {{.box = &corner, .where = "n:20000,20300", .has_time = 1, .t0 = START, .t1 = steps_48}, POINTS / 16 / (4 * BLOCK) + 1, POINTS / 16 / (4 * BLOCK) + 1, GET + 2 * BLOCK, 0u, 0u, 0},
        {{.box = &route_world, .where = ranges, .has_time = 1, .t0 = START, .t1 = START + 3599}, 1u, 2u, GET + RANGES * BLOCK, 0u, 1u, 0}, /* by time it takes nine such blocks */
        {{.box = &route_world, .where = ranges, .of = "v", .every = 1u, .has_time = 1, .t0 = START, .t1 = START + 3599}, 1u, 3u, GET + RANGES * BLOCK, 16u, 1u, 0}, /* and here as long as sixteen: the pairs of a second and a name */
        {{.box = &west, .where = "n:20000,20300"}, 0u, 0u, 1u, 0u, 0u, 0}, /* this can be answered in only one way */
        {{.box = &near_east, .of = "n", .every = 3600u}, POINTS / (4 * BLOCK) + 1, POINTS / (4 * BLOCK) + 1, GET + BLOCK, 0u, 0u, 1},
        {{.box = &near_east, .by = "v"}, 1u, 40u, GET + BLOCK, 8u, 0u, 1},
    };
    for (int tracks = 0; tracks < 2; tracks++) {
        struct columns cs = {.n = 2u, .c = {{.name = "v", .category = 1, .lowest = 1, .most = 3u, .names = 3u, .name_at = some}, {.name = "n", .lowest = 1, .most = NUMBERS}}};
        const int fd = tracks ? open(path, O_RDWR | O_TRUNC) : mkstemp(path);
        FILE *const out = fd >= 0 ? fdopen(fd, "w+b") : NULL;
        struct wm_params p;
        struct mapstats_count s;
        struct build_header h = {0};
        struct gpt2_writer *w = NULL;
        struct tilefile tf;
        CHECK(out != NULL && columns_lay_out(&cs) != 0u && wm_choose_params(START, START + STEPS * 3600 - 1, tracks ? 60u : 3600u, &p, NULL) == 0 && mapstats_count_start(&s) == 0);
        CHECK(gpt2_writer_start_timed(out, POINTS, 0u, &p, &tmp, UINT64_C(1) << 30, &w) == BUILD_OK && (tracks || gpt2_writer_set_time_order(w) == BUILD_OK) &&
              (!tracks || gpt2_writer_set_seconds(w) == BUILD_OK) && gpt2_writer_set_values(w, &cs) == BUILD_OK && (!tracks || gpt2_writer_set_tracks(w, 0u, 1u << 26) == BUILD_OK));
        for (uint64_t i = 0u; i < POINTS; i++) {
            const int hers = tracks && i < HERS; /* the one that is always in the harbour; the others are in the north-east then */
            const uint64_t code = !tracks ? i * (UINT64_MAX / POINTS) : hers ? ((uint64_t)HARBOUR << 54) + i * ((UINT64_C(1) << 54) / HERS) : (UINT64_C(1) << 62) + i * ((UINT64_C(1) << 62) / POINTS);
            const uint64_t second = i >= STEPS ? below(3600u) : i == STEPS - 1u ? 3599u : 0u; /* so the first and the last one are in it */
            const uint64_t name = !tracks ? 1u + below(3u) : hers ? 2u : (i - HERS) % 264u == 0u ? 1u : 3u; /* hers are the points 8,288 to 20,287 in the order of names */
            mapstats_count_point(&s, &h, code);
            CHECK(gpt2_writer_push_values(w, code, START + (int64_t)(i % STEPS * 3600u + second), name << cs.c[0].shift | (1u + below(NUMBERS)) << cs.c[1].shift) == BUILD_OK);
        }
        mapstats_count_end(&s, &h);
        CHECK(gpt2_writer_finish(w, &h) == BUILD_OK);
        gpt2_writer_free(w);
        CHECK(fclose(out) == 0 && tilefile_open(path, &tf) == TILEFILE_OK);
        tilefile_set_cache(&tf, NULL);
        for (size_t i = 0u; i < sizeof asks / sizeof *asks; i++) {
            struct measured first, direct;
            struct tilefile_explain told;
            if (asks[i].tracks != tracks)
                continue;
            tilefile_explain_reset();
            CHECK(measure(&tf, NULL, &asks[i].q, &first, why, sizeof why) == AREA_OK);
            tilefile_explain_get(&told);
            gpt2_set_way_for_test(told.by_track != 0u ? 3 : told.by_time != 0u ? 2 : 1); /* in the same way, but nothing is left to choose */
            CHECK(measure(&tf, NULL, &asks[i].q, &direct, why, sizeof why) == AREA_OK);
            gpt2_set_way_for_test(0);
            const uint64_t more = first.work - direct.work - asks[i].names * (GET + UINT64_C(64)) - asks[i].pieces * (uint64_t)COUNT;
            if (more < asks[i].least * asks[i].each || more > asks[i].most * asks[i].each || more % asks[i].each != 0u)
                fprintf(stderr, "question %zu: %" PRIu64 " numbers more than %" PRIu64 " and the names, or %.3f blocks\n", i, more, direct.work, (double)more / (double)asks[i].each);
            CHECK(more >= asks[i].least * asks[i].each && more <= asks[i].most * asks[i].each && more % asks[i].each == 0u);
            CHECK(first.groups == direct.groups && memcmp(first.sums.points, direct.sums.points, first.groups * sizeof *first.sums.points) == 0);
            measured_free(&first);
            measured_free(&direct);
        }
        if (!tracks) {
            /* A strip, one 128th of the world: where it goes through a block, that has up to 4 pieces of some 134 points (of the two that are looked at one has 2 and the other 4), and each of
             * them needs 3 looks at 64 numbers. All are asked when that block is looked at. If it were only one, each point would seem to need three times the work. */
            struct measured got;
            struct tilefile_explain told;
            uint64_t takes[3] = {0u};
            for (int way = 0; way < 3; way++) {
                gpt2_set_way_for_test(way);
                tilefile_explain_reset();
                CHECK(measure(&tf, NULL, &(struct measure){.box = &strip, .where = "n:1..50000", .has_time = 1, .t0 = START, .t1 = steps_48}, &got, why, sizeof why) == AREA_OK);
                tilefile_explain_get(&told);
                gpt2_set_way_for_test(0);
                takes[way] = got.work;
                CHECK(got.sums.points[0] > 10000u && told.by_time == (way == 2 ? 1u : 0u));
                measured_free(&got);
            }
            CHECK(takes[1] * 2u < takes[2] && takes[0] - takes[1] > 2u * GET + 900u && takes[0] - takes[1] < 2u * GET + 1600u);
        } else {
            /* One of them lies in a harbour all the time. None of the 27 blocks of the tracks that are looked at has a point of it: the first ones are those with the points 40,740 and 122,221.
             * But it is known how many points are there, and that ship by ship each one would be compared with 64 sides: that takes more than twice as long as by place. */
            const struct measure q = {.poly = &harbour, .of = "n", .every = 3600u};
            struct measured by_place, by_track, chosen;
            struct tilefile_explain told;
            uint64_t in = 0u;
            tilefile_explain_reset();
            CHECK(measure(&tf, NULL, &q, &chosen, why, sizeof why) == AREA_OK);
            tilefile_explain_get(&told);
            gpt2_set_way_for_test(1);
            CHECK(measure(&tf, NULL, &q, &by_place, why, sizeof why) == AREA_OK);
            gpt2_set_way_for_test(3);
            CHECK(measure(&tf, NULL, &q, &by_track, why, sizeof why) == AREA_OK);
            gpt2_set_way_for_test(0);
            for (uint32_t g = 0u; g < chosen.groups; g++)
                in += chosen.sums.points[g];
            CHECK(in == HERS && chosen.groups == STEPS + 1u && by_place.groups == chosen.groups && by_track.groups == chosen.groups); /* the first hour begins before the first point */
            CHECK(memcmp(by_place.sums.sum, chosen.sums.sum, chosen.groups * sizeof *chosen.sums.sum) == 0 && memcmp(by_track.sums.sum, chosen.sums.sum, chosen.groups * sizeof *chosen.sums.sum) == 0);
            CHECK(by_track.work > by_place.work * 2u && told.by_track == 0u && chosen.work < by_place.work / 10u * 12u);
            measured_free(&by_place);
            measured_free(&by_track);
            measured_free(&chosen);
        }
        tilefile_close(&tf);
    }
    (void)unlink(path);
}

/* So many names of seven digits, 0000000 and on. */
static void number_names(uint32_t n, unsigned char (*bytes)[8], const unsigned char **at)
{
    for (uint32_t i = 0u; i < n; i++) { /* a length of 7, and as many digits */
        uint32_t left = i;
        for (unsigned k = 7u; k > 0u; k--, left /= 10u)
            bytes[i][k] = (unsigned char)('0' + left % 10u);
        bytes[i][0] = 7u;
        at[i] = bytes[i];
    }
}

/* Names whose first points several pages tell. Some of them have no points, now and then the last ones. */
static void tracks_of_many_names(void)
{
    enum { MOST = 5000, POINTS = 9000 };
    static const uint32_t counts[] = {508u, 509u, 510u, 511u, 1019u, 1020u, MOST};
    static unsigned char bytes[MOST][8];
    static const unsigned char *at[MOST];
    static uint64_t values[POINTS], points[MOST + 2u];
    static int64_t when[POINTS];
    char path[] = "/tmp/gpstiles_ut_values_XXXXXX", why[256];
    const int fd = mkstemp(path);
    CHECK(fd >= 0 && close(fd) == 0);
    number_names(MOST, bytes, at);
    for (size_t k = 0u; k < 2u * sizeof counts / sizeof *counts; k++) {
        const uint32_t n = counts[k / 2u], used = k % 2u == 0u ? n : n - 1u - (uint32_t)below(n / 2u);
        struct columns cs = {.n = 1u, .c = {{.name = "v", .category = 1, .lowest = 1, .most = 65535u, .names = n, .name_at = at}}};
        memset(points, 0, sizeof points);
        for (uint32_t i = 0u; i < POINTS; i++) {
            values[i] = i == 0u ? used : below(4u) == 0u ? 1u + below(3u) : below(used + 1u);
            when[i] = i == 0u ? 0 : (int64_t)below(400000u);
            points[values[i]]++;
        }
        struct tilefile tf;
        struct gpt2_cursor *c;
        uint64_t begin[TRACKS_BEGINS + 1u], before = 0u;
        const struct column *who = NULL;
        CHECK(one_column(path, &cs, NULL, values, when, 0, POINTS) == 0 && verified(path) && tilefile_open(path, &tf) == TILEFILE_OK);
        CHECK(gpt2_tracks(tf.v2, &who) != NULL && who->names == n && (c = gpt2_cursor_new(tf.v2)) != NULL);
        for (uint32_t i = 0u; i <= n; i++) {
            CHECK(i % TRACKS_BEGINS != 0u || gpt2_track_begins(c, i / TRACKS_BEGINS, begin) == 0);
            CHECK_EQ_U64(before, begin[i % TRACKS_BEGINS]);
            before += points[i];
            CHECK_EQ_U64(before, begin[i % TRACKS_BEGINS + 1u]);
        }
        for (uint32_t i = n + 1u; i % TRACKS_BEGINS != 0u; i++)
            CHECK_EQ_U64(POINTS, begin[i % TRACKS_BEGINS + 1u]);
        gpt2_cursor_free(c);
        for (int ask = 0; ask < 60; ask++) { /* one name, a few beside each other, or each of them */
            const uint32_t lo = (uint32_t)below(n), hi = lo + (uint32_t)below(ask % 3 == 0 ? 1u : n - lo < 60u ? n - lo : 60u);
            const int each = ask % 3 == 2;
            char where[600] = "v:";
            uint64_t want = 0u;
            for (uint32_t i = lo; i <= hi; i++) {
                print(where + strlen(where), 9u, i == lo ? "%07u" : ",%07u", (unsigned)i);
                want += points[i + 1u];
            }
            for (int way = 1; way < 4; way += 2) {
                struct measured got;
                gpt2_set_way_for_test(way);
                const int rc = measure(&tf, NULL, &(struct measure){.box = &route_world, .where = where, .by = each ? "v" : NULL}, &got, why, sizeof why);
                gpt2_set_way_for_test(0);
                CHECK(rc == AREA_OK && got.groups == (each ? n + 1u : 1u));
                uint64_t all = 0u;
                for (uint32_t i = 0u; i < got.groups; i++) {
                    all += got.sums.points[i];
                    CHECK(!each || got.sums.points[i] == (i > lo && i <= hi + 1u ? points[i] : 0u));
                }
                CHECK_EQ_U64(want, all);
                measured_free(&got);
            }
        }
        tilefile_close(&tf);
    }
    unlink(path);
}

/* To go name by name takes something for each name, also if it has no points: too much for a few points. And by place many different names among 64 points take longer than a few: with two points
 * for each name it is less work to go name by name. */
static void many_names_have_their_price(void)
{
    enum { MANY = 200000 };
    unsigned char (*const bytes)[8] = malloc(MANY * sizeof *bytes);
    const unsigned char **const at = malloc(MANY * sizeof *at);
    uint64_t *const values = malloc(2u * MANY * sizeof *values);
    int64_t *const when = malloc(2u * MANY * sizeof *when);
    char path[] = "/tmp/gpstiles_ut_values_XXXXXX", why[256];
    const int fd = mkstemp(path);
    CHECK(bytes != NULL && at != NULL && values != NULL && when != NULL && fd >= 0 && close(fd) == 0);
    number_names(MANY, bytes, at);
    for (uint32_t points = MANY / 10u; points <= 2u * MANY; points *= 20u) {
        struct columns cs = {.n = 1u, .c = {{.name = "v", .category = 1, .lowest = 1, .most = (1u << 20) - 1u, .names = MANY, .name_at = at}}};
        struct tilefile tf;
        struct tilefile_explain told;
        struct measured got;
        for (uint32_t i = 0u; i < points; i++) {
            values[i] = 1u + i * UINT64_C(7919) % MANY; /* neighbors never have the same name */
            when[i] = (int64_t)i;
        }
        CHECK(one_column(path, &cs, NULL, values, when, 0, points) == 0 && verified(path) && tilefile_open(path, &tf) == TILEFILE_OK);
        for (int any = 0; any < 2; any++) { /* "any" is one range of numbers, but as many names */
            tilefile_explain_reset();
            CHECK(measure(&tf, NULL, &(struct measure){.box = &route_world, .of = "v", .where = any ? "v:any" : NULL}, &got, why, sizeof why) == AREA_OK);
            tilefile_explain_get(&told);
            CHECK(told.by_track == (points > MANY ? 1u : 0u));
            CHECK(got.groups == 1u && got.sums.points[0] == points && got.sums.sum[0] == (points > MANY ? MANY : points));
            CHECK(told.by_track == 0u || got.work >= MANY * UINT64_C(12) * 8u); /* 12 ns for each name */
            measured_free(&got);
        }
        tilefile_close(&tf);
    }
    unlink(path);
    free(bytes);
    free(at);
    free(values);
    free(when);
}

static void store64(unsigned char *p, uint64_t v)
{
    store32(p, (uint32_t)v);
    store32(p + 4, (uint32_t)(v >> 32));
}

/* Three pages say where names begin. Each of them is right, and goes on where the one before it ends, as far as its last number tells. But names from the first page to the last would end
 * before they begin, and the page between them isn't needed for that question. It's a damaged file, and nobody reads points up to 2^64. */
static void names_that_end_before_they_begin(void)
{
    enum { MANY = 1500, FIRST = 509, LAST = 2 * TRACKS_BEGINS, POINTS = 5000 }; /* the last name of page 0, and the first one of page 2 */
    static unsigned char bytes[MANY][8];
    static const unsigned char *at[MANY];
    static uint64_t values[POINTS];
    static int64_t when[POINTS];
    static char where[9 * (LAST - FIRST + 1) + 2];
    char path[] = "/tmp/gpstiles_ut_values_XXXXXX", why[256];
    struct columns cs = {.n = 1u, .c = {{.name = "v", .category = 1, .lowest = 1, .most = 65535u, .names = MANY, .name_at = at}}};
    const struct column *who = NULL;
    unsigned char page[VALUES_PAGE];
    struct tilefile tf;
    const int fd = mkstemp(path);
    CHECK(fd >= 0);
    number_names(MANY, bytes, at);
    for (uint32_t i = 0u; i < POINTS; i++) {
        values[i] = i == 0u ? MANY : below(MANY + 1u);
        when[i] = i == 0u ? 0 : (int64_t)below(400000u);
    }
    CHECK(one_column(path, &cs, NULL, values, when, 0, POINTS) == 0 && tilefile_open(path, &tf) == TILEFILE_OK);
    const struct values *const tracks = gpt2_tracks(tf.v2, &who);
    CHECK(tracks != NULL && tracks->own == 3u);
    const uint64_t first = tracks->pages - tracks->own * VALUES_PAGE;
    const uint32_t crc = tracks->crc;
    tilefile_close(&tf);
    for (uint32_t k = 0u; k < 3u; k++) {
        CHECK(pread(fd, page, sizeof page, (off_t)(first + k * VALUES_PAGE)) == (ssize_t)sizeof page);
        if (k == 0u) { /* name 509 begins with point 4,000, and so does the next one */
            store64(page + 8u * FIRST, 4000u);
            store64(page + 8u * TRACKS_BEGINS, 4000u);
        } else if (k == 1u) {
            store64(page + 8u * TRACKS_BEGINS, 3u);
        } else { /* name 1,020 has the points 3 and 4 */
            store64(page, 3u);
            store64(page + 8u, 5u);
        }
        store32(page + VALUES_PAGE - 4u, wm_seconds_crc((uint32_t)crc32(0u, page, VALUES_PAGE - 4u), crc, k + 1u));
        CHECK(pwrite(fd, page, sizeof page, (off_t)(first + k * VALUES_PAGE)) == (ssize_t)sizeof page);
    }
    CHECK(close(fd) == 0 && tilefile_open(path, &tf) == TILEFILE_OK);
    for (uint32_t i = FIRST; i <= LAST; i++) /* name i is the one that is called i - 1 */
        print(where + strlen(where), 11u, i == FIRST ? "v:%07u" : ",%07u", (unsigned)(i - 1u));
    for (unsigned turn = 0u; turn < 6u; turn++) { /* all of them, one by one, or a list of their points; in the fastest way, or ship by ship */
        const struct measure q = {.box = &route_world, .where = where, .by = turn / 2u == 1u ? "v" : NULL};
        const struct measure_list list = {.tracks = 1, .limit = UINT64_MAX};
        struct measured got;
        uint64_t rows_in_it = 0u;
        gpt2_set_way_for_test(turn % 2u == 0u ? 0 : 3);
        tilefile_clear_error();
        const int rc = turn / 2u < 2u ? measure(&tf, NULL, &q, &got, why, sizeof why) : measure_rows(&tf, NULL, &q, &list, &rows_in_it, why, sizeof why);
        gpt2_set_way_for_test(0);
        if (rc != AREA_DATA_ERROR || strstr(tilefile_last_error(), "the tracks' names can't begin so") == NULL)
            fprintf(stderr, "turn %u: %d %s\n", turn, rc, tilefile_last_error());
        CHECK(rc == AREA_DATA_ERROR && strstr(tilefile_last_error(), "the tracks' names can't begin so") != NULL);
    }
    tilefile_close(&tf);
    (void)unlink(path);
}

struct seen {
    int64_t at[16];
    size_t n;
};

static int see(const struct area_row *row, void *ctx)
{
    struct seen *const s = ctx;
    s->at[s->n] = row->time;
    return ++s->n == sizeof s->at / sizeof *s->at;
}

/* Of each name the first point in each span: these begin at multiples of their length since 1970, also before it, or with the question's window. In a span of one second, too, only one of two. */
static void first_points_of_spans(void)
{
    static const int64_t when[] = {-121, -120, -61, -60, -17, -1, 0, 59, 59, 60, 119, 120, -60, 120}; /* the last two have another name */
    static const struct {
        int has_time;
        int64_t t0;
        uint64_t every;
        size_t n;
        int64_t want[13];
    } asks[] = {{0, 0, 60u, 8u, {-121, -120, -60, 0, 60, 120, -60, 120}}, {1, INT64_MIN, 60u, 8u, {-121, -120, -60, 0, 60, 120, -60, 120}}, {1, -17, 60u, 4u, {-17, 59, 119, 120}},
                {1, -61, 60u, 6u, {-61, -1, 59, 119, -60, 120}}, {0, 0, 1u, 13u, {-121, -120, -61, -60, -17, -1, 0, 59, 60, 119, 120, -60, 120}}};
    enum { POINTS = sizeof when / sizeof *when };
    static const unsigned char *some[] = {(const unsigned char *)"\1a", (const unsigned char *)"\1b"};
    struct columns cs = {.n = 1u, .c = {{.name = "v", .category = 1, .lowest = 1, .most = 2u, .names = 2u, .name_at = some}}};
    uint64_t values[POINTS];
    char path[] = "/tmp/gpstiles_ut_values_XXXXXX", why[256];
    const int fd = mkstemp(path);
    struct tilefile tf;
    for (size_t i = 0u; i < POINTS; i++)
        values[i] = i + 2u < POINTS ? 1u : 2u;
    CHECK(fd >= 0 && close(fd) == 0 && one_column(path, &cs, NULL, values, when, 0, POINTS) == 0 && verified(path) && tilefile_open(path, &tf) == TILEFILE_OK);
    for (size_t k = 0u; k < sizeof asks / sizeof *asks; k++) {
        struct seen got = {.n = 0u};
        const struct measure q = {.box = &route_world, .has_time = asks[k].has_time, .t0 = asks[k].t0, .t1 = 200};
        const struct measure_list list = {.tracks = 1, .every = asks[k].every, .limit = UINT64_MAX, .row = see, .ctx = &got};
        uint64_t n = 0u;
        CHECK(measure_rows(&tf, NULL, &q, &list, &n, why, sizeof why) == AREA_OK);
        CHECK_EQ_U64(asks[k].n, n);
        CHECK_EQ_U64(n, got.n);
        CHECK(memcmp(got.at, asks[k].want, got.n * sizeof *got.at) == 0);
    }
    tilefile_close(&tf);
    unlink(path);
}

static int take_row(const struct area_row *row, void *ctx)
{
    (void)row;
    (void)ctx;
    return 0;
}

/* The smallest limit with which the rows of a question by track are counted, or given; with one less it's refused. */
static uint64_t least_work(const struct tilefile *tf, struct measure q, uint64_t every, int give)
{
    const struct measure_list list = {.tracks = 1, .every = every, .limit = UINT64_MAX, .row = give ? take_row : NULL};
    q.box = q.poly == NULL ? &route_world : NULL;
    uint64_t no = 0u, yes = UINT64_C(1) << 40;
    while (yes - no > 1u) {
        uint64_t n = 99u;
        char why[256] = "";
        q.most = no + (yes - no) / 2u;
        const int rc = measure_rows(tf, NULL, &q, &list, &n, why, sizeof why);
        if (rc != AREA_OK && (rc != AREA_LIMIT || strcmp(why, "that is too much work for one question: ask for fewer names") != 0))
            return 0u;
        *(rc == AREA_OK ? &yes : &no) = q.most;
    }
    return yes;
}

/* What is looked at before the first row goes out has a price: seconds, places, and the numbers that conditions ask for. Points that needn't be read cost nothing. */
static void rows_of_tracks_have_their_price(void)
{
    enum { TYPES = 5 };
    const struct area_xy corners[4] = {{0u, 0u}, {UINT32_MAX, 0u}, {UINT32_MAX, UINT32_MAX}, {0u, UINT32_MAX}};
    struct area_polygon poly = {.n = 4u, .bounds = route_world};
    uint64_t of_last = 0u;
    char last[300], moving[320];
    static char tenths[4096]; /* 0.1, 0.3, 0.5 ... 102.1 */
    struct file f;
    memcpy(poly.v, corners, sizeof corners);
    make_columns(TYPES);
    make_rows(TYPES, 60u, SECONDS);
    CHECK(open_file(&f, 60u, 0, TRACKS, 0u) == 0);
    for (size_t i = 0u; i < ROWS; i++)
        of_last += type_number(&rows[i]) == TYPES;
    CHECK(of_last > 100u && of_last < ROWS / 2u);
    print(last, sizeof last, "type:%.*s", (int)COLUMN_TEXT, (const char *)names[TYPES - 1u] + 2);
    print(moving, sizeof moving, "%s;speed:1..", last);
    CHECK_EQ_U64(1u, least_work(&f.tf, (struct measure){.effort = 1u}, 0u, 0)); /* all rows as they come: nothing is done in vain */
    const uint64_t all = least_work(&f.tf, (struct measure){.effort = 1u}, 60u, 0), one = least_work(&f.tf, (struct measure){.where = last}, 60u, 0), some = least_work(&f.tf, (struct measure){.where = moving}, 60u, 0);
    CHECK(all >= ROWS * UINT64_C(8) && all <= ROWS * UINT64_C(200)); /* a number is an eighth of a nanosecond */
    CHECK_EQ_U64(all / ROWS * of_last, one);
    CHECK(some >= one + of_last - 8u && some < 2u * one);
    CHECK(least_work(&f.tf, (struct measure){.where = moving}, 0u, 0) >= of_last - 8u);
    CHECK(least_work(&f.tf, (struct measure){.poly = &poly, .where = last}, 0u, 0) >= of_last * 16u); /* at least one side is looked at for each point */
    CHECK_EQ_U64((all + 2u) / 3u, least_work(&f.tf, (struct measure){.effort = 3u}, 60u, 0));
    CHECK(least_work(&f.tf, (struct measure){.has_time = 1, .t0 = START + 7000, .t1 = START + 7119}, 60u, 0) < all / 4u); /* few points are from these two minutes, and the others aren't read */
    /* The speeds of 64 points are spread so widely that they are compared with most of these 511 numbers, first to find points and then to choose them. If they are compared with only one
     * range, to get the blocks is most of the work, and they are got twice, too. As much as that has to be allowed before the first row is given, when nobody has looked. */
    for (unsigned i = 1u, at = 0u; i < 1022u; i += 2u)
        at += (unsigned)snprintf(tenths + at, sizeof tenths - at, "%s%u.%u", i == 1u ? "speed:" : ",", i / 10u, i % 10u);
    for (int k = 0; k < 2; k++) {
        const struct measure q = {.where = k == 0 ? tenths : "speed:0..50"};
        const uint64_t counting = least_work(&f.tf, q, 0u, 0), giving = least_work(&f.tf, q, 0u, 1);
        CHECK(counting > ROWS * (k == 0 ? UINT64_C(700) : UINT64_C(5)) && giving >= counting && giving < 3u * counting);
    }
    close_file(&f);
}

/* A frame whose three numbers are the last two of 32 bits, and then 0, which stands for none: from the page's entry on, everything about it is right but the number that it begins
 * with. For the points with this 0 the sum has 2^32 each, and the others are large enough for that: nothing but the least number tells that nobody can have it. */
static void a_number_that_wraps_around(void)
{
    enum { POINTS = 128 };
    static const unsigned char *some[] = {(const unsigned char *)"\1a", (const unsigned char *)"\1b"};
    struct columns cs = {.n = 2u, .c = {{.name = "far", .lowest = -INT64_C(2147483647), .most = UINT32_MAX}, {.name = "type", .category = 1, .lowest = 1, .most = 3u, .names = 2u, .name_at = some}}};
    const struct measure q = {.box = &route_world, .where = "type:a", .of = "far"};
    uint64_t values[POINTS], sum = 0u, off = 0u, size = 0u, at;
    char path[] = "/tmp/gpstiles_ut_values_XXXXXX", why[256];
    int fd = mkstemp(path);
    CHECK(fd >= 0 && close(fd) == 0);
    for (uint32_t i = 0u; i < POINTS; i++) {
        const uint32_t far = i < 64u ? 7u + i % 3u : i == 64u ? UINT32_MAX : 5u, type = i < 64u && i % 3u != 2u ? 2u : 1u;
        values[i] = (uint64_t)far << 2 | type;
        sum += type == 1u ? far : 0u;
    }
    CHECK(one_column(path, &cs, NULL, values, NULL, 0, POINTS) == 0 && verified(path));
    struct tilefile tf;
    struct measured got;
    struct values_entry e;
    unsigned char page[4096], entry[24], base[4], widths[2];
    CHECK(tilefile_open(path, &tf) == TILEFILE_OK && measure(&tf, NULL, &q, &got, why, sizeof why) == AREA_OK);
    CHECK(got.sums.with[0] == 85u && got.sums.sum[0] == sum && got.sums.least[0] == 5u && got.sums.most[0] == UINT32_MAX);
    measured_free(&got);
    const struct values vs = *gpt2_values(tf.v2);
    CHECK((fd = open(path, O_RDWR)) >= 0 && section_of(fd, "VALS", &off, &size) == 0 && read_entry(fd, &vs, 0u, 0u, 0u, page, entry, &at, &e) == 0);
    const off_t block = (off_t)load32(page); /* the frames' widths, then what each begins with above the least number, in 32 bits */
    CHECK(pread(fd, widths, 2u, block) == 2 && widths[0] == 2u && widths[1] == 32u && pread(fd, base, 4u, block + 2) == 4 && load32(base) == 2u && e.least == 5u && e.most == UINT32_MAX);
    store32(base, UINT32_MAX - 1u - 5u);
    CHECK(pwrite(fd, base, 4u, block + 2) == 4 && seal_values(fd, &vs, off) == 0 && close(fd) == 0);
    tilefile_close(&tf);
    tilefile_clear_error();
    CHECK(tilefile_open(path, &tf) == TILEFILE_OK && measure(&tf, NULL, &q, &got, why, sizeof why) == AREA_DATA_ERROR);
    CHECK(strstr(tilefile_last_error(), "a value that its column can't have") != NULL && verify_says(path) == 1);
    tilefile_close(&tf);
    unlink(path);
}

/* A list of columns is read with its section's first 8192 bytes, and what a longer one has behind them in a second piece. */
static void long_lists_of_names(void)
{
    enum { HEAD = 80, LONGEST = 100000, MOST = (LONGEST - HEAD) / 8, POINTS = 500 };
    static const uint32_t sizes[] = {8184u, 8192u, 8200u, 8208u, 16384u, 16392u, LONGEST};
    static unsigned char bytes[MOST][8];
    static const unsigned char *at[MOST];
    char path[] = "/tmp/gpstiles_ut_values_XXXXXX", why[256];
    int fd = mkstemp(path);
    CHECK(fd >= 0 && close(fd) == 0);
    number_names(MOST, bytes, at);
    for (size_t s = 0u; s < sizeof sizes / sizeof *sizes; s++) {
        const uint32_t n = (sizes[s] - HEAD) / 8u;
        struct columns cs = {.n = 1u, .c = {{.name = "v", .category = 1, .lowest = 1, .most = 65535u, .names = n, .name_at = at}}};
        uint64_t values[POINTS], last = 0u, off, all;
        for (uint32_t i = 0u; i < POINTS; i++) {
            values[i] = below(5u) == 0u ? n : 1u + below(n);
            last += values[i] == n;
        }
        size_t size = 0u;
        free(columns_encode(&cs, &size));
        CHECK(size == sizes[s] && one_column(path, &cs, NULL, values, NULL, 0, POINTS) == 0 && verified(path));
        struct tilefile tf;
        struct measured got;
        char where[] = "v:.......";
        memcpy(where + 2, at[n - 1u] + 1, 7u);
        CHECK(tilefile_open(path, &tf) == TILEFILE_OK && columns_alike(&gpt2_values(tf.v2)->columns, &cs));
        CHECK(measure(&tf, NULL, &(struct measure){.box = &route_world, .where = where}, &got, why, sizeof why) == AREA_OK && last > 50u);
        CHECK_EQ_U64(last, got.sums.points[0]);
        measured_free(&got);
        tilefile_close(&tf);
        unsigned char wrong = '#'; /* the last digit of all */
        CHECK((fd = open(path, O_RDWR)) >= 0 && section_of(fd, "VALS", &off, &all) == 0 && pwrite(fd, &wrong, 1u, (off_t)(off + size - 1u)) == 1 && close(fd) == 0);
        CHECK(tilefile_open(path, &tf) == TILEFILE_CORRUPT);
    }
    unlink(path);
}

/* A number of units, near this one, that lies as close as can be to the middle between two doubles after its division by 10^decimals. */
static uint64_t near_a_middle(uint64_t units, uint32_t decimals)
{
    int e;
    const uint64_t m = (uint64_t)ldexp(frexp(from_text((int64_t)units, decimals), &e), 53); /* the nearest double is m * 2^(e - 53) */
    const wide middle = (wide)(2u * m + 1u) * ten_to(decimals);
    return (uint64_t)(e > 53 ? middle << (e - 54) : middle >> (54 - e)) + (e > 53 ? 0u : below(2u));
}

/* Beyond 2^53 units a double doesn't hold them all: units and 10^decimals as doubles, divided, are rounded twice, which often gives the wrong neighbor. */
static void numbers_beyond_a_double(void)
{
    char path[] = "/tmp/gpstiles_ut_values_XXXXXX";
    const int fd = mkstemp(path);
    uint32_t hard = 0u;
    CHECK(fd >= 0 && close(fd) == 0);
    for (uint32_t i = 0u; i < 9u * 9u * 2u * 2u; i++) {
        const uint32_t decimals = 1u + i % 9u, bits = 53u + i / 9u % 9u, all = UINT32_MAX;
        const int minus = i / 81u % 2u != 0u;
        const uint64_t low = (UINT64_C(1) << bits) + below((UINT64_C(1) << bits) - all), most = (uint64_t)INT64_MAX / (low + all);
        const uint32_t n = most < 48u ? (uint32_t)most : 48u;
        struct columns cs = {.n = 1u, .c = {{.name = "v", .decimals = decimals, .lowest = minus ? -(int64_t)(low + all - 1u) : (int64_t)low, .most = all}}};
        int64_t units[48];
        uint64_t values[48];
        for (uint32_t k = 0u; k < n; k++) {
            const uint64_t any = low + below(all), middle = near_a_middle(any, decimals), u = middle >= low && middle < low + all ? middle : any;
            units[k] = minus ? -(int64_t)u : (int64_t)u;
            values[k] = (uint64_t)(units[k] - cs.c[0].lowest) + 1u;
            hard += (double)units[k] / (double)ten_to(decimals) != from_text(units[k], decimals);
        }
        gpstiles_dataset *ds;
        gpstiles_scan *scan;
        struct ArrowArrayStream s;
        struct ArrowArray a;
        CHECK(one_column(path, &cs, NULL, values, NULL, 0, n) == 0 && gpstiles_open(path, NULL, &ds, NULL) == GPSTILES_OK);
        CHECK(gpstiles_scan_open(ds, NULL, &scan, NULL, NULL) == GPSTILES_OK && gpstiles_scan_to_arrow(scan, GPSTILES_COLUMN_VALUES, 48u, &s, NULL) == GPSTILES_OK);
        gpstiles_close(ds);
        CHECK(s.get_next(&s, &a) == 0 && a.release != NULL && a.length == (int64_t)n && a.n_children == 1);
        for (uint32_t k = 0u; k < n; k++) {
            const double got = ((const double *)a.children[0]->buffers[1])[k], want = from_text(units[k], decimals);
            if (got != want)
                fprintf(stderr, "%" PRId64 " with %u decimals: %.17g, not %.17g\n", units[k], (unsigned)decimals, got, want);
            CHECK(got == want);
        }
        a.release(&a);
        s.release(&s);
    }
    CHECK(hard > 400u);
    unlink(path);
}

/* A file whose header names a later first and an earlier last second than the points have. That takes a verify to find out; a question about spans of time must
 * only put such points into the first and the last span, and not beside them. */
static void points_outside_of_the_times(void)
{
    static const struct pt_rec pts[] = {{1u, 65}, {2u, 70}, {3u, 100}, {4u, 130}, {5u, 170}};
    const struct area_box all = {.x1 = UINT32_MAX, .y1 = UINT32_MAX};
    const struct measure q = {.box = &all, .every = 1u};
    char path[] = "/tmp/gpstiles_ut_values_XXXXXX", why[256];
    static unsigned char b[65536];
    int fd = mkstemp(path);
    CHECK(fd >= 0 && close(fd) == 0 && build_seconds_file(path, pts, 5u, 1, 0, 60u) == 0 && (fd = open(path, O_RDWR)) >= 0);
    const ssize_t size = pread(fd, b, sizeof b, 0);
    const uint32_t at = load32(b + 344), table = at + 192u + (uint32_t)b[376] * 64u; /* the time index and what follows its levels of one line each */
    CHECK(size > 512 && (size_t)size < sizeof b && load32(b + 396) == 65u && load32(b + at + 40) == 170u && table + b[376] * 6u == (uint32_t)size);
    b[396] = 110u;
    b[at + 40u] = 125u;
    store32(b + 372, (uint32_t)crc32(crc32(0u, b + at, 192u), b + table, (uInt)((uint32_t)size - table)));
    memset(b + 16, 0, 4u);
    store32(b + 16, (uint32_t)crc32(0u, b, 512u));
    CHECK(pwrite(fd, b, (size_t)size, 0) == size && close(fd) == 0);
    struct verify_result r;
    struct tilefile tf;
    struct measured got;
    CHECK(tilefile_verify_path(path, &r) == VERIFY_CORRUPT && strcmp(r.section, "seconds") == 0 && tilefile_open(path, &tf) == TILEFILE_OK);
    for (int way = 0; way < 2; way++) { /* the time index alone (0) leaves out what is earlier than the first span, and reading each point's time (1) doesn't */
        const uint64_t want[16] = {[0] = way == 0 ? 0u : 3u, [15] = 2u};
        gpt2_set_way_for_test(way);
        const int rc = measure(&tf, NULL, &q, &got, why, sizeof why);
        gpt2_set_way_for_test(0);
        CHECK(rc == AREA_OK && got.begin == 110 && got.groups == 16u && memcmp(got.sums.points, want, sizeof want) == 0);
        measured_free(&got);
    }
    tilefile_close(&tf);
    unlink(path);
}

const struct check_case values_cases[] = {
    {"decimals_as_text", "a value that is off by one unit after its text was read, or an average rounded wrongly", decimals_as_text},
    {"columns_from_options", "a column with another range or number of decimals than was asked for; a value outside of it kept", columns_from_options},
    {"conditions_as_text", "a condition that means something else than it says", conditions_as_text},
    {"blocks_as_the_format_says", "a number that another reader of the format finds different, or reading outside of a broken block", blocks_as_the_format_says},
    {"questions_by_place", "a point counted that a condition doesn't let through, a sum with a missing value, a least or largest one from other points", questions_by_place},
    {"questions_by_time", "values that belong to other points in the order of times", questions_by_time},
    {"damaged_values_are_refused", "an answer from damaged values, or from pages in the wrong place", damaged_values_are_refused},
    {"values_that_contradict_themselves", "a number that its column can't have, or a sum that no numbers can have, from pages and blocks with right checksums (step 50)",
     values_that_contradict_themselves},
    {"a_number_that_wraps_around", "a least number that stands for none, from a frame with right checksums (step 50)", a_number_that_wraps_around},
    {"names_have_their_price", "a question for each name that takes many times as long as it is allowed to, because only its points were counted and not their names (step 50)",
     names_have_their_price},
    {"damage_is_told_by_shares_too", "an answer without the share that met the damage, or a log that doesn't say what is wrong because another thread found it (step 50)",
     damage_is_told_by_shares_too},
    {"verify_finds_every_wrong_bit", "a file whose values are wrong under right checksums, and verify says that it is all right", verify_finds_every_wrong_bit},
    {"built_from_several_files", "values that change places with those of other points, or names, on the way through the sort", built_from_several_files},
    {"merged_from_several_files", "points in another order than build gives them, or with other names, after files were joined", merged_from_several_files},
    {"segments_with_values", "a name of one segment that means another one in the next; files together whose values can't be compared", segments_with_values},
    {"segments_get_tracks", "tracks that joining segments forgets, or that a segment alone in its slot never gets", segments_get_tracks},
    {"every_point_type_by_type", "a point that is missing among those of its name, or comes too early; one whose place, second or values are another's (step 51)", every_point_type_by_type},
    {"many_names_have_their_price",
     "how many different trips there were, asked name by name through 200,000 trips for a few points, or by place for very many: in both cases several times the work (step 51)", many_names_have_their_price},
    {"narrow_spans_have_their_price", "how many points in each second, for a fifteenth of what it takes: a server with the time index busy for long, and tracks that nobody asks (step 51)", narrow_spans_have_their_price},
    {"a_cache_favors_the_order_of_time", "a server with everything in its cache that reads the times of a whole region for an hour's question, as if nobody had asked before (step 51)", a_cache_favors_the_order_of_time},
    {"tracks_of_many_names", "a name that gets another one's points, because where they begin stands on the next page (step 51)", tracks_of_many_names},
    {"names_that_end_before_they_begin", "a walk through points up to 2^64 in a damaged file whose pages are right one by one (step 51)", names_that_end_before_they_begin},
    {"first_points_of_spans", "a track with two points in one span of time, or with none in one before 1970, or spans that don't begin with the window (step 51)", first_points_of_spans},
    {"rows_of_tracks_have_their_price", "a question about all ships that keeps a server busy for minutes before the first row, or one ship's track refused because there are many others (step 51)",
     rows_of_tracks_have_their_price},
    {"measured_in_a_file", "a point on a border, at the window's end or in the next span of time that is missing or counted twice; another number of points by place than by time", measured_in_a_file},
    {"a_category_without_names", "a question that divides by the number of a category's names, which stops the whole server if there is none (step 51)", a_category_without_names},
    {"measured_in_segments", "a segment that isn't asked, or whose names mean others; the points of a rollup counted once more", measured_in_segments},
    {"asked_through_the_library",
     "a value that a program gets for another point, or as a number that means nothing to it; rows that conditions leave out and that come nevertheless, or the other way round; names that are gone with the file (step 50)",
     asked_through_the_library},
    {"numbers_beyond_a_double", "a large number with decimals that comes to a program as the second nearest double (step 50)", numbers_beyond_a_double},
    {"points_outside_of_the_times", "points that are added up outside of the memory for the answer, because a file lies about its last second (step 50)", points_outside_of_the_times},
    {"points_without_values",
     "a question about a column that is answered for points without any, a crash for points without times, or no answer about points alone (step 50)", points_without_values},
    {"looks_at_sides_are_work", "a polygon that costs nothing, or eight times as much because eight threads work on a question about it; one that is refused although it's little work (step 50)",
     looks_at_sides_are_work},
    {"each_point_is_in_one_share", "points that no share has, or two, at the end of a file, of a block, or if there are fewer steps than shares (step 50)", each_point_is_in_one_share},
    {"exports_of_a_polygon", "an export that says another number of rows than it has, or whose rows end in the middle because the second look at them seemed too much work (step 50)",
     exports_of_a_polygon},
    {"ships_in_pixels_are_asked_by_time", "a map tile with different ships that reads the times of all its points, as if each one were another ship in another pixel", ships_in_pixels_are_asked_by_time},
    {"ships_that_stay_in_their_pixels_are_asked_by_time", "a map tile with different ships that goes by place, as if each position made another pair of a ship and a pixel (step 51)", ships_that_stay_in_their_pixels_are_asked_by_time},
    {"short_trips_in_pixels_are_asked_by_place", "a map tile with different trips of two points that goes by time for most of a day, as if the next 16 points in a pixel were the same trip's", short_trips_in_pixels_are_asked_by_place},
    {"states_in_pixels_are_asked_by_place", "a map tile with how many states there are in each pixel that goes by time, as if each of them were one ship that stays where it is (step 51)",
     states_in_pixels_are_asked_by_place},
    {"many_names_among_neighbors", "a question for each name of one kind and for how many of the other that goes the longer way, as if all neighbors had the same name (step 51)", many_names_among_neighbors},
    {"one_wrong_date", "a server that is busy for long with a question that seemed to be about few points, or answers it in the slowest way, because one date in the file is wrong (step 51)", one_wrong_date},
    {"few_points_are_asked_by_place",
     "a question about a few of very many points that reads the times of all of them, a sample of the points that changes the answer, or work that is charged twice or not at all (step 50)", few_points_are_asked_by_place},
    {"a_place_has_its_own_share_of_a_window", "a question that is refused, or asked in a slow way, because elsewhere most points came lately: the share that the window has of all points is taken for its share of the place's",
     a_place_has_its_own_share_of_a_window},
    {"a_window_is_counted_without_the_order_of_time", "the slowest way, and a question refused for nothing, in every file that was built without --by-time and has one wrong date in it (step 51)",
     a_window_is_counted_without_the_order_of_time},
    {"a_condition_costs_the_times_that_are_read", "a question with a condition that keeps a server busy for longer than is allowed, in a file with one wrong date: what its times cost is guessed from the length of the "
     "window (step 51)", a_condition_costs_the_times_that_are_read},
    {"a_step_has_fewer_pieces_than_the_file", "a place in a city for some days that is asked two to four times as slowly as by time, as if its edge cut as many groups of points in each hour as in all of them together (step 51)",
     a_step_has_fewer_pieces_than_the_file},
    {"few_points_have_their_price_beside_many", "a window whose hours are judged only from those with most of the points: many small ones beside them seem to take no time (step 51)", few_points_have_their_price_beside_many},
    {"too_many_pieces_are_asked_ship_by_ship", "a crash, or a refusal, if the points of a polygon lie in too many pieces of the file and nothing but the tracks is left: no window of time, no condition (step 51)",
     too_many_pieces_are_asked_ship_by_ship},
    {"only_a_few_blocks_are_looked_at_first",
     "a question that looks at all of a place's blocks, or for longer than the answer takes, before it chooses the fastest way (step 51)", only_a_few_blocks_are_looked_at_first},
    {"no_bad_way_is_chosen", "a question that takes many times longer than it has to, because it is answered by place, by time or ship by ship where another way is much shorter (step 51)", no_bad_way_is_chosen},
    {"many_points_are_asked_by_track",
     "a question about many points in many spans of time that looks at them by place although the tracks would tell it in a fraction of the time, or is even refused as too much work; or a small one that goes through all tracks (step 51)", many_points_are_asked_by_track},
    {"strips_are_asked_by_place", "a question about a narrow polygon that goes through all points in its bounds, one ship after the other, and takes many times as long, or is refused as too much work (step 51)", strips_are_asked_by_place},
    {"spans_of_many_pieces_are_asked_by_track", "a question about how many points there are in each hour that is refused as too much work, or takes the time index's long way, although the tracks would tell it at once (step 51)",
     spans_of_many_pieces_are_asked_by_track},
    {"spans_begin_at_multiples", "days that begin at the first point's second instead of at midnight, or times before 1970 in the wrong day", spans_begin_at_multiples},
    {"questions_without_an_answer", "a question that is answered although it makes no sense, or that takes more room than there is", questions_without_an_answer},
    {"lists_of_columns", "two different lists of columns that mean the same", lists_of_columns},
    {"long_lists_of_names", "a file that can't be opened, or whose names are others, because its list of columns has more bytes than are read at first (step 50)", long_lists_of_names},
    {"pages_with_all_their_blocks", "the second page of a column, or blocks that are larger than somebody thought", pages_with_all_their_blocks},
    {"the_writer_counts", "a block that is missing or too many, or numbers that a temporary file has changed", the_writer_counts},
    {"sums_that_fit", "a file whose points could add up to more than 64 bits hold, or one refused although they can't", sums_that_fit},
    {"the_writer_refuses", "a file whose equal points stand in another order than after a merge; a number without a name", the_writer_refuses},
};
const size_t values_cases_count = sizeof values_cases / sizeof *values_cases;
