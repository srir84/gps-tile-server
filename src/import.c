/* import.c: text rows → Z-order codes, declared in import.h (DESIGN §8). */
#include "import.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "geo.h"
#include "pts.h"
#include "sys.h"
#include "ztable.h"

#define READ_SIZE (1u << 20) /* must be larger than IMPORT_MAX_LINE and IMPORT_MAX_POLYLINE_LINE */
_Static_assert(IMPORT_MAX_LINE < READ_SIZE && IMPORT_MAX_POLYLINE_LINE < READ_SIZE, "a row must fit the read buffer");

/* 1 if c can be in a number. Comparisons, not strchr() in a list of the 15: that takes up to six times as long for random digits, by where in the
 * program the list happens to lie (macOS searches it in two pieces if it crosses a multiple of 16). */
static int in_a_number(char c)
{
    return (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '+' || c == 'e' || c == 'E';
}

int import_parse_number(const char *text, size_t length, double *out)
{
    if (length == 0)
        return -1;
    for (size_t i = 0; i < length; i++) {
        if (!in_a_number(text[i]))
            return -1;
    }
    char *end; /* strtod stops at text[length], which is '\0' */
    double value = strtod(text, &end);
    if (end != text + length)
        return -1;
    *out = value;
    return 0;
}

int import_delim_ok(char c)
{
    return c != '\0' && c != '\n' && c != '\r' && !in_a_number(c);
}

/* 1 if s[0..n) holds a quote without a partner. */
static int odd_quotes(const char *s, size_t n)
{
    int odd = 0;
    for (size_t i = 0; i < n; i++)
        odd ^= s[i] == '"';
    return odd;
}

enum { LON, LAT, TIME, VALUES, FIELDS = VALUES + COLUMNS_MOST };

struct field {
    char *text;
    size_t size;
    int quoted; /* it stood between quotes: "" in it is one quote */
};

/* The fields that are needed, in the order in which a row has them. */
struct plan {
    unsigned n;
    struct {
        unsigned col, field;
    } at[FIELDS];
};

static struct plan make_plan(const struct import_options *options, const struct import_values *values)
{
    struct plan p = {0};
    for (unsigned i = 0u; i < FIELDS; i++) {
        const unsigned col = i == LON   ? options->lon_col
                             : i == LAT ? options->lat_col
                             : i == TIME ? options->time_col
                             : values != NULL && i - VALUES < values->columns.n ? values->col[i - VALUES] : 0u;
        if (col == 0u)
            continue;
        unsigned k = p.n++;
        for (; k > 0u && p.at[k - 1u].col > col; k--)
            p.at[k] = p.at[k - 1u];
        p.at[k].col = col;
        p.at[k].field = i;
    }
    return p;
}

/* Finds the plan's fields in one pass.
 * For non-TSV lines containing '"', validates single-line CSV quotes across the ENTIRE row (rejecting
 * unclosed or malformed quotes anywhere so multiline fields or broken quotes never shift columns).
 * Text after a quoted part belongs to the field, as in the ship's name "LANDON" LOBSTAH, if every field of the row has its
 * quotes in pairs. In "Smith" & Sons, Inc" they don't, and nobody can tell which comma ends the field: refused.
 * For TSV ('\t') or lines without '"', uses pure memchr(delim) scanning for speed and TSV safety. */
static int find_fields(char *line, size_t length, char delim, const struct plan *p, struct field f[FIELDS])
{
    unsigned got = 0u;
    if (delim == '\t' || delim == '"' || memchr(line, '"', length) == NULL) {
        char *from = line, *const end = line + length;
        for (unsigned k = 1u;; k++) {
            char *const stop = memchr(from, delim, (size_t)(end - from));
            for (; got < p->n && p->at[got].col == k; got++)
                f[p->at[got].field] = (struct field){from, (size_t)((stop != NULL ? stop : end) - from), 0};
            if (got == p->n)
                return 0;
            if (stop == NULL)
                return -1;
            from = stop + 1;
        }
    }

    size_t i = 0;
    int text_after = 0, odd = 0;
    for (unsigned k = 1u;; k++) {
        size_t begin, end;
        int quoted = 0;
        if (i < length && line[i] == '"') {
            begin = ++i;
            for (;;) {
                char *quote = memchr(line + i, '"', length - i);
                if (quote == NULL)
                    return -1; /* unclosed quote (including split multiline record) */
                i = (size_t)(quote - line);
                if (i + 1 < length && line[i + 1] == '"') {
                    i += 2;
                    continue;
                }
                break;
            }
            end = i++;
            quoted = 1;
            if (i < length && line[i] != delim) {
                const char *next = memchr(line + i, delim, length - i);
                end = next != NULL ? (size_t)(next - line) : length;
                text_after = 1;
                quoted = 0;
                odd |= odd_quotes(line + i, end - i);
                i = end;
                begin--; /* the field with its quotes: never a number */
            }
        } else {
            begin = i;
            char *next = memchr(line + i, delim, length - i);
            i = next != NULL ? (size_t)(next - line) : length;
            end = i;
            odd |= odd_quotes(line + begin, end - begin);
        }
        for (; got < p->n && p->at[got].col == k; got++)
            f[p->at[got].field] = (struct field){line + begin, end - begin, quoted};
        if (i >= length)
            return got == p->n && !(text_after && odd) ? 0 : -1;
        i++;
    }
}

static int ascii_lower(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') ? (int)(c + ('a' - 'A')) : (int)c;
}

static int header_name_match(const char *field, size_t flen, int quoted, const char *want)
{
    char norm[256];
    size_t n = 0;
    for (size_t i = 0; i < flen; i++) {
        if (quoted && field[i] == '"' && i + 1 < flen && field[i + 1] == '"')
            i++;
        if (n + 1 >= sizeof norm)
            return 0;
        norm[n++] = field[i];
    }
    size_t lo = 0, hi = n;
    while (lo < hi && (norm[lo] == ' ' || norm[lo] == '\t'))
        lo++;
    while (hi > lo && (norm[hi - 1] == ' ' || norm[hi - 1] == '\t'))
        hi--;
    size_t wlen = strlen(want);
    if (hi - lo != wlen)
        return 0;
    for (size_t i = 0; i < wlen; i++) {
        if (ascii_lower((unsigned char)norm[lo + i]) != ascii_lower((unsigned char)want[i]))
            return 0;
    }
    return 1;
}

int import_find_header_col(const char *line, size_t length, char delim, const char *name)
{
    if (line == NULL || name == NULL || name[0] == '\0')
        return -1;
    if (length > 0 && line[length - 1] == '\r')
        length--;
    if (length >= 3 && (unsigned char)line[0] == 0xEF && (unsigned char)line[1] == 0xBB &&
        (unsigned char)line[2] == 0xBF) {
        line += 3;
        length -= 3;
    }
    if (length == 0)
        return 0;
    int allow_quotes = (delim != '\t' && delim != '"');
    size_t i = 0;
    int match = 0;
    for (unsigned k = 1;; k++) {
        size_t begin, end;
        int quoted = 0;
        if (allow_quotes && i < length && line[i] == '"') {
            quoted = 1;
            begin = ++i;
            for (;;) {
                const char *quote = memchr(line + i, '"', length - i);
                if (quote == NULL)
                    return -1;
                i = (size_t)(quote - line);
                if (i + 1 < length && line[i + 1] == '"') {
                    i += 2;
                    continue;
                }
                break;
            }
            end = i++;
            if (i < length && line[i] != delim)
                return -1;
        } else {
            begin = i;
            const char *next = memchr(line + i, delim, length - i);
            i = next != NULL ? (size_t)(next - line) : length;
            end = i;
        }
        if (header_name_match(line + begin, end - begin, quoted, name)) {
            if (k > 10000u || match != 0)
                return -1; /* duplicate match or column index past limit */
            match = (int)k;
        }
        if (i >= length)
            return match;
        i++;
    }
}

enum import_result import_point(double lon, double lat, uint64_t *code)
{
    if (lon == 0.0 && lat == 0.0)
        return IMPORT_ZERO;
    if (!geo_valid_lon(lon) || !geo_valid_lat(lat))
        return IMPORT_OUT_OF_RANGE;
    *code = geo_code(geo_world_x(lon), geo_world_y(lat));
    return IMPORT_POINT;
}

int import_csv_column(const char *line, size_t length, char delim, unsigned col, const char **start,
                      size_t *field_length)
{
    size_t i = 0;
    int found = 0;
    for (unsigned k = 1;; k++) { /* every field, so a broken quote anywhere in the row refuses it */
        size_t begin, end;
        if (i < length && line[i] == '"') {
            begin = ++i;
            for (;;) {
                const char *quote = memchr(line + i, '"', length - i);
                if (quote == NULL)
                    return -1; /* not closed */
                i = (size_t)(quote - line);
                if (i + 1 < length && line[i + 1] == '"') {
                    i += 2; /* "" is a quote inside the field */
                    continue;
                }
                break;
            }
            end = i++;
            if (i < length && line[i] != delim)
                return -1;
        } else {
            begin = i;
            const char *next = memchr(line + i, delim, length - i);
            i = next != NULL ? (size_t)(next - line) : length;
            end = i;
        }
        if (k == col) {
            *start = line + begin;
            *field_length = end - begin;
            found = 1;
        }
        if (i >= length)
            return found ? 0 : -1; /* the row's end: too few columns unless col was among them */
        i++;                       /* past the delimiter */
    }
}

static size_t skip_blanks(const char *s, size_t i, size_t n)
{
    while (i < n && (s[i] == ' ' || s[i] == '\t'))
        i++;
    return i;
}

/* One number of a pair list: up to the next ',', ']', space or tab. */
static int list_number(const char *s, size_t *i, size_t n, double *out)
{
    char text[64];
    size_t start = *i;
    while (*i < n && s[*i] != ',' && s[*i] != ']' && s[*i] != ' ' && s[*i] != '\t')
        (*i)++;
    size_t length = *i - start;
    if (length == 0 || length >= sizeof text)
        return -1;
    memcpy(text, s + start, length);
    text[length] = '\0';
    return import_parse_number(text, length, out);
}

long import_parse_polyline(const char *s, size_t n, double *lonlat, size_t max_pairs)
{
    size_t i = skip_blanks(s, 0, n), pairs = 0;
    if (i >= n || s[i++] != '[')
        return -1;
    i = skip_blanks(s, i, n);
    if (i < n && s[i] == ']')
        return skip_blanks(s, i + 1, n) == n ? 0 : -1;
    for (;;) {
        if (pairs == max_pairs || i >= n || s[i++] != '[')
            return -1;
        double *pair = lonlat + 2 * pairs;
        i = skip_blanks(s, i, n);
        if (list_number(s, &i, n, &pair[0]) != 0)
            return -1;
        i = skip_blanks(s, i, n);
        if (i >= n || s[i++] != ',')
            return -1;
        i = skip_blanks(s, i, n);
        if (list_number(s, &i, n, &pair[1]) != 0)
            return -1;
        i = skip_blanks(s, i, n);
        if (i >= n || s[i++] != ']')
            return -1;
        pairs++;
        i = skip_blanks(s, i, n);
        if (i >= n)
            return -1; /* the list isn't closed */
        if (s[i] == ',') {
            i = skip_blanks(s, i + 1, n);
            continue;
        }
        if (s[i] != ']')
            return -1;
        return skip_blanks(s, i + 1, n) == n ? (long)pairs : -1;
    }
}

#define GPX_TAG "<trkpt"
#define GPX_TAG_LENGTH 6
/* XML's 4 space characters: a test, not strchr (which also matches a string's ending '\0', so a NUL byte would pass). */
static int xml_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* The value of attribute `name` among a start tag's attributes text[0..n): name="v" or name='v', spaces allowed
 * around '='. Returns 1 found (*value, *length set), 0 not there, -1 the attributes are broken or name comes twice. */
static int tag_attribute(const char *text, size_t n, const char *name, const char **value, size_t *length)
{
    size_t name_length = strlen(name), i = 0;
    int found = 0;
    for (;;) {
        while (i < n && xml_space(text[i]))
            i++;
        if (i >= n)
            return found;
        size_t start = i;
        while (i < n && text[i] != '=' && !xml_space(text[i]))
            i++;
        size_t end = i;
        while (i < n && xml_space(text[i]))
            i++;
        if (end == start || i >= n || text[i] != '=')
            return -1; /* not name=value */
        i++;
        while (i < n && xml_space(text[i]))
            i++;
        if (i >= n || (text[i] != '"' && text[i] != '\''))
            return -1;
        char quote = text[i++];
        const char *close = memchr(text + i, quote, n - i);
        if (close == NULL)
            return -1;
        if (end - start == name_length && memcmp(text + start, name, name_length) == 0) {
            if (found)
                return -1; /* twice: which one? */
            found = 1;
            *value = text + i;
            *length = (size_t)(close - (text + i));
        }
        i = (size_t)(close - text) + 1;
    }
}

/* An attribute's number: at most 63 characters, then import_parse_number. Returns 0 if ok. */
static int attribute_number(const char *text, size_t length, double *out)
{
    char copy[64];
    if (length == 0 || length >= sizeof copy)
        return -1;
    memcpy(copy, text, length);
    copy[length] = '\0';
    return import_parse_number(copy, length, out);
}

enum import_result import_gpx_point(const char *text, size_t n, uint64_t *code)
{
    const char *lat_text, *lon_text;
    size_t lat_length, lon_length;
    double lat, lon;
    if (n > 0 && text[n - 1] == '/')
        n--; /* <trkpt lat="1" lon="2"/> */
    if (tag_attribute(text, n, "lat", &lat_text, &lat_length) != 1 ||
        tag_attribute(text, n, "lon", &lon_text, &lon_length) != 1 ||
        attribute_number(lat_text, lat_length, &lat) != 0 || attribute_number(lon_text, lon_length, &lon) != 0)
        return IMPORT_MALFORMED;
    return import_point(lon, lat, code);
}

static int parse_fixed_u(const char *s, size_t n, unsigned *out)
{
    unsigned v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        v = v * 10u + (unsigned)(s[i] - '0');
    }
    *out = v;
    return 0;
}

