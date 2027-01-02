/* Unit and random tests for src/radix.c (TESTING.md §9, step 20): parallel in-place adaptive
 * American Flag Sort checked against qsort across thread counts, sizes, and extreme skew. */
#include "suites.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "parallel.h"
#include "radix.h"

static unsigned words = 1u; /* of a record */

static int cmp_records(const void *a, const void *b)
{
    const uint64_t *x = a, *y = b;
    for (unsigned w = 0u; w < words; w++) {
        if (x[w] != y[w])
            return x[w] < y[w] ? -1 : 1;
    }
    return 0;
}

static void check_sort_matches(const uint64_t *orig, size_t n)
{
    static const unsigned thread_counts[] = {1u, 2u, 4u, 8u};
    uint64_t *want = n > 0 ? malloc(n * sizeof *want) : NULL;
    uint64_t *got = n > 0 ? malloc(n * sizeof *got) : NULL;
    if (n > 0) {
        CHECK(want != NULL && got != NULL);
        memcpy(want, orig, n * sizeof *want);
        qsort(want, n / words, words * sizeof *want, cmp_records);
    }
    for (size_t ti = 0; ti < sizeof thread_counts / sizeof thread_counts[0]; ti++) {
        if (n > 0)
            memcpy(got, orig, n * sizeof *got);
        radix_sort_records(got, n / words, words, thread_counts[ti]);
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

/* Records of a code and a time, and with values: each later number decides only where the ones before it are the same. */
static void radix_sorts_records_by_all_their_numbers(void)
{
    static const size_t sizes[] = {1u, 2u, 31u, 33u, 300u, 5000u, 70000u, 150000u};
    for (words = 2u; words <= 3u; words++) {
        for (size_t si = 0u; si < sizeof sizes / sizeof sizes[0]; si++) {
            const size_t n = sizes[si] * words;
            uint64_t *a = malloc(n * sizeof *a);
            CHECK(a != NULL);
            /* 0: all numbers are different; 1: few codes and times; 2: one code, and times that differ only in one byte; 3: all records the same */
            for (unsigned kind = 0u; kind < 4u; kind++) {
                for (size_t i = 0u; i < n; i++) {
                    const uint64_t r = check_rand();
                    const size_t w = i % words;
                    a[i] = kind == 0u ? r : kind == 3u ? 7u + w : w == 0u ? (kind == 1u ? r % 5u << 60 : 9u) : w == 1u ? r % 200u << 24 : r % 3u;
                }
                check_sort_matches(a, n);
            }
            free(a);
        }
    }
    words = 1u;
}

/* Several questions at once, each in more shares than there may be threads. A share ends only when as many are at work as may be, and a moment later, so that one too many
 * would be seen. */
enum { CALLERS = 3, SHARES = 24 };

static struct {
    _Atomic unsigned at_work, most, too_few, done[CALLERS][SHARES];
    unsigned want;
} crowd;

static void crowd_share(void *ctx, size_t i)
{
    _Atomic unsigned *const done = ctx;
    atomic_fetch_add(&done[i], 1u);
    const unsigned now = atomic_fetch_add(&crowd.at_work, 1u) + 1u;
    for (unsigned most = atomic_load(&crowd.most); now > most && !atomic_compare_exchange_weak(&crowd.most, &most, now);) {
    }
    for (unsigned ms = 0u, late = 0u; late < 20u && atomic_load(&crowd.too_few) == 0u; ms++) {
        late += atomic_load(&crowd.most) >= crowd.want;
        if (ms == 10000u)
            atomic_store(&crowd.too_few, 1u);
        (void)nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    }
    atomic_fetch_sub(&crowd.at_work, 1u);
}

static void *crowd_caller(void *done)
{
    parallel_answer(SHARES, crowd_share, done);
    return NULL;
}

static void questions_leave_half_of_the_processors(void)
{
    const unsigned half = radix_processors(NULL) / 2u, room = half > 0u ? half : 1u;
    for (unsigned round = 0u; round < 6u; round++) { /* the threads that a question had are there for the next one */
        const unsigned callers = round % 2u == 0u ? 1u : CALLERS, all = callers * RADIX_MAX_THREADS, want = room < all ? room : all;
        pthread_t caller[CALLERS];
        crowd.want = want > callers ? want : callers;
        atomic_store(&crowd.most, 0u);
        memset(crowd.done, 0, sizeof crowd.done);
        for (unsigned i = 0u; i < callers; i++)
            CHECK(pthread_create(&caller[i], NULL, crowd_caller, crowd.done[i]) == 0);
        for (unsigned i = 0u; i < callers; i++)
            CHECK(pthread_join(caller[i], NULL) == 0);
        for (unsigned i = 0u; i < callers * SHARES; i++)
            CHECK(atomic_load(&crowd.done[i / SHARES][i % SHARES]) == 1u);
        /* One alone has them all. Of several each one works itself, also if those before it have taken the others. */
        CHECK(atomic_load(&crowd.most) >= crowd.want && atomic_load(&crowd.most) <= crowd.want + callers - 1u);
        CHECK(atomic_load(&crowd.at_work) == 0u);
    }
}

const struct check_case radix_cases[] = {
    {"radix_matches_qsort_across_thread_counts",
     "dropped/duplicated keys, MSB pass off-by-one, unsigned shift bug, or thread race across threads=1,2,4,8",
     radix_matches_qsort_across_thread_counts},
    {"radix_extreme_skew_and_duplicates",
     "infinite loop or dropped heavy-bucket task on all-identical keys or severe spatial skew",
     radix_extreme_skew_and_duplicates},
    {"radix_sorts_records_by_all_their_numbers",
     "records with times and values sorted by their code only, by the wrong number first, or torn apart when they are moved",
     radix_sorts_records_by_all_their_numbers},
    {"questions_leave_half_of_the_processors",
     "a few long questions that take all processors from the short ones, a share that nobody or two threads work on, or threads that no later question gets (step 50)",
     questions_leave_half_of_the_processors},
};
const size_t radix_cases_count = sizeof radix_cases / sizeof radix_cases[0];
