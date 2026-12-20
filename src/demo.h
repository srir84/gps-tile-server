/* demo.h: built-in synthetic timed global flight generator for `gpstiles demo`. */
#ifndef DEMO_H
#define DEMO_H

#include <stdint.h>
#include <stdio.h>

#define DEMO_DEFAULT_COUNT UINT64_C(2000000)
#define DEMO_MAX_COUNT UINT64_C(20000000)
#define DEMO_DEFAULT_SEED UINT64_C(20240101)

/* Generates `count` synthetic timed global great-circle flight records (36-byte GPSTPTT header +
 * count * 16-byte little-endian {morton_code, unix_sec} records) into `out`. Returns 0 on success, -1 on I/O error. */
int demo_write_timed_pts(FILE *out, uint64_t count, uint64_t seed);

#endif
