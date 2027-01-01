/* rows.h: the rows of a dataset's files that answer a question, for the library (step 43): counted along time between any
 * edges, the times that a share of them has reached, and the pieces of a scan that several threads can read. */
#ifndef ROWS_H
#define ROWS_H

#include <stddef.h>
#include <stdint.h>

#include "area.h"
#include "columns.h"
#include "for64.h"
#include "manifest.h"
#include "values.h"
#include "wm.h"

enum rows_place { ROWS_ALL, ROWS_BOX, ROWS_POLYGON };

struct rows_where {
    enum rows_place place;
    struct area_box box;
    struct area_polygon poly;
    uint32_t effort; /* for a polygon: area_poly_grow_limits() */
    int has_time;
    int64_t t0, t1; /* with t0 > t1: no rows */
    const char *values; /* conditions_read(), or NULL: only rows_conditions() looks at it */
    size_t most;    /* intervals, in all files; 0 is ROWS_MAX_INTERVALS (tests set less) */
};
#define ROWS_MAX_INTERVALS 4194304u /* 64 MiB; and quantiles need 72 bytes for each while they look for them */

struct rows_file {
    const struct tilefile *tf;
    const struct columns_map *map; /* the numbers that its names have in a manifest, or NULL: the same */
    uint64_t before;        /* points of the dataset in the files before it */
    struct wm_interval *iv; /* the rows in the place: sorted, none empty */
    size_t n;
    uint64_t rows; /* in iv */
    int seconds;              /* 1: rows_times() has more to say than the bucket */
    struct wm_time_filter in; /* in.active: of them only those in this window count */
};

struct rows_set {
    uint32_t n;
    struct rows_file file[MANIFEST_MAX_FILES];
    int limited;                 /* a polygon: all work for it has one limit, of which this is left */
    struct wm_work_budget left;
};

/* What a question to so many files may cost: a polygon's limits, less the look at its sides. AREA_LIMIT if that is too much. */
enum area_status rows_limits(const struct rows_where *w, uint32_t files, struct area_poly_limits *out);

/* Finds the rows of one file or of a manifest's segments (the other is NULL). On AREA_OK, rows_free() the set; otherwise it is
 * empty, and *why says which limit it was, or is NULL. */
enum area_status rows_find(const struct tilefile *tf, const struct manifest *m, const struct rows_where *w,
                           struct rows_set *out, const char **why);
void rows_free(struct rows_set *s);

/* Which of n > 0 sorted values is the first that at least a share q of them has reached: max(1, ceil(n * (q - 2^-50))), as
 * include/gpstiles.h promises. A double can't hold 0.55, but the next number above it; without the 2^-50 it would be the 56th
 * of 100. DuckDB forgives as much since 2.0.1, and computes exactly in all versions if the share is a decimal. */
uint64_t rows_rank(uint64_t n, double q);

/* These need files with times.
 * counts[i] = the rows with edges[i] <= time < edges[i + 1], for i < edge_count - 1. The edges ascend. */
enum area_status rows_histogram(struct rows_set *s, const int64_t *edges, uint32_t edge_count, uint64_t *counts);
#define ROWS_MAX_SHARES 256u
/* times[i] = the time of the k-th earliest of the *count rows, k = rows_rank(*count, q[i]). */
enum area_status rows_quantiles(struct rows_set *s, const double *q, uint32_t q_count, int64_t *times, uint64_t *count);

/* ---- Scans ---- */

/* Rows of one superblock that are read together, `hits` of them in the time window. */
struct rows_chunk {
    uint64_t at;
    uint16_t n, hits;
    uint32_t file;
};

#define ROWS_PIECE 262144u /* rows of a piece at most, in the time window or not */

struct rows_plan {
    struct rows_set set; /* without its intervals, once the plan is made */
    struct rows_chunk *chunk;
    size_t *piece; /* what a thread takes at a time: chunk[piece[i]] .. chunk[piece[i + 1] - 1], of one file */
    size_t chunks, pieces;
    uint64_t rows; /* the scan gives exactly this many, or with conditions no more */
    struct conditions *where; /* [set.n], or NULL */
};

/* Makes the plan for p->set, which stays the plan's. Call rows_plan_free() also after an error. */
enum area_status rows_make_plan(struct rows_plan *p);
/* Then: only rows whose values meet these conditions, which measure_check() has let through. */
enum area_status rows_conditions(struct rows_plan *p, const char *values);
void rows_plan_free(struct rows_plan *p);

/* The times of all rows of chunks first..end - 1, which are of one piece: at once, because chunk by chunk takes many times as long. Their buckets go to
 * when[0], when[1], ..., and their seconds within them to when[ROWS_PIECE], ... if the file knows them: then when[] has room for twice a piece. With
 * exact == 0 only wm_inside() is right about them, not each number. */
enum area_status rows_times(const struct rows_plan *p, size_t first, size_t end, int exact, uint16_t *when);

/* The rows of one chunk that are in the time window. `when`: their times from rows_times(), or NULL if the file has no window
 * and the times aren't needed. With keys == 0 the points themselves aren't read, and key[] stays empty. */
struct rows_block {
    uint32_t n;
    int keys;
    uint64_t key[FOR64_SUPER];    /* geo_split() */
    uint16_t place[FOR64_SUPER];  /* in the chunk: 0 is its first row */
    uint16_t bucket[FOR64_SUPER], second[FOR64_SUPER]; /* from `when` */
};
enum area_status rows_read(const struct rows_plan *p, size_t chunk, const uint16_t *when, int keys, struct rows_block *out);

/* What a thread keeps of the values that it is reading, for one file at a time. All 0 at first; rows_reader_end(). */
struct rows_reader {
    struct gpt2_cursor *cur; /* NULL: for no file */
    uint32_t file, columns;  /* `read` is for these */
    struct values_ask pass, read;
    unsigned char met[FOR64_SUPER];
};
void rows_reader_end(struct rows_reader *r);
/* met[i] = whether the values of the chunk's row i meet the conditions; *any: whether there is such a row. */
enum area_status rows_meet(struct rows_reader *r, const struct rows_plan *p, size_t chunk, int *any);
/* Then leaves only such rows in the chunk's block. */
void rows_keep(const struct rows_reader *r, struct rows_block *b);
/* value[i] = the numbers of the block's row i in some columns (bit k for the file's columns.c[k]), one beside the other. */
enum area_status rows_values(struct rows_reader *r, const struct rows_plan *p, size_t chunk, uint32_t columns, const struct rows_block *b,
                             uint64_t value[FOR64_SUPER]);
/* out[i] = the number in one of them, as the dataset has it. */
void rows_numbers(const struct rows_file *f, uint32_t column, const uint64_t *value, uint32_t n, uint32_t *out);

#endif
