/* radix.h: parallel in-place adaptive MSB radix sort (American Flag Sort) for uint64 arrays
 * (DESIGN §6, step 20). Uses O(1) per-thread scratch (no O(n) temp array) so external sort chunks
 * stay strictly within --mem while sorting multi-core. */
#ifndef RADIX_H
#define RADIX_H

#include <stddef.h>
#include <stdint.h>

#define RADIX_MAX_THREADS 8u /* cap worker threads to keep contention and per-thread overhead small */

/* A 128-bit sortable (code, timestamp) pair: tkey = (uint64_t)ts ^ (UINT64_C(1) << 63) maps signed
 * int64_t timestamps monotonically into unsigned order so ties on code break deterministically by ts. */
struct radix_pair {
    uint64_t code;
    uint64_t tkey;
};

/* Recommended thread count from online CPUs, clamped to [1, RADIX_MAX_THREADS]. */
unsigned radix_default_threads(void);

/* Sorts data[0..n) in ascending order in place using up to `threads` threads (0 uses
 * radix_default_threads(), values > RADIX_MAX_THREADS are clamped). Deterministic output; never
 * fails or drops elements even on OOM or pthread_create failure. */
void radix_sort_u64(uint64_t *data, size_t n, unsigned threads);

/* Sorts pairs[0..n) in ascending lexicographic (code, tkey) order in place using up to `threads`
 * threads (O(1) heap scratch, 0 bytes O(n) temp buffer). Deterministic across all thread counts. */
void radix_sort_pairs(struct radix_pair *data, size_t n, unsigned threads);

#endif
