/* measure.h: what a question wants to know about points and their values (docs/DESIGN.md, 5.11). How many of the points in a box, a polygon or a map tile and in
 * a window of time meet its conditions, and the sum, the least and the largest of a column's numbers: for all of them together, or for each pixel of the tile, each
 * name of a category, or each span of time. Exact, or no answer. */
#ifndef MEASURE_H
#define MEASURE_H

#include <stddef.h>
#include <stdint.h>

#include "area.h"
#include "columns.h"
#include "manifest.h"
#include "values.h"

struct measure {
    /* Where: in a box or in a polygon, and the other one is NULL; or if both are, in a map tile, whose pixels are the groups, row by row. */
    const struct area_box *box;
    const struct area_polygon *poly;
    uint32_t zoom, x, y;
    /* When: with has_time from t0 to t1, both included, as the file knows its points' times. */
    int has_time;
    int64_t t0, t1;
    const char *where; /* conditions_read(), or NULL */
    const char *of;    /* a column of numbers, or NULL */
    /* One of these two, and not for a tile: */
    const char *by; /* a category, or NULL: its names are the groups 1, 2, ..., and the points without one are group 0 */
    /* A group for so many seconds; or 0. The first one begins at t0. Without a window, or if t0 is INT64_MIN, it begins at a multiple of them since 1970, so that days begin at
     * midnight (UTC). */
    uint64_t every;
    uint64_t most;   /* the most work for it, in numbers to look at; 0: MEASURE_MOST; UINT64_MAX: only a polygon has limits */
    uint32_t effort; /* so many times as much, also for a polygon; 0 is 1 */
};

#define MEASURE_GROUPS 65536u             /* at most */
#ifndef MEASURE_MOST
#define MEASURE_MOST (UINT64_C(1) << 35) /* about four seconds of a processor's time */
#endif
#define MEASURE_WRONG (-6)    /* beside enum area_status: the question makes no sense for this dataset */
#define MEASURE_NO_VALUES "the points of this dataset have no values"
#define MEASURE_ONE_KIND "by and every: ask for one of them"

struct measured {
    uint32_t groups;
    struct values_sums sums;      /* [groups]; without `of` only the points. A group without values has least UINT32_MAX and most 0 */
    const struct column *of, *by; /* of the file, or of all segments together; they go when these are closed */
    int64_t begin;                /* of the first span of time */
    uint64_t work;                /* what it took of `most` */
};

/* Asks one file or a manifest's segments (the other is NULL). Returns AREA_OK, and then measured_free() is to be called, or else what is wrong, for MEASURE_WRONG and
 * AREA_LIMIT with the reason in `why`. */
int measure(const struct tilefile *tf, const struct manifest *m, const struct measure *ask, struct measured *out, char *why, size_t size);
void measured_free(struct measured *a);
/* For tests: each question is cut into so many shares; 0 (usual): into more than one if it takes long. */
void measure_set_shares_for_test(unsigned shares);

/* Only whether measure() would refuse the question's columns and conditions: AREA_OK, or MEASURE_WRONG and why, or AREA_NO_MEMORY. */
int measure_check(const struct tilefile *tf, const struct manifest *m, const struct measure *ask, char *why, size_t size);

/* Only how many points it means, for a question about a box or a polygon without `of`, `by` and `every`: without `where`, too, the index answers it. Returns as measure() does. */
int measure_points(const struct tilefile *tf, const struct manifest *m, const struct measure *ask, uint64_t *points, char *why, size_t size);

/* The numbers of a map tile's 65,536 pixels, row by row: how many of the points that the question means lie in each. With `of` these are only the points that have a value, and
 * numbers->sums.sum is what their values add up to, each counted from the column's lowest one on. (Without `where` and `of` any dataset will do.) Returns as measure() does;
 * measured_free() is allowed in any case. */
int measure_tile(const struct tilefile *tf, const struct manifest *m, const struct measure *ask, uint64_t *counts, uint64_t *points, struct measured *numbers, char *why, size_t size);

/* The answer to a question that isn't about a tile, for the dataset `id`, as JSON or as CSV:
 *   {"id":"ships","of":"speed","points":120,"with_value":117,"sum":1234.5,"avg":10.5512821,"least":0.0,"most":22.1}
 *   {"id":"ships","of":"speed","by":"type","groups":[{"name":"Cargo","points":80,...},...,{"name":null,...}]}   only names that points have
 *   {"id":"ships","every":86400,"groups":[{"start":1672531200,"points":5},...]}
 * Without `of` only the points are told. Each number has all its digits, only the average is rounded, to six more than the column has. Returns as measure() does. */
struct text;
int measure_answer(const struct tilefile *tf, const struct manifest *m, const char *id, const struct measure *ask, int csv, struct text *out, char *why, size_t size);
/* What a dataset's description says of its columns (or nothing if cs is NULL): ,"columns":[{"name":"speed","decimals":1,"from":0.0,"to":102.2},{"name":"type","names":70}] */
void measure_columns_json(const struct columns *cs, struct text *out);

/* ---- The points themselves */

struct measure_list {
    int times, values; /* each row has these */
    uint64_t limit;    /* so many rows at most */
    int (*row)(const struct area_row *row, void *ctx); /* gets each one; another number than 0 is the end. Its values are those of measure_columns() */
    void *ctx;
};

/* Gives row() the points in the question's box or polygon, in its window, and that meet its conditions (nothing else of it matters), in the order of their places and at one place
 * of their times. Returns as measure() does; *rows have been given away. A polygon that is too much work is refused before the first row. Nothing else limits the work: ask
 * measure() for the number of points first. After the first row only AREA_IO_ERROR, AREA_DATA_ERROR and AREA_NO_MEMORY can come. */
int measure_rows(const struct tilefile *tf, const struct manifest *m, const struct measure *ask, const struct measure_list *list, uint64_t *rows, char *why, size_t size);

/* The columns of a dataset's points, or NULL: they have no values. */
const struct columns *measure_columns(const struct tilefile *tf, const struct manifest *m);

#endif
