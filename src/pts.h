/* pts.h: .pts files whose points have values beside their places and times (version 2; docs/FORMAT.md, 2): a head of PTS_HEAD bytes, for each point
 * its code, its time and the numbers of its values (8 bytes each), then the list of the columns, with names in the order in which they came. */
#ifndef PTS_H
#define PTS_H

#include <stdint.h>
#include <stdio.h>

#include "columns.h"

#define PTS_HEAD 60u /* as in other .pts with times, the file's size is then 4 more than a multiple of 8 */
#define PTS_RECORD 24u

struct pts_head {
    uint64_t points;
    int64_t first, last; /* the times of the earliest and the latest point; 0 if there are none */
    uint64_t list;       /* bytes of the list */
};

void pts_encode_head(const struct pts_head *h, unsigned char out[PTS_HEAD]);
/* `size`: of the whole file. Returns 0, or -1: it can't be such a file. */
int pts_decode_head(const unsigned char in[PTS_HEAD], uint64_t size, struct pts_head *h);
/* 1 if n bytes that begin like this are the head of one, or have it at their beginning: its checksum is right. */
int pts_has_values(const unsigned char *in, size_t n);

/* Writes the list of columns behind the points, and then the head. Returns 0, -1: a write error (errno), -2: no memory, -3: too many names. */
int pts_finish(FILE *out, struct pts_head *h, const struct columns *cs);
/* Reads the list of an open file. Returns 0, -1: a read error (errno), -2: no memory, -3: the list is broken. */
int pts_read_columns(int fd, const struct pts_head *h, struct columns *cs);

#endif
