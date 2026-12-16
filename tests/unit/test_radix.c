/* Unit and random tests for src/radix.c (TESTING.md §9, step 20): parallel in-place adaptive
 * American Flag Sort checked against qsort across thread counts, sizes, and extreme skew. */
#include "suites.h"

#include <stdlib.h>
#include <string.h>

#include "radix.h"

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void check_sort_matches(const uint64_t *orig, size_t n)
{
    static const unsigned thread_counts[] = {1u, 2u, 4u, 8u};
    uint64_t *want = n > 0 ? malloc(n * sizeof *want) : NULL;
    uint64_t *got = n > 0 ? malloc(n * sizeof *got) : NULL;
    if (n > 0) {
        CHECK(want != NULL && got != NULL);
        memcpy(want, orig, n * sizeof *want);
        qsort(want, n, sizeof *want, cmp_u64);
    }
    for (size_t ti = 0; ti < sizeof thread_counts / sizeof thread_counts[0]; ti++) {
        if (n > 0)
            memcpy(got, orig, n * sizeof *got);
        radix_sort_u64(got, n, thread_counts[ti]);
        for (size_t i = 0; i < n; i++)
            CHECK_EQ_U64(want[i], got[i]);
    }
    free(want);
    free(got);
}

static void radix_matches_qsort_across_thread_counts(void)
{
    CHECK(radix_default_threads() >= 1u && radix_default_threads() <= RADIX_MAX_THREADS);

    /* Empty and small boundary sizes including insertion-sort and radix thresholds. */
    static const size_t sizes[] = {0u, 1u, 2u, 3u, 31u, 32u, 33u, 255u, 256u, 257u, 4096u, 70000u};
    for (size_t si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
        size_t n = sizes[si];
        uint64_t *a = n > 0 ? malloc(n * sizeof *a) : NULL;
        if (n > 0)
            CHECK(a != NULL);
        for (size_t i = 0; i < n; i++)
            a[i] = check_rand();
        if (n >= 4u) {
            a[0] = UINT64_MAX;
            a[1] = 0u;
            a[2] = UINT64_MAX - 1u;
            a[3] = 1u;
        }
        check_sort_matches(a, n);

        /* Reversed order. */
        for (size_t i = 0; i < n; i++)
            a[i] = (uint64_t)(n - i);
        check_sort_matches(a, n);
        free(a);
    }
}

static void radix_extreme_skew_and_duplicates(void)
{
    size_t n = 120000u;
    uint64_t *a = malloc(n * sizeof *a);
    CHECK(a != NULL);

    /* All identical keys (triggers constant-byte skip across all 8 bytes). */
    for (size_t i = 0; i < n; i++)
        a[i] = UINT64_C(0xCAFEBABE12345678);
    check_sort_matches(a, n);

    /* 90% sharing top 4 bytes (spatial skew like NYC taxis), 5% identical hotspot, 5% global. */
    for (size_t i = 0; i < n; i++) {
        uint64_t r = check_rand();
        if (i % 20u == 0u)
            a[i] = r;
        else if (i % 20u == 1u)
            a[i] = UINT64_C(0x3A71000012345678);
        else
            a[i] = UINT64_C(0x3A71000000000000) | (r & 0xFFFFFFFFu);
    }
    check_sort_matches(a, n);
    free(a);
}

const struct check_case radix_cases[] = {
    {"radix_matches_qsort_across_thread_counts",
     "dropped/duplicated keys, MSB pass off-by-one, unsigned shift bug, or thread race across threads=1,2,4,8",
     radix_matches_qsort_across_thread_counts},
    {"radix_extreme_skew_and_duplicates",
     "infinite loop or dropped heavy-bucket task on all-identical keys or severe spatial skew",
     radix_extreme_skew_and_duplicates},
};
const size_t radix_cases_count = sizeof radix_cases / sizeof radix_cases[0];
