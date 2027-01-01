/* listing.h: lists points one after the other in the order of their places, and at one place of their times: from one file, or from several whose points belong
 * together, like a manifest's segments. */
#ifndef LISTING_H
#define LISTING_H

#include <stdint.h>

#include "area.h"
#include "columns.h"
#include "tilefile.h"
#include "wm.h"

/* A file, and which of its points. */
struct listing_file {
    const struct tilefile *tf;
    struct wm_interval *iv; /* these, all of them in the place asked for; or NULL: look for those in the listing's box */
    uint64_t *counts;       /* so many points of each interval are in the window; or NULL */
    uint32_t n;             /* intervals */
    struct wm_time_filter in;       /* the window; .hi = UINT32_MAX and nothing else is none */
    const struct conditions *where; /* on the values, for this file's own columns; or NULL */
    const struct columns_map *map;  /* makes the values of its points into those of all files together; or NULL */
};

struct listing {
    const struct listing_file *files; /* in the order of their times, which don't overlap */
    uint32_t n;
    const struct area_box *box;
    int times, values; /* a row has these; then every file must have them, too */
    uint64_t limit;    /* so many rows at most */
    uint64_t *considered;          /* so many points at most are looked at; or NULL: as many as it takes */
    struct wm_work_budget *budget; /* of the files' cursors, or NULL */
    int (*row)(const struct area_row *row, void *ctx); /* gets each one; another number than 0 is the end */
    void *ctx;
};

/* Returns AREA_OK, also if row() ended it, or what went wrong after so many rows. */
enum area_status list_points(const struct listing *l, uint64_t *rows);

#endif
