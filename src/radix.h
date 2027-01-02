/* radix.h: parallel in-place adaptive MSB radix sort (American Flag Sort) for uint64 arrays
 * (DESIGN §6, step 20). Uses O(1) per-thread scratch (no O(n) temp array) so external sort chunks
 * stay strictly within --mem while sorting multi-core. */
#ifndef RADIX_H
#define RADIX_H

#include <stddef.h>
#include <stdint.h>

#define RADIX_MAX_THREADS 8u /* cap worker threads to keep contention and per-thread overhead small */

/* How many processors there are for this program, at least 1: the machine's, or those that its container may use; *limited (may be NULL) says which.
 * (In the library always 1: it starts no threads.) */
unsigned radix_processors(int *limited);
/* Recommended thread count from radix_processors(), clamped to [1, RADIX_MAX_THREADS]. */
unsigned radix_default_threads(void);

/* Sorts n records of `words` numbers (1 to 3), which lie one after the other from `data` on, in ascending order in place: the first number decides
 * first. Uses up to `threads` threads (0 uses radix_default_threads(), values > RADIX_MAX_THREADS are clamped) and no buffer that grows with n.
 * The result doesn't depend on the threads; never fails or drops records even on OOM or pthread_create failure. */
void radix_sort_records(uint64_t *data, size_t n, unsigned words, unsigned threads);

#endif
