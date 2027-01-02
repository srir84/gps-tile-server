/* lanes.h: writes a .gpt2's section VALS (docs/FORMAT.md, 4.10): which columns there are, and each column's numbers in blocks beside the points' own ones:
 * first all blocks by place, then, if the file has the points by time, once more in that order. values.h reads it. */
#ifndef LANES_H
#define LANES_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "build.h"
#include "columns.h"

struct lanes;

/* Begins the section at `at`, the end of `out`. blocks: how many blocks of points the file has by place, and by time. `cs` must stay. Returns BUILD_OK,
 * BUILD_NO_MEMORY, BUILD_TOO_MANY_NAMES or BUILD_WRITE_ERROR. */
enum build_status lanes_begin(FILE *out, uint64_t at, const struct columns *cs, const uint64_t blocks[2], struct lanes **lanes);
/* The same for a section that begins with other bytes than a list of columns (`size` of them, the first four for a checksum), has `own` pages of the caller's behind them, and
 * whose records have so many words. */
enum build_status lanes_begin_behind(FILE *out, uint64_t at, const unsigned char *bytes, size_t size, uint64_t own, const struct columns *cs, unsigned words, const uint64_t blocks[2],
                                     struct lanes **lanes);
/* The caller's page k; its last four bytes are for a checksum. Each one has to come once, before lanes_end(). */
enum build_status lanes_page(struct lanes *l, uint64_t k, const unsigned char page[4096]);
/* So much memory it takes. */
uint64_t lanes_bytes(const struct columns *cs, const uint64_t blocks[2]);
/* The records of the next block's points: of VALS one number each, with all columns of the point (struct column). */
enum build_status lanes_block(struct lanes *l, const uint64_t *values, size_t n);
/* After the last block. sum: of all words of all records, so that what a temporary file has lost doesn't go unseen (BUILD_TEMP_ERROR). `out` stands at its end
 * again. */
enum build_status lanes_end(struct lanes *l, uint64_t sum, uint64_t *size, uint32_t *crc);
void lanes_free(struct lanes *l);

#endif
