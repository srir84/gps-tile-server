/* rows_in_box.h: for tests, the points in a box one after the other, as /export.csv asks for them: of a file, or of a manifest's segments. */
#ifndef ROWS_IN_BOX_H
#define ROWS_IN_BOX_H

#include "measure.h"

static inline int rows_in_box(const struct tilefile *tf, const struct manifest *m, const struct area_box *box, int has_time, int64_t t0, int64_t t1, int times, uint64_t limit,
                              int (*row)(const struct area_row *row, void *ctx), void *ctx, uint64_t *rows)
{
    const struct measure ask = {.box = box, .has_time = has_time, .t0 = t0, .t1 = t1};
    const struct measure_list list = {.times = times, .limit = limit, .row = row, .ctx = ctx};
    uint64_t n = 0u;
    char why[200];
    return measure_rows(tf, m, &ask, &list, rows != NULL ? rows : &n, why, sizeof why);
}

#endif
