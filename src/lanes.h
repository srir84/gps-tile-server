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
/* So much memory it takes. */
uint64_t lanes_bytes(const struct columns *cs, const uint64_t blocks[2]);
/* The values of the next block's points, each point's in one number (struct column). */
enum build_status lanes_block(struct lanes *l, const uint64_t *values, size_t n);
/* After the last block. sum: of all points' numbers, so that what a temporary file has lost doesn't go unseen (BUILD_TEMP_ERROR). `out` stands at its end
 * again. */
enum build_status lanes_end(struct lanes *l, uint64_t sum, uint64_t *size, uint32_t *crc);
void lanes_free(struct lanes *l);

#endif