static unsigned days_in_month(unsigned year, unsigned month)
{
    static const unsigned dim[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month == 2u && ((year % 4u == 0u && year % 100u != 0u) || year % 400u == 0u))
        return 29u;
    return dim[month - 1u];
}

int import_parse_timestamp(const char *text, size_t length, int64_t *out)
{
    if (text == NULL || out == NULL || length == 0 || length > 63u)
        return -1;
    for (size_t i = 0; i < length; i++) {
        if (text[i] == '\0')
            return -1;
    }

    /* Format B: ISO-8601 / RFC-3339 YYYY-MM-DD('T'|'t'|' ')HH:MM:SS['.'<1..9 digits>][('Z'|'z')|[+-]HH[:MM]|HHMM] */
    if (length >= 19u && text[4] == '-') {
        if (text[7] != '-' || (text[10] != 'T' && text[10] != 't' && text[10] != ' ') ||
            text[13] != ':' || text[16] != ':')
            return -1;
        unsigned year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
        if (parse_fixed_u(text + 0, 4, &year) != 0 || parse_fixed_u(text + 5, 2, &month) != 0 ||
            parse_fixed_u(text + 8, 2, &day) != 0 || parse_fixed_u(text + 11, 2, &hour) != 0 ||
            parse_fixed_u(text + 14, 2, &minute) != 0 || parse_fixed_u(text + 17, 2, &second) != 0)
            return -1;
        if (year < 1u || year > 9999u || month < 1u || month > 12u || day < 1u || day > days_in_month(year, month) ||
            hour > 23u || minute > 59u || second > 59u)
            return -1;
        size_t i = 19u;
        if (i < length && text[i] == '.') {
            i++;
            size_t fstart = i;
            while (i < length && text[i] >= '0' && text[i] <= '9')
                i++;
            size_t flen = i - fstart;
            if (flen == 0 || flen > 9u)
                return -1;
        }
        int64_t tz_offset = 0;
        if (i < length) {
            if (text[i] == 'Z' || text[i] == 'z') {
                i++;
            } else if (text[i] == '+' || text[i] == '-') {
                int sign = text[i] == '+' ? 1 : -1;
                i++;
                size_t rem = length - i;
                unsigned oh = 0, om = 0;
                if (rem == 2u) {
                    if (parse_fixed_u(text + i, 2, &oh) != 0)
                        return -1;
                    i += 2u;
                } else if (rem == 4u) {
                    if (parse_fixed_u(text + i, 2, &oh) != 0 || parse_fixed_u(text + i + 2, 2, &om) != 0)
                        return -1;
                    i += 4u;
                } else if (rem == 5u && text[i + 2] == ':') {
                    if (parse_fixed_u(text + i, 2, &oh) != 0 || parse_fixed_u(text + i + 3, 2, &om) != 0)
                        return -1;
                    i += 5u;
                } else {
                    return -1;
                }
                if (oh > 23u || om > 59u)
                    return -1;
                tz_offset = (int64_t)sign * ((int64_t)oh * 3600 + (int64_t)om * 60);
            }
        }
        if (i != length)
            return -1;

        /* Hinnant days_from_civil(year, month, day): exact proleptic Gregorian days since 1970-01-01. */
        int64_t y = (int64_t)year - (month <= 2u ? 1 : 0);
        int64_t era = y / 400;
        unsigned yoe = (unsigned)(y - era * 400);
        unsigned mp = month > 2u ? month - 3u : month + 9u;
        unsigned doy = (153u * mp + 2u) / 5u + day - 1u;
        unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
        int64_t days = era * 146097 + (int64_t)doe - 719468;
        int64_t sec = days * 86400 + (int64_t)hour * 3600 + (int64_t)minute * 60 + (int64_t)second - tz_offset;
        if (sec < IMPORT_TIME_MIN || sec > IMPORT_TIME_MAX)
            return -1;
        *out = sec;
        return 0;
    }

    /* Format A: signed Unix epoch seconds ['+'|'-']<1..19 digits>['.'<1..9 digits>]. */
    size_t i = 0;
    int neg = 0;
    if (text[i] == '-') {
        neg = 1;
        i++;
    } else if (text[i] == '+') {
        i++;
    }
    size_t dstart = i;
    uint64_t mag = 0;
    while (i < length && text[i] >= '0' && text[i] <= '9') {
        unsigned digit = (unsigned)(text[i] - '0');
        if (mag > (UINT64_C(253402300800) - digit) / 10u)
            return -1;
        mag = mag * 10u + digit;
        i++;
    }
    size_t dlen = i - dstart;
    if (dlen == 0 || dlen > 19u)
        return -1;
    int frac_nonzero = 0;
    if (i < length) {
        if (text[i] != '.')
            return -1;
        i++;
        size_t fstart = i;
        while (i < length && text[i] >= '0' && text[i] <= '9') {
            if (text[i] != '0')
                frac_nonzero = 1;
            i++;
        }
        size_t flen = i - fstart;
        if (flen == 0 || flen > 9u || i != length)
            return -1;
    }
    int64_t sec;
    if (neg) {
        if (frac_nonzero)
            mag++; /* floor toward -infinity so -1.5 == 1969-12-31T23:59:58.500Z == -2 */
        sec = -(int64_t)mag;
    } else {
        sec = (int64_t)mag;
    }
    if (sec < IMPORT_TIME_MIN || sec > IMPORT_TIME_MAX)
        return -1;
    *out = sec;
    return 0;
}

