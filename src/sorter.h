/* sorter.h: sorts more records than fit into memory: each full chunk is sorted and written as a run into one temporary file, and in the end all runs are
 * merged. A record is 1 to 3 numbers of 64 bits; the first one that differs decides which of two records comes first. */
#ifndef SORTER_H
#define SORTER_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "build.h"

#define SORTER_WORDS 3u /* a record has no more numbers */

struct sorter {
    FILE *runs;          /* open for reading and writing, and empty at first; the caller closes it */
    size_t bytes;        /* of a chunk */
    uint64_t *chunk;     /* NULL once it is given back */
    unsigned words;      /* of a record; 0: nobody has said it yet */
    size_t room, filled; /* so many records fit into the chunk, and so many are in it: they may be put there without asking */
    uint64_t total;      /* records in the file */
    size_t run_count;
    uint64_t begin[BUILD_MAX_RUNS], length[BUILD_MAX_RUNS]; /* of the runs, in records */
};

/* Returns 0, or -1: no memory. */
int sorter_begin(struct sorter *s, size_t bytes, FILE *runs);
/* What a record is, before the first one. */
void sorter_set_words(struct sorter *s, unsigned words);
/* Makes the chunk empty, by writing a run. Returns BUILD_OK, BUILD_TOO_MANY_RUNS or BUILD_TEMP_ERROR. */
enum build_status sorter_flush(struct sorter *s);
/* After the last record: writes the last run and gives the chunk's memory back. */
enum build_status sorter_end(struct sorter *s);
/* Gives all records away in order. The runs' windows share `memory` bytes, or a little more. Anything but BUILD_OK from give() is the end, and returned. */
enum build_status sorter_merge(struct sorter *s, uint64_t memory, enum build_status (*give)(void *ctx, const uint64_t *record), void *ctx);
void sorter_free(struct sorter *s);

#endif
