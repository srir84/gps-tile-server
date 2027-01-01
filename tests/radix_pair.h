/* radix_pair.h: records of a code and a time for tests, and src/radix.h's sort for them. */
#ifndef RADIX_PAIR_H
#define RADIX_PAIR_H

#include "radix.h"

struct radix_pair {
    uint64_t code;
    uint64_t tkey; /* the time with its sign bit flipped */
};

static inline void radix_sort_pairs(struct radix_pair *data, size_t n, unsigned threads)
{
    radix_sort_records(&data->code, n, 2u, threads);
}

#endif
