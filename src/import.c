/* import.c: text rows → Z-order codes, declared in import.h (DESIGN §8). */
#include "import.h"

#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "geo.h"
#include "sys.h"

#define NUMBER_CHARS "0123456789+-.eE"
#define READ_SIZE (1u << 20) /* must be larger than IMPORT_MAX_LINE and IMPORT_MAX_POLYLINE_LINE */
_Static_assert(IMPORT_MAX_LINE < READ_SIZE && IMPORT_MAX_POLYLINE_LINE < READ_SIZE, "a row must fit the read buffer");

int import_parse_number(const char *text, size_t length, double *out)
{
    if (length == 0)
        return -1;
    for (size_t i = 0; i < length; i++) {
        if (text[i] == '\0' || strchr(NUMBER_CHARS, text[i]) == NULL)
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
    return c != '\0' && c != '\n' && c != '\r' && strchr(NUMBER_CHARS, c) == NULL;
}

/* Finds column `col` (1-based). Returns 0 and sets *start and *length, or -1 if the line is too short. */
static int find_column(char *line, size_t length, char delim, unsigned col, char **start, size_t *field_length)
{
    char *p = line, *end = line + length;
    for (unsigned i = 1; i < col; i++) {
        p = memchr(p, delim, (size_t)(end - p));
        if (p == NULL)
            return -1;
        p++;
    }
    char *next = memchr(p, delim, (size_t)(end - p));
    *start = p;
    *field_length = (size_t)((next != NULL ? next : end) - p);
    return 0;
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

    /* Format B: ISO-8601 UTC YYYY-MM-DD('T'|' ')HH:MM:SS['.'<1..9 digits>]['Z'] */
    if (length >= 19u && text[4] == '-') {
        if (text[7] != '-' || (text[10] != 'T' && text[10] != ' ') || text[13] != ':' || text[16] != ':')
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
        if (i < length && text[i] == 'Z')
            i++;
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
        int64_t sec = days * 86400 + (int64_t)hour * 3600 + (int64_t)minute * 60 + (int64_t)second;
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

enum import_result import_row_timed(char *line, size_t length, const struct import_options *options, uint64_t *code,
                                    int64_t *ts)
{
    if (length > 0 && line[length - 1] == '\r')
        line[--length] = '\0';
    if (length == 0)
        return IMPORT_BLANK;

    char *lon_text, *lat_text, *time_text = NULL;
    size_t lon_length, lat_length, time_length = 0;
    double lon, lat;
    int64_t parsed_ts = 0;
    /* Locate all column spans BEFORE writing any NUL delimiters into `line`. */
    if (find_column(line, length, options->delim, options->lon_col, &lon_text, &lon_length) != 0 ||
        find_column(line, length, options->delim, options->lat_col, &lat_text, &lat_length) != 0)
        return IMPORT_MALFORMED;
    if (options->time_col != 0 &&
        find_column(line, length, options->delim, options->time_col, &time_text, &time_length) != 0)
        return IMPORT_MALFORMED;

    /* End each numeric field so strtod can't read on into the delimiter (with --delim x, "0x10" is hex). */
    lon_text[lon_length] = '\0';
    lat_text[lat_length] = '\0';
    if (import_parse_number(lon_text, lon_length, &lon) != 0 || import_parse_number(lat_text, lat_length, &lat) != 0)
        return IMPORT_MALFORMED;
    if (options->time_col != 0 && import_parse_timestamp(time_text, time_length, &parsed_ts) != 0)
        return IMPORT_MALFORMED;

    enum import_result res = import_point(lon, lat, code);
    if (res == IMPORT_POINT && ts != NULL)
        *ts = parsed_ts;
    return res;
}

enum import_result import_row(char *line, size_t length, const struct import_options *options, uint64_t *code)
{
    return import_row_timed(line, length, options, code, NULL);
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

static int write_code(FILE *out, uint64_t code)
{
    unsigned char bytes[8];
    put_le64(bytes, code);
    return sys_fwrite(bytes, 1, sizeof bytes, out) == sizeof bytes ? 0 : -1;
}

static int write_timed_record(FILE *out, uint64_t code, int64_t ts)
{
    unsigned char bytes[16];
    put_le64(bytes, code);
    put_le64(bytes + 8, (uint64_t)ts);
    return sys_fwrite(bytes, 1, sizeof bytes, out) == sizeof bytes ? 0 : -1;
}

/* Counts one classified row or point, and writes a kept point. Returns 0, or -1 on a write error. */
static int take(enum import_result result, uint64_t code, int has_time, int64_t ts, FILE *out,
                struct import_counts *counts)
{
    switch (result) {
    case IMPORT_POINT:
        if (has_time ? write_timed_record(out, code, ts) != 0 : write_code(out, code) != 0)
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
    int has_time = options->time_col != 0;
    if (has_time) {
        const char *tfield = NULL;
        size_t tlen = 0;
        if (import_csv_column(line, length, options->delim, options->time_col, &tfield, &tlen) != 0 ||
            import_parse_timestamp(tfield, tlen, &ts) != 0)
            return take(IMPORT_MALFORMED, 0, has_time, 0, out, counts);
    }
    if (import_csv_column(line, length, options->delim, options->polyline_col, &field, &field_length) == 0)
        pairs = import_parse_polyline(field, field_length, lonlat, IMPORT_MAX_PAIRS);
    if (pairs < 0)
        return take(IMPORT_MALFORMED, 0, has_time, 0, out, counts);
    for (long k = 0; k < pairs; k++) {
        uint64_t code = 0;
        counts->points++;
        enum import_result result = import_point(lonlat[2 * k], lonlat[2 * k + 1], &code); /* sets code first */
        if (take(result, code, has_time, ts, out, counts) != 0)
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
                uint64_t code = 0;
                enum import_result result = IMPORT_MALFORMED; /* too long, broken by a '<', or cut off by the end */
                if (gt != NULL && *gt == '>')
                    result = import_gpx_point(buf + at + GPX_TAG_LENGTH, (size_t)(gt - buf) - at - GPX_TAG_LENGTH, &code);
                counts->rows++;
                if (take(result, code, 0, 0, out, counts) != 0) {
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

int import_stream(FILE *in, FILE *out, const struct import_options *options, struct import_counts *counts)
{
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

    unsigned long line_number = 0;
    char *line;
    size_t length;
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

        if (got == LINE_TOO_LONG) {
            counts->rows++;
            status = take(IMPORT_MALFORMED, 0, options->time_col != 0, 0, out, counts);
        } else if (polyline) {
            if (length > 0 && line[length - 1] == '\r') /* one '\r', as import_row */
                line[--length] = '\0';
            if (length == 0)
                continue; /* blank: not a row */
            counts->rows++;
            status = polyline_row(line, length, options, lonlat, out, counts);
        } else {
            uint64_t code = 0;
            int64_t ts = 0;
            enum import_result result = import_row_timed(line, length, options, &code, &ts);
            if (result == IMPORT_BLANK)
                continue;
            counts->rows++;
            status = take(result, code, options->time_col != 0, ts, out, counts);
        }
        if (status != 0)
            break;
    }
done:
    free(lonlat);
    free(reader.buf);
    return status;
}
