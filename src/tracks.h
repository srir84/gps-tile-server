/* tracks.h: the points once more, name by name of one category and for each name in the order of time (docs/FORMAT.md, 4.11): all that one ship did lies in one piece. This
 * writes them; they are read like the points' values (values.h), with columns of their own. */
#ifndef TRACKS_H
#define TRACKS_H

#include <stdint.h>
#include <stdio.h>

#include "build.h"
#include "columns.h"

#define TRACKS_HEAD 16u     /* bytes: a CRC-32, the category's place in the list of columns, 8 zeros */
#define TRACKS_BEGINS 510u  /* so many names' first points a page tells, and where the next page's begin */
#define TRACKS_LONGEST (UINT32_MAX - 1u) /* seconds from the first to the last point */
#ifndef TRACKS_LEAST
#define TRACKS_LEAST (1u << 20) /* bytes of memory they are sorted in */
#endif

/* A point's record has three words: its second, x and y, and its values as VALS has them. */
enum { TRACK_SECOND, TRACK_X, TRACK_Y, TRACK_VALUES, TRACK_WORDS = 3 };

/* The columns of tracks: these three, and then those of the file but `who`, whose names the points are put in order by. first, last: the times of the first and the last point; the
 * first one's second has the number 1. The names are the file's own, so nothing is to be freed. */
void tracks_columns(const struct columns *of_file, uint32_t who, int64_t first, int64_t last, struct columns *out);

/* So many pages tell where the points of the numbers 0 to `names` begin. */
static inline uint64_t tracks_pages(uint32_t names)
{
    return (uint64_t)names / TRACKS_BEGINS + 1u;
}

struct tracks;

/* For so many points with these columns, which must stay. first, last: the times of the first and of the last one. They are sorted in pieces of `bytes` of memory, or a little more, and each
 * piece goes into `runs`, an empty file open for reading and writing (24 bytes a point), which tracks_free() closes. Returns BUILD_OK or BUILD_NO_MEMORY. */
enum build_status tracks_begin(struct tracks **t, const struct columns *cs, uint32_t who, uint64_t points, int64_t first, int64_t last, uint64_t bytes, FILE *runs);
/* The points may come in any order. */
enum build_status tracks_add(struct tracks *t, uint64_t code, int64_t ts, uint64_t values);
/* After the last point: gives the memory back. */
enum build_status tracks_added(struct tracks *t);
/* Then writes the section at `at`, the end of `out`, in so much memory or a little more. */
enum build_status tracks_write(struct tracks *t, FILE *out, uint64_t at, uint64_t memory, uint64_t *size, uint32_t *crc);
void tracks_free(struct tracks *t);

#endif
