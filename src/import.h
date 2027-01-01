/* import.h: reads text rows (CSV, TSV, ...) into Z-order codes and counts what it skips (DESIGN §8).
 * A row is one line. Its longitude and latitude are two columns, found by number; or (--polyline) one column holds a
 * list of [lon,lat] pairs, each one a point; or (--gpx) a row is a GPX <trkpt> start tag, its lat and lon attributes. */
#ifndef IMPORT_H
#define IMPORT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "columns.h"
#include "names.h"

#define IMPORT_MAX_LINE 65536             /* longer lines are counted as malformed (bounded memory) */
#define IMPORT_MAX_POLYLINE_LINE 1000000   /* the same for a polyline row (one trip): Porto's longest is 84,640 */
#define IMPORT_MAX_PAIRS (IMPORT_MAX_POLYLINE_LINE / 5 + 1) /* "[0,0]" is the shortest pair */
#define IMPORT_MAX_GPX_TAG 4096 /* a <trkpt ...> start tag longer than this is malformed (bounded memory) */
#define IMPORT_TIME_MIN (-INT64_C(62135596800)) /* 0001-01-01T00:00:00Z */
#define IMPORT_TIME_MAX INT64_C(253402300799)   /* 9999-12-31T23:59:59Z */
#define IMPORT_TIMED_MAGIC "GPSTPTT\0"          /* 8-byte magic for timed intermediate .pts */
#define IMPORT_TIMED_VERSION 1u
#define IMPORT_TIMED_HEADER_SIZE 36u            /* 36 + 16*N ≡ 4 (mod 8): disjoint from untimed 8*N */
#define IMPORT_TIMED_RECORD_SIZE 16u

struct import_options {
    unsigned lon_col, lat_col; /* 1-based column numbers (0 with polyline_col) */
    char delim;                /* never a character that can appear in a number, nor '"', '[' or ']' with polyline_col */
    unsigned long skip;        /* header lines to skip at the start of each file */
    unsigned polyline_col;     /* 0, or the 1-based column (CSV, maybe quoted) holding [[lon,lat],...] */
    int gpx;                   /* 1: the input is GPX (XML), not rows of columns */
    unsigned time_col;         /* 0, or 1-based timestamp column (Unix seconds or ISO-8601 UTC) */
    unsigned raw_bytes;        /* 0, or raw binary LE record width: 16 (f64 lon, f64 lat), 24 (+ i64 ts) or, with values, more fields of 8 bytes behind them */
};

/* The values that the points of a row of columns get, too, and what came of them. */
struct import_values {
    struct columns columns;        /* laid out (columns_lay_out); a category's names are in names[] until import_values_end() */
    unsigned col[COLUMNS_MOST];    /* the row's column of each, or the raw record's field, from 1 on */
    struct names names[COLUMNS_MOST];
    uint32_t highest[COLUMNS_MOST]; /* the highest number of a name that a raw record had */
    struct import_value_counts {
        uint64_t none;       /* points whose field is empty, */
        uint64_t outside;    /* outside of the column's range, */
        uint64_t unreadable; /* or no number, or no name: they have no value there */
        uint64_t rounded;    /* and points whose value has more decimals than the column */
    } counts[COLUMNS_MOST];
    int64_t first, last;       /* times of the earliest and the latest point */
    const struct column *full; /* the category with more names than it may have, for which import_stream_values() stopped */
};
/* Raw records have only the numbers of the categories' names. Here come the names: a line for each one, and an empty line behind each category's last. Returns 0, or
 * -1 and why. */
int import_read_names(FILE *in, struct import_values *v, char *why, size_t size);
/* Gives the columns the names that came. They point into *v, which keeps them until import_values_free(). */
void import_values_end(struct import_values *v);
void import_values_free(struct import_values *v);

struct import_counts {
    uint64_t rows; /* every line except blank and skipped header lines */
    uint64_t imported;
    uint64_t skipped_zero;         /* exactly (0, 0): a GPS with no fix */
    uint64_t skipped_out_of_range; /* outside geo_valid_lon / geo_valid_lat */
    uint64_t skipped_malformed;    /* rows: missing column, not a plain decimal (or not a pair list), or too long */
    uint64_t points;               /* polyline rows only: the pairs of the well-formed rows (imported + zero + out of range) */
};

enum import_result { IMPORT_BLANK, IMPORT_POINT, IMPORT_ZERO, IMPORT_OUT_OF_RANGE, IMPORT_MALFORMED };

/* Parses a plain decimal (sign, digits, point, exponent) of exactly `length` bytes. Anything
 * else fails, including "nan", "inf", hex and spaces. text[length] must be '\0'.
 * Returns 0 if ok; *out may be ±infinity. */
int import_parse_number(const char *text, size_t length, double *out);

/* 1 if c can separate columns: not part of a number, not a line ending, not '\0'. */
int import_delim_ok(char c);

/* Classifies a place: IMPORT_ZERO, IMPORT_OUT_OF_RANGE, or IMPORT_POINT with *code set. */
enum import_result import_point(double lon, double lat, uint64_t *code);