static void put_le32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

static void put_le64(unsigned char *p, uint64_t v)
{
    put_le32(p, (uint32_t)v);
    put_le32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t get_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get_le64(const unsigned char *p)
{
    return (uint64_t)get_le32(p) | ((uint64_t)get_le32(p + 4) << 32);
}

void import_encode_timed_header(unsigned char out[IMPORT_TIMED_HEADER_SIZE], uint64_t count)
{
    memset(out, 0, IMPORT_TIMED_HEADER_SIZE);
    memcpy(out, IMPORT_TIMED_MAGIC, 8);
    put_le32(out + 8, IMPORT_TIMED_VERSION);
    put_le32(out + 12, IMPORT_TIMED_RECORD_SIZE);
    put_le64(out + 16, count);
    put_le32(out + 24, (uint32_t)crc32(0, out, 24u));
    /* bytes 28..35 stay zero (36-byte header makes 36 + 16*N ≡ 4 mod 8) */
}

int import_decode_timed_header(const unsigned char in[IMPORT_TIMED_HEADER_SIZE], uint64_t *count_out)
{
    if (memcmp(in, IMPORT_TIMED_MAGIC, 8) != 0)
        return -1;
    if (get_le32(in + 8) != IMPORT_TIMED_VERSION || get_le32(in + 12) != IMPORT_TIMED_RECORD_SIZE ||
        get_le64(in + 28) != 0u)
        return -1;
    if (get_le32(in + 24) != (uint32_t)crc32(0, in, 24u))
        return -1;
    if (count_out != NULL)
        *count_out = get_le64(in + 16);
    return 0;
}

/* A row's place and time, and in f[VALUES..] the fields of its values. */
static enum import_result read_row(char *line, size_t length, char delim, const struct plan *p, struct field f[FIELDS], uint64_t *code, int64_t *ts)
{
    if (length > 0 && line[length - 1] == '\r')
        line[--length] = '\0';
    if (length == 0)
        return IMPORT_BLANK;
    f[LON].text = f[LAT].text = f[TIME].text = NULL;
    /* Locate all column spans BEFORE writing any NUL delimiters into `line`. */
    if (find_fields(line, length, delim, p, f) != 0 || f[LON].text == NULL || f[LAT].text == NULL)
        return IMPORT_MALFORMED;

    /* End each numeric field so strtod can't read on into the delimiter (with --delim x, "0x10" is hex). */
    double lon, lat;
    int64_t parsed_ts = 0;
    f[LON].text[f[LON].size] = '\0';
    f[LAT].text[f[LAT].size] = '\0';
    if (import_parse_number(f[LON].text, f[LON].size, &lon) != 0 || import_parse_number(f[LAT].text, f[LAT].size, &lat) != 0)
        return IMPORT_MALFORMED;
    if (f[TIME].text != NULL && import_parse_timestamp(f[TIME].text, f[TIME].size, &parsed_ts) != 0)
        return IMPORT_MALFORMED;

    enum import_result res = import_point(lon, lat, code);
    if (res == IMPORT_POINT && ts != NULL)
        *ts = parsed_ts;
    return res;
}

enum import_result import_row_timed(char *line, size_t length, const struct import_options *options, uint64_t *code,
                                    int64_t *ts)
{
    const struct plan p = make_plan(options, NULL);
    struct field f[FIELDS];
    return read_row(line, length, options->delim, &p, f, code, ts);
}

enum import_result import_row(char *line, size_t length, const struct import_options *options, uint64_t *code)
{
    return import_row_timed(line, length, options, code, NULL);
}

/* A category's name, as it is in the field. Returns its size, or 0: it can't be one. */
static size_t read_name(const struct field *f, char out[COLUMN_TEXT])
{
    size_t n = 0u;
    for (size_t i = 0u; i < f->size; i++) {
        if (n == COLUMN_TEXT)
            return 0u;
        out[n++] = f->text[i];
        i += f->quoted && f->text[i] == '"'; /* the other one of a pair */
    }
    return text_is_plain(out, n) ? n : 0u;
}

/* Takes the number of column i's value into those of all columns, and counts how it came about. */
static void keep_value(struct import_values *v, uint32_t i, uint32_t number, enum column_fit how, uint64_t *all)
{
    v->counts[i].none += how == COLUMN_NONE;
    v->counts[i].outside += how == COLUMN_OUTSIDE;
    v->counts[i].unreadable += how == COLUMN_UNREADABLE;
    v->counts[i].rounded += how == COLUMN_ROUNDED;
    *all |= (uint64_t)number << v->columns.c[i].shift;
}

static void keep_time(struct import_values *v, const struct import_counts *before, int64_t ts)
{
    v->first = before->imported == 0u || ts < v->first ? ts : v->first;
    v->last = before->imported == 0u || ts > v->last ? ts : v->last;
}

/* The numbers that stand for the values of a point. Returns 0, or -1: a category has too many names, or no memory. */
static int read_values(struct import_values *v, const struct field *f, uint64_t *out)
{
    *out = 0u;
    for (uint32_t i = 0u; i < v->columns.n; i++, f++) {
        const struct column *const c = &v->columns.c[i];
        enum column_fit how = COLUMN_NONE;
        uint32_t number = 0u;
        if (!c->category) {
            number = column_from_text(c, f->text, f->size, &how);
        } else if (f->size != 0u) {
            char name[COLUMN_TEXT];
            const size_t size = read_name(f, name);
            how = size != 0u ? COLUMN_EXACT : COLUMN_UNREADABLE;
            number = size != 0u ? names_number(&v->names[i], name, size) : 0u;
            if (size != 0u && number == 0u)
                errno = ENOMEM;
            if (number > c->most)
                v->full = c;
            if ((size != 0u && number == 0u) || number > c->most)
                return -1;
        }
        keep_value(v, i, number, how, out);
    }
    return 0;
}

void import_values_end(struct import_values *v)
{
    for (uint32_t i = 0u; i < v->columns.n; i++) {
        v->columns.c[i].names = v->names[i].count;
        v->columns.c[i].name_at = v->names[i].at;
    }
}

void import_values_free(struct import_values *v)
{
    for (uint32_t i = 0u; i < COLUMNS_MOST; i++)
        names_free(&v->names[i]);
    memset(v, 0, sizeof *v);
}

struct line_reader {
    FILE *in;
    char *buf; /* READ_SIZE + 1 bytes: room for a '\0' after the last line */
    size_t start, end;
    int eof;
    size_t max_line; /* IMPORT_MAX_LINE, or IMPORT_MAX_POLYLINE_LINE: less than READ_SIZE */
};

enum { LINE_OK, LINE_TOO_LONG, LINE_END, LINE_ERROR };

/* Next line, '\0'-terminated in place of its '\n'. A last line without '\n' still counts.
 * A line longer than r->max_line is read to its end and reported as LINE_TOO_LONG. */
static int next_line(struct line_reader *r, char **line, size_t *length)
{
    int too_long = 0;
    for (;;) {
        char *data = r->buf + r->start;
        size_t available = r->end - r->start;
        char *newline = memchr(data, '\n', available);
        if (newline != NULL || (r->eof && available > 0)) {
            size_t n = newline != NULL ? (size_t)(newline - data) : available;
            data[n] = '\0';
            r->start += n + (newline != NULL);
            if (too_long || n > r->max_line)
                return LINE_TOO_LONG;
            *line = data;
            *length = n;
            return LINE_OK;
        }
        if (r->eof)
            return too_long ? LINE_TOO_LONG : LINE_END;
        if (available > r->max_line) {
            too_long = 1; /* drop what we have, keep looking for the end of this line */
            r->end = 0;
        } else {
            memmove(r->buf, data, available);
            r->end = available;
        }
        r->start = 0;
        size_t got = sys_fread(r->buf + r->end, 1, READ_SIZE - r->end, r->in);
        if (got == 0) {
            if (sys_ferror(r->in))
                return LINE_ERROR;
            r->eof = 1;
        }
        r->end += got;
    }
}

/* What a point is in the file: its code, and with a time also this, and with values also these. */
struct point {
    unsigned n;
    uint64_t number[3];
};

static int write_point(FILE *out, const struct point *p)
{
    unsigned char bytes[sizeof p->number];
    const size_t size = p->n * sizeof *p->number;
    for (unsigned i = 0u; i < p->n; i++)
        put_le64(bytes + 8u * i, p->number[i]);
    return sys_fwrite(bytes, 1, size, out) == size ? 0 : -1;
}

/* Counts one classified row or point, and writes a kept point. Returns 0, or -1 on a write error. */
static int take(enum import_result result, const struct point *p, FILE *out, struct import_counts *counts)
{
    switch (result) {
    case IMPORT_POINT:
        if (write_point(out, p) != 0)
            return -1;
        counts->imported++;
        break;
    case IMPORT_ZERO:
        counts->skipped_zero++;
        break;
    case IMPORT_OUT_OF_RANGE:
        counts->skipped_out_of_range++;
        break;
    case IMPORT_MALFORMED:
        counts->skipped_malformed++;
        break;
    case IMPORT_BLANK:
        break;
    }
    return 0;
}

/* A polyline row (not blank): malformed unless its column is a whole pair list (and time_col valid
 * when configured); then every pair is a point. lonlat has room for IMPORT_MAX_PAIRS pairs. */
static int polyline_row(const char *line, size_t length, const struct import_options *options, double *lonlat,
                        FILE *out, struct import_counts *counts)
{
    const char *field;
    size_t field_length;
    long pairs = -1;
    int64_t ts = 0;
    struct point p = {.n = options->time_col != 0 ? 2u : 1u};
    if (options->time_col != 0) {
        const char *tfield = NULL;
        size_t tlen = 0;
        if (import_csv_column(line, length, options->delim, options->time_col, &tfield, &tlen) != 0 ||
            import_parse_timestamp(tfield, tlen, &ts) != 0)
            return take(IMPORT_MALFORMED, &p, out, counts);
        p.number[1] = (uint64_t)ts;
    }
    if (import_csv_column(line, length, options->delim, options->polyline_col, &field, &field_length) == 0)
        pairs = import_parse_polyline(field, field_length, lonlat, IMPORT_MAX_PAIRS);
    if (pairs < 0)
        return take(IMPORT_MALFORMED, &p, out, counts);
    for (long k = 0; k < pairs; k++) {
        counts->points++;
        enum import_result result = import_point(lonlat[2 * k], lonlat[2 * k + 1], &p.number[0]); /* sets it first */
        if (take(result, &p, out, counts) != 0)
            return -1;
    }
    return 0;
}

/* The next "<trkpt" followed by a space, '/' or '>' in s[i..n), or n (a "<trkpt" in the last 6 bytes isn't known yet). */
static size_t next_trkpt(const char *s, size_t i, size_t n)
{
    while (i + GPX_TAG_LENGTH < n) {
        const char *lt = memchr(s + i, '<', n - i - GPX_TAG_LENGTH);
        if (lt == NULL)
            return n;
        i = (size_t)(lt - s);
        char after = s[i + GPX_TAG_LENGTH];
        if (memcmp(s + i, GPX_TAG, GPX_TAG_LENGTH) == 0 && (xml_space(after) || after == '/' || after == '>'))
            return i;
        i++;
    }
    return n;
}

/* Where the tag ends in s[i..n): its closing '>' (the first outside a quoted value: '>' is allowed inside one), a '<'
 * or a NUL (never in a tag, even quoted: the tag is broken, and a stray quote can't hide the tags after it), or NULL. */
static const char *tag_end(const char *s, size_t i, size_t n)
{
    char quote = 0;
    for (; i < n; i++) {
        if (s[i] == '<' || s[i] == '\0') {
            return s + i;
        } else if (quote != 0) {
            if (s[i] == quote)
                quote = 0;
        } else if (s[i] == '"' || s[i] == '\'') {
            quote = s[i];
        } else if (s[i] == '>') {
            return s + i;
        }
    }
    return NULL;
}

/* GPX: the stream is read in chunks, not lines (a tag may span lines, and a line hold many tags). Every <trkpt start
 * tag is a row; one with no '>' within IMPORT_MAX_GPX_TAG bytes (or before the end) is malformed. */
static int gpx_stream(FILE *in, FILE *out, struct import_counts *counts)
{
    char *buf = sys_malloc(READ_SIZE);
    if (buf == NULL)
        return -1;
    size_t start = 0, end = 0;
    int eof = 0, status = 0;
    for (;;) {
        size_t at = next_trkpt(buf, start, end);
        if (at < end) {
            size_t room = end - at < IMPORT_MAX_GPX_TAG ? end - at : IMPORT_MAX_GPX_TAG;
            const char *gt = tag_end(buf, at + GPX_TAG_LENGTH, at + room);
            if (gt != NULL || end - at >= IMPORT_MAX_GPX_TAG || eof) {
                struct point p = {.n = 1u};
                enum import_result result = IMPORT_MALFORMED; /* too long, broken by a '<', or cut off by the end */
                if (gt != NULL && *gt == '>')
                    result = import_gpx_point(buf + at + GPX_TAG_LENGTH, (size_t)(gt - buf) - at - GPX_TAG_LENGTH, &p.number[0]);
                counts->rows++;
                if (take(result, &p, out, counts) != 0) {
                    status = -1;
                    break;
                }
                start = gt != NULL && *gt == '>' ? (size_t)(gt - buf) + 1 : at + GPX_TAG_LENGTH;
                continue;
            }
        }
        if (eof)
            break;
        /* Keep what may still be a tag: from a "<trkpt" waiting for its '>', else the last 6 bytes. */
        size_t keep = at < end ? at : (end - start > GPX_TAG_LENGTH ? end - GPX_TAG_LENGTH : start);
        memmove(buf, buf + keep, end - keep);
        end -= keep;
        start = 0;
        size_t got = sys_fread(buf + end, 1, READ_SIZE - end, in);
        if (got == 0) {
            if (sys_ferror(in)) {
                status = -1;
                break;
            }
            eof = 1;
        }
        end += got;
    }
    free(buf);
    return status;
}

static double get_le_f64(const unsigned char *p)
{
    uint64_t bits = get_le64(p);
    double v;
    memcpy(&v, &bits, sizeof v);
    return v;
}

static int64_t get_le_i64(const unsigned char *p)
{
    uint64_t bits = get_le64(p);
    int64_t v;
    memcpy(&v, &bits, sizeof v);
    return v;
}

enum import_result import_raw_record(const unsigned char *rec, unsigned raw_bytes, uint64_t *code, int64_t *ts)
{
    if (rec == NULL || code == NULL || (raw_bytes != 16u && raw_bytes != 24u))
        return IMPORT_MALFORMED;
    double lon = get_le_f64(rec);
    double lat = get_le_f64(rec + 8u);
    if (!isfinite(lon) || !isfinite(lat))
        return IMPORT_MALFORMED;
    int64_t parsed_ts = 0;
    if (raw_bytes == 24u) {
        parsed_ts = get_le_i64(rec + 16u);
        if (parsed_ts < IMPORT_TIME_MIN || parsed_ts > IMPORT_TIME_MAX)
            return IMPORT_MALFORMED;
    }
    enum import_result res = import_point(lon, lat, code);
    if (res == IMPORT_POINT && raw_bytes == 24u && ts != NULL)
        *ts = parsed_ts;
    return res;
}

/* The same as read_values() for a raw record: each value is a double, and for a category the number of its name. */
static uint64_t read_doubles(struct import_values *v, const unsigned char *rec)
{
    uint64_t all = 0u;
    for (uint32_t i = 0u; i < v->columns.n; i++) {
        enum column_fit how = COLUMN_NONE;
        const uint32_t number = column_from_double(&v->columns.c[i], get_le_f64(rec + 8u * (v->col[i] - 1u)), &how);
        v->highest[i] = number > v->highest[i] ? number : v->highest[i];
        keep_value(v, i, number, how, &all);
    }
    return all;
}

#define RAW_OUT_BUF 65536u

static int raw_stream(FILE *in, FILE *out, unsigned raw_bytes, struct import_values *values, struct import_counts *counts, struct import_diag *diag)
{
    if (raw_bytes < 16u || raw_bytes % 8u != 0u || (raw_bytes > 24u && values == NULL))
        return -1;
    unsigned char *buf = sys_malloc(READ_SIZE);
    unsigned char *obuf = sys_malloc(RAW_OUT_BUF);
    if (buf == NULL || obuf == NULL) {
        free(buf);
        free(obuf);
        return -1;
    }
    int has_time = (raw_bytes >= 24u);
    size_t out_rec = values != NULL ? PTS_RECORD : has_time ? IMPORT_TIMED_RECORD_SIZE : 8u;
    size_t carry = 0u, oused = 0u;
    uint64_t file_rec = 0u;
    int status = 0;

    for (;;) {
        size_t want = READ_SIZE - carry;
        size_t got = sys_fread(buf + carry, 1u, want, in);
        if (got < want && sys_ferror(in)) {
            status = -1;
            break;
        }
        size_t avail = carry + got;
        size_t nrec = avail / raw_bytes;
        for (size_t i = 0u; i < nrec; i++) {
            uint64_t code = 0u;
            int64_t ts = 0;
            const unsigned char *const rec = buf + i * raw_bytes;
            enum import_result res = import_raw_record(rec, has_time ? 24u : 16u, &code, &ts);
            file_rec++;
            counts->rows++;
            if (res == IMPORT_POINT) {
                put_le64(obuf + oused, code);
                if (has_time)
                    put_le64(obuf + oused + 8u, (uint64_t)ts);
                if (values != NULL) {
                    put_le64(obuf + oused + 16u, read_doubles(values, rec));
                    keep_time(values, counts, ts);
                }
                oused += out_rec;
                counts->imported++;
                if (oused + out_rec > RAW_OUT_BUF) {
                    if (sys_fwrite(obuf, 1u, oused, out) != oused) {
                        status = -1;
                        break;
                    }
                    oused = 0u;
                }
            } else if (res == IMPORT_ZERO) {
                counts->skipped_zero++;
            } else if (res == IMPORT_OUT_OF_RANGE) {
                counts->skipped_out_of_range++;
            } else {
                counts->skipped_malformed++;
                if (diag != NULL && diag->first_malformed_line == 0u)
                    diag->first_malformed_line = file_rec;
            }
            if (diag != NULL && diag->on_progress != NULL && (counts->rows & 0xFFFFu) == 0u)
                diag->on_progress(counts->rows, counts->imported, diag->progress_ctx);
        }
        if (status != 0)
            break;
        carry = avail - nrec * raw_bytes;
        if (got == 0u) {
            if (carry > 0u) {
                file_rec++;
                counts->rows++;
                counts->skipped_malformed++;
                if (diag != NULL && diag->first_malformed_line == 0u)
                    diag->first_malformed_line = file_rec;
            }
            if (oused > 0u && sys_fwrite(obuf, 1u, oused, out) != oused)
                status = -1;
            break;
        }
        if (carry > 0u)
            memmove(buf, buf + nrec * raw_bytes, carry);
    }
    free(obuf);
    free(buf);
    return status;
}

int import_read_names(FILE *in, struct import_values *v, char *why, size_t size)
{
    struct line_reader reader = {in, sys_malloc(READ_SIZE + 1), 0, 0, 0, COLUMN_TEXT + 1u}; /* 1: for a \r */
    uint32_t i = 0u; /* the column whose names are coming */
    int got = reader.buf != NULL ? LINE_OK : LINE_ERROR;
    why[0] = '\0';
    for (unsigned long number = 1u; got < LINE_END && why[0] == '\0'; number++) {
        char *line = NULL;
        size_t length = 0u;
        got = next_line(&reader, &line, &length);
        length -= (size_t)(got == LINE_OK && length != 0u && line[length - 1u] == '\r');
        while (i < v->columns.n && !v->columns.c[i].category)
            i++;
        if (got >= LINE_END)
            break;
        if (got == LINE_OK && length == 0u) {
            i++;
            continue;
        }
        const uint32_t before = i < v->columns.n ? v->names[i].count : 0u;
        if (i >= v->columns.n)
            snprintf(why, size, "line %lu: there is no --category for this name", number);
        else if (got == LINE_TOO_LONG || length > COLUMN_TEXT || !text_is_plain(line, length))
            snprintf(why, size, "line %lu: want a name of 1 to %u bytes of UTF-8 without control characters", number, COLUMN_TEXT);
        else if (before == v->columns.c[i].most)
            snprintf(why, size, "line %lu: column %s has more than %u names: --category NAME=COLUMN:MOST allows up to %u", number, v->columns.c[i].name, (unsigned)before, COLUMN_NAMES);
        else if (names_number(&v->names[i], line, length) == 0u)
            got = LINE_ERROR;
        else if (v->names[i].count == before)
            snprintf(why, size, "line %lu: column %s has this name already", number, v->columns.c[i].name);
    }
    if (got == LINE_ERROR)
        snprintf(why, size, "%s", strerror(reader.buf == NULL || !sys_ferror(in) ? ENOMEM : errno != 0 ? errno : EIO));
    for (uint32_t k = 0u; k < v->columns.n && why[0] == '\0'; k++) {
        if (v->columns.c[k].category && v->highest[k] > v->names[k].count)
            snprintf(why, size, "column %s has %u names, and a record the number %u", v->columns.c[k].name, (unsigned)v->names[k].count, (unsigned)v->highest[k]);
    }
    free(reader.buf);
    return why[0] == '\0' ? 0 : -1;
}

int import_stream(FILE *in, FILE *out, const struct import_options *options, struct import_counts *counts)
{
    return import_stream_diag(in, out, options, counts, NULL);
}

int import_stream_diag(FILE *in, FILE *out, const struct import_options *options, struct import_counts *counts,
                       struct import_diag *diag)
{
    return import_stream_values(in, out, options, NULL, counts, diag);
}

int import_stream_values(FILE *in, FILE *out, const struct import_options *options, struct import_values *values, struct import_counts *counts,
                         struct import_diag *diag)
{
    if (options->raw_bytes != 0u)
        return raw_stream(in, out, options->raw_bytes, values, counts, diag);
    if (options->gpx)
        return gpx_stream(in, out, counts);
    int polyline = options->polyline_col != 0;
    struct line_reader reader = {in, sys_malloc(READ_SIZE + 1), 0, 0, 0,
                                 polyline ? IMPORT_MAX_POLYLINE_LINE : IMPORT_MAX_LINE};
    double *lonlat = polyline ? sys_malloc(2 * IMPORT_MAX_PAIRS * sizeof *lonlat) : NULL;
    int status = 0;
    if (reader.buf == NULL || (polyline && lonlat == NULL)) {
        status = -1;
        goto done;
    }

    const struct plan plan = make_plan(options, values);
    struct field fields[FIELDS];
    struct point p = {.n = values != NULL ? 3u : options->time_col != 0 ? 2u : 1u};
    unsigned long line_number = 0;
    char *line = NULL;
    size_t length = 0;
    for (;;) {
        int got = next_line(&reader, &line, &length);
        if (got == LINE_END)
            break;
        if (got == LINE_ERROR) {
            status = -1;
            break;
        }
        if (++line_number <= options->skip)
            continue;

        uint64_t mal_before = counts->skipped_malformed;
        if (got == LINE_TOO_LONG) {
            counts->rows++;
            status = take(IMPORT_MALFORMED, &p, out, counts);
        } else if (polyline) {
            if (length > 0 && line[length - 1] == '\r') /* one '\r', as import_row */
                line[--length] = '\0';
            if (length == 0)
                continue; /* blank: not a row */
            counts->rows++;
            status = polyline_row(line, length, options, lonlat, out, counts);
        } else {
            int64_t ts = 0;
            enum import_result result = read_row(line, length, options->delim, &plan, fields, &p.number[0], &ts);
            if (result == IMPORT_BLANK)
                continue;
            counts->rows++;
            p.number[1] = (uint64_t)ts;
            if (values != NULL && result == IMPORT_POINT) {
                status = read_values(values, fields + VALUES, &p.number[2]);
                keep_time(values, counts, ts);
            }
            if (status == 0)
                status = take(result, &p, out, counts);
        }
        if (diag != NULL && diag->first_malformed_line == 0u && counts->skipped_malformed > mal_before)
            diag->first_malformed_line = (uint64_t)line_number;
        if (diag != NULL && diag->on_progress != NULL && (counts->rows & 0xFFFFu) == 0u)
            diag->on_progress(counts->rows, counts->imported, diag->progress_ctx);
        if (status != 0)
            break;
    }
done:
    free(lonlat);
    free(reader.buf);
    return status;
}
