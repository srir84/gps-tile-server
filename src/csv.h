/* csv.h: exported points as the lines of a CSV file, for the server and the browser reader. */
#ifndef CSV_H
#define CSV_H

#include <stddef.h>

#include "area.h"
#include "columns.h"

struct csv_form {
    const struct area_box *box;   /* a point's degrees lie in it, however they are rounded */
    int times;                    /* a line has the point's time, */
    const struct columns *values; /* and these columns, or NULL */
};

/* Writes a point's line, or without `row` the first line, with the columns' names. Returns its size, or 0: that needs more room. */
size_t csv_line(const struct csv_form *form, const struct area_row *row, char *out, size_t room);

#endif
