/* seconds.h: writes a .gpt2's section SECS (docs/FORMAT.md, 4.9): each point's second within its time step. wm_set_seconds() in wm.h reads it. */
#ifndef SECONDS_H
#define SECONDS_H

#include <stdint.h>
#include <stdio.h>

#include "build.h"
#include "wm.h"

struct seconds_in {
    FILE *buckets, *seconds;      /* 16 bits for each point, by place */
    uint64_t points, sum;         /* of all seconds */
    const uint64_t *each;         /* [time->max_bucket + 1] how many points a bucket has */
    const struct wm_params *time; /* t_step from 2 to WM_SECONDS_MOST_STEP */
};

/* Writes them at `at`, the end of `out`, with about `room` bytes of memory: as often as they don't fit into it, the temporary files are read again.
 * Returns BUILD_OK and the section's CRC-32, or BUILD_NO_MEMORY, BUILD_WRITE_ERROR or BUILD_TEMP_ERROR (with errno). */
enum build_status seconds_write(FILE *out, uint64_t at, const struct seconds_in *in, uint64_t room, uint32_t *crc);

#endif