/* Finds column `col` (1-based) of a CSV line where a field may be quoted ("...", with "" for a quote inside): sets
 * *start and *field_length to the field without its quotes. Returns 0, or -1 if the line has fewer columns, or a
 * quote anywhere in it isn't closed or is followed by anything but the delimiter. */
int import_csv_column(const char *line, size_t length, char delim, unsigned col, const char **start,
                      size_t *field_length);

/* Reads a whole list "[[lon,lat],[lon,lat],...]" (spaces and tabs allowed between its parts; numbers as
 * import_parse_number, at most 63 characters) into lonlat, 2 values a pair, room for max_pairs pairs. Returns the
 * number of pairs (0 for "[]"), or -1 if the text isn't exactly such a list or has more pairs. */
long import_parse_polyline(const char *text, size_t length, double *lonlat, size_t max_pairs);

/* One GPX <trkpt> start tag's attributes, text[0..n) (what follows "<trkpt" up to its '>'; a trailing '/' is
 * allowed): IMPORT_MALFORMED unless lat and lon are each name="number" or name='number' (spaces around '=' allowed,
 * numbers as import_parse_number, at most 63 characters, each name once); else its place's class and *code. */
enum import_result import_gpx_point(const char *text, size_t n, uint64_t *code);

/* Parses a timestamp in Unix epoch seconds (signed int/decimal, negative fractional floored) or
 * ISO-8601 / RFC-3339 (YYYY-MM-DD[Tt ]HH:MM:SS[.frac][Zz|[+-]HH[:MM]|HHMM]) converted to UTC in
 * [IMPORT_TIME_MIN, IMPORT_TIME_MAX]. Locale/TZ-independent. Returns 0 if ok, -1 otherwise. */
int import_parse_timestamp(const char *text, size_t length, int64_t *out);

/* Resolves a header column name (case-insensitive, BOM/quote/space-trimmed) in a header line.
 * Returns 1..10000 on unique match, 0 if not found, or -1 on malformed quotes or duplicate match. */
int import_find_header_col(const char *line, size_t length, char delim, const char *name);

struct import_diag {
    uint64_t first_malformed_line; /* 0 if none, else 1-based line number of first malformed row */
    void (*on_progress)(uint64_t rows, uint64_t imported, void *ctx);
    void *progress_ctx;
};

/* Encodes/decodes the 36-byte timed .pts header (magic "GPSTPTT\0", version 1, record_size 16,
 * count, header CRC-32, 8 zero reserved bytes; total size ≡ 4 mod 8, disjoint from untimed 8*N).
 * Decode returns 0 on valid timed header, -1 otherwise. */
void import_encode_timed_header(unsigned char out[IMPORT_TIMED_HEADER_SIZE], uint64_t count);
int import_decode_timed_header(const unsigned char in[IMPORT_TIMED_HEADER_SIZE], uint64_t *count_out);

/* Classifies one line (without its '\n'; a trailing '\r' is ignored) and, for IMPORT_POINT,
 * sets *code (and *ts when options->time_col != 0 and ts != NULL). line[length] must be '\0'.
 * The line may be changed. */
enum import_result import_row_timed(char *line, size_t length, const struct import_options *options, uint64_t *code,
                                    int64_t *ts);
enum import_result import_row(char *line, size_t length, const struct import_options *options, uint64_t *code);

/* Decodes and classifies one headerless little-endian raw record: 16 bytes (f64 lon, f64 lat) or
 * 24 bytes (f64 lon, f64 lat, i64 ts). NaN, ±Inf, or ts outside [IMPORT_TIME_MIN, IMPORT_TIME_MAX]
 * return IMPORT_MALFORMED; (0,0)/(-0,0) returns IMPORT_ZERO; out-of-range coords return
 * IMPORT_OUT_OF_RANGE; valid points return IMPORT_POINT with *code (and *ts when raw_bytes == 24). */
enum import_result import_raw_record(const unsigned char *rec, unsigned raw_bytes, uint64_t *code, int64_t *ts);

/* Reads every line of `in`, adds to *counts, and appends each point to `out` as 8 little-endian bytes
 * (untimed) or 16 little-endian bytes {code, ts} (when options->time_col != 0 or options->raw_bytes == 24;
 * caller writes and backpatches the 36-byte timed header). Returns 0, or -1 on a read or write error. */
int import_stream(FILE *in, FILE *out, const struct import_options *options, struct import_counts *counts);
int import_stream_diag(FILE *in, FILE *out, const struct import_options *options, struct import_counts *counts,
                       struct import_diag *diag);
/* The same for rows of columns with values, if `values` isn't NULL: a point is then 24 bytes, its values the last 8 (pts.h). Also -1 if a category
 * has too many names (values->full), or without memory (errno). */
int import_stream_values(FILE *in, FILE *out, const struct import_options *options, struct import_values *values, struct import_counts *counts,
                         struct import_diag *diag);

#endif
