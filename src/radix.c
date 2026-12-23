/* radix.c: parallel in-place adaptive radix sort declared in radix.h (DESIGN §6, step 20). */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE /* _SC_NPROCESSORS_ONLN alongside POSIX pthreads on macOS */
#else
#define _DEFAULT_SOURCE /* _SC_NPROCESSORS_ONLN on Linux/glibc */
#define _POSIX_C_SOURCE 200809L
#endif

#include "radix.h"

#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "sys.h"

#define INSERTION_LIMIT 32u
#define PARALLEL_MIN_N 65536u
#define HEAVY_MIN_N 32768u

/* Heap-allocated per-thread radix scratch (8 byte levels * 3 * 256 * sizeof(size_t) = 48 KiB),
 * keeping recursive thread stack frames tiny (< 256 bytes each). */
struct afs_scratch {
    size_t starts[8][256];
    size_t ends[8][256];
    size_t next[8][256];
};

static void insertion_sort(uint64_t *a, size_t n)
{
    for (size_t i = 1u; i < n; i++) {
        uint64_t v = a[i];
        size_t j = i;
        while (j > 0 && a[j - 1u] > v) {
            a[j] = a[j - 1u];
            j--;
        }
        a[j] = v;
    }
}

/* O(1)-space fallback heapsort used only if allocating a 48 KiB afs_scratch fails. */
static void heap_sift(uint64_t *a, size_t n, size_t i)
{
    for (;;) {
        size_t left = 2u * i + 1u;
        if (left >= n)
            return;
        size_t big = left;
        if (left + 1u < n && a[left + 1u] > a[left])
            big = left + 1u;
        if (a[i] >= a[big])
            return;
        uint64_t tmp = a[i];
        a[i] = a[big];
        a[big] = tmp;
        i = big;
    }
}

static void heap_sort(uint64_t *a, size_t n)
{
    for (size_t i = n / 2u; i-- > 0;)
        heap_sift(a, n, i);
    for (size_t end = n; end-- > 1u;) {
        uint64_t tmp = a[0];
        a[0] = a[end];
        a[end] = tmp;
        heap_sift(a, end, 0);
    }
}

/* Partitions a[0..n) in place on byte `shift` (0, 8, ..., 56). Returns 0 if every element shares
 * the same byte value (no swaps performed), or 1 with starts[0..255] and ends[0..255] filled. */
static int afs_partition(uint64_t *a, size_t n, unsigned shift, size_t starts[256], size_t ends[256], size_t next[256])
{
    memset(ends, 0, 256u * sizeof *ends);
    for (size_t i = 0; i < n; i++)
        ends[(a[i] >> shift) & 0xFFu]++;

    unsigned first_b = (unsigned)((a[0] >> shift) & 0xFFu);
    if (ends[first_b] == n)
        return 0;

    size_t sum = 0;
    for (unsigned b = 0; b < 256u; b++) {
        starts[b] = sum;
        next[b] = sum;
        sum += ends[b];
        ends[b] = sum;
    }

    for (unsigned b = 0; b < 256u; b++) {
        while (next[b] < ends[b]) {
            uint64_t v = a[next[b]];
            unsigned target = (unsigned)((v >> shift) & 0xFFu);
            if (target == b) {
                next[b]++;
            } else {
                for (;;) {
                    size_t dst = next[target]++;
                    uint64_t tmp = a[dst];
                    a[dst] = v;
                    v = tmp;
                    target = (unsigned)((v >> shift) & 0xFFu);
                    if (target == b) {
                        a[next[b]++] = v;
                        break;
                    }
                }
            }
        }
    }
    return 1;
}

/* Serial in-place American Flag Sort starting at byte index `byte_idx` (0..7). */
static void afs_sort_serial(uint64_t *a, size_t n, unsigned byte_idx, struct afs_scratch *sc)
{
    for (;;) {
        if (n <= INSERTION_LIMIT) {
            insertion_sort(a, n);
            return;
        }
        unsigned shift = byte_idx * 8u;
        size_t *starts = sc->starts[byte_idx];
        size_t *ends = sc->ends[byte_idx];
        size_t *next = sc->next[byte_idx];
        if (!afs_partition(a, n, shift, starts, ends, next)) {
            if (byte_idx == 0)
                return; /* all n keys are identical */
            byte_idx--;
            continue;
        }
        if (byte_idx == 0)
            return;
        for (unsigned b = 0; b < 256u; b++) {
            size_t len = ends[b] - starts[b];
            if (len > 1u)
                afs_sort_serial(a + starts[b], len, byte_idx - 1u, sc);
        }
        return;
    }
}

struct sort_task {
    size_t start;
    size_t len;
    unsigned byte_idx;
};

static int compare_task_desc(const void *pa, const void *pb)
{
    const struct sort_task *a = pa;
    const struct sort_task *b = pb;
    return (b->len > a->len) - (b->len < a->len);
}

struct sort_pool {
    uint64_t *data;
    const struct sort_task *tasks;
    size_t task_count;
    size_t next_task;
    pthread_mutex_t lock;
};

static void pool_run(struct sort_pool *pool, struct afs_scratch *sc_opt)
{
    struct afs_scratch *owned = NULL;
    struct afs_scratch *sc = sc_opt;
    if (sc == NULL) {
        owned = sys_malloc(sizeof *owned);
        sc = owned;
    }
    for (;;) {
        pthread_mutex_lock(&pool->lock);
        size_t idx = pool->next_task < pool->task_count ? pool->next_task++ : pool->task_count;
        pthread_mutex_unlock(&pool->lock);
        if (idx >= pool->task_count)
            break;
        const struct sort_task *t = &pool->tasks[idx];
        if (sc != NULL)
            afs_sort_serial(pool->data + t->start, t->len, t->byte_idx, sc);
        else
            heap_sort(pool->data + t->start, t->len);
    }
    free(owned);
}

static void *pool_worker(void *arg)
{
    pool_run((struct sort_pool *)arg, NULL);
    return NULL;
}

static int push_task(struct sort_task **arr, size_t *len, size_t *cap, struct sort_task t)
{
    if (*len == *cap) {
        size_t ncap = *cap == 0 ? 512u : (*cap <= SIZE_MAX / 2u ? *cap * 2u : 0);
        if (ncap == 0 || ncap > SIZE_MAX / sizeof **arr)
            return -1;
        struct sort_task *next = sys_realloc(*arr, ncap * sizeof *next);
        if (next == NULL)
            return -1;
        *arr = next;
        *cap = ncap;
    }
    (*arr)[(*len)++] = t;
    return 0;
}

unsigned radix_default_threads(void)
{
#if defined(_SC_NPROCESSORS_ONLN) && !defined(GPSTILES_LIB)
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    if (cpus <= 1)
        return 1u;
    if (cpus >= (long)RADIX_MAX_THREADS)
        return RADIX_MAX_THREADS;
    return (unsigned)cpus;
#else
    return 1u;
#endif
}

void radix_sort_u64(uint64_t *data, size_t n, unsigned threads)
{
    if (data == NULL || n <= 1u)
        return;
    if (n <= INSERTION_LIMIT) {
        insertion_sort(data, n);
        return;
    }
    if (threads == 0)
        threads = radix_default_threads();
    if (threads > RADIX_MAX_THREADS)
        threads = RADIX_MAX_THREADS;

    struct afs_scratch *sc = sys_malloc(sizeof *sc);
    if (sc == NULL) {
        heap_sort(data, n);
        return;
    }
    if (threads <= 1u || n < PARALLEL_MIN_N) {
        afs_sort_serial(data, n, 7u, sc);
        free(sc);
        return;
    }

    /* Adaptive MSB peeling: partition heavy ranges in place until every remaining task is small
     * enough to keep all worker threads balanced even under severe spatial skew. */
    size_t heavy_thresh = n / ((size_t)threads * 2u);
    if (heavy_thresh < HEAVY_MIN_N)
        heavy_thresh = HEAVY_MIN_N;

    struct sort_task *heavy = NULL, *tasks = NULL;
    size_t heavy_len = 0, heavy_cap = 0, task_len = 0, task_cap = 0;

    if (push_task(&heavy, &heavy_len, &heavy_cap, (struct sort_task){0, n, 7u}) != 0) {
        afs_sort_serial(data, n, 7u, sc);
        free(sc);
        return;
    }

    while (heavy_len > 0) {
        struct sort_task cur = heavy[--heavy_len];
        size_t *starts = sc->starts[cur.byte_idx];
        size_t *ends = sc->ends[cur.byte_idx];
        size_t *next = sc->next[cur.byte_idx];
        if (!afs_partition(data + cur.start, cur.len, cur.byte_idx * 8u, starts, ends, next)) {
            if (cur.byte_idx > 0) {
                if (push_task(&heavy, &heavy_len, &heavy_cap,
                              (struct sort_task){cur.start, cur.len, cur.byte_idx - 1u}) != 0)
                    afs_sort_serial(data + cur.start, cur.len, cur.byte_idx - 1u, sc);
            }
            continue;
        }
        if (cur.byte_idx == 0)
            continue;
        for (unsigned b = 0; b < 256u; b++) {
            size_t blen = ends[b] - starts[b];
            if (blen <= 1u)
                continue;
            struct sort_task sub = {cur.start + starts[b], blen, cur.byte_idx - 1u};
            if (blen > heavy_thresh) {
                if (push_task(&heavy, &heavy_len, &heavy_cap, sub) != 0)
                    afs_sort_serial(data + sub.start, sub.len, sub.byte_idx, sc);
            } else {
                if (push_task(&tasks, &task_len, &task_cap, sub) != 0)
                    afs_sort_serial(data + sub.start, sub.len, sub.byte_idx, sc);
            }
        }
    }
    free(heavy);

    if (task_len <= 1u) {
        if (task_len == 1u)
            afs_sort_serial(data + tasks[0].start, tasks[0].len, tasks[0].byte_idx, sc);
        free(tasks);
        free(sc);
        return;
    }

    /* Longest-processing-time-first ordering keeps worker finish times balanced. */
    qsort(tasks, task_len, sizeof *tasks, compare_task_desc);

    struct sort_pool pool;
    pool.data = data;
    pool.tasks = tasks;
    pool.task_count = task_len;
    pool.next_task = 0;
    if (pthread_mutex_init(&pool.lock, NULL) != 0) {
        for (size_t i = 0; i < task_len; i++)
            afs_sort_serial(data + tasks[i].start, tasks[i].len, tasks[i].byte_idx, sc);
        free(tasks);
        free(sc);
        return;
    }

    /* Block fatal signals around pthread_create so worker threads inherit them blocked and never
     * race main.c's single-threaded temp-file signal cleanup. Calling thread participates too. */
    size_t want_workers = (size_t)(threads - 1u);
    if (want_workers > task_len - 1u)
        want_workers = task_len - 1u;

    sigset_t block_set, saved_set;
    sigemptyset(&block_set);
    sigaddset(&block_set, SIGINT);
    sigaddset(&block_set, SIGTERM);
    sigaddset(&block_set, SIGHUP);
    sigaddset(&block_set, SIGQUIT);
    sigaddset(&block_set, SIGPIPE);
    int masked = pthread_sigmask(SIG_BLOCK, &block_set, &saved_set) == 0;

    pthread_t tids[RADIX_MAX_THREADS];
    size_t spawned = 0;
    if (masked) {
        for (size_t t = 0; t < want_workers; t++) {
            if (sys_pthread_create(&tids[spawned], NULL, pool_worker, &pool) == 0)
                spawned++;
        }
        pthread_sigmask(SIG_SETMASK, &saved_set, NULL);
    }

    /* Calling thread helps drain the work queue, guaranteeing completion even if spawned == 0. */
    pool_run(&pool, sc);

    for (size_t t = 0; t < spawned; t++)
        pthread_join(tids[t], NULL);

    pthread_mutex_destroy(&pool.lock);
    free(tasks);
    free(sc);
}

/* ============================================================================
 * 128-bit Parallel In-Place Adaptive Radix Sort for (code, tkey) Pairs
 * ============================================================================ */

struct afs_scratch_pair {
    size_t starts[16][256];
    size_t ends[16][256];
    size_t next[16][256];
};

static inline int pair_lt(struct radix_pair a, struct radix_pair b)
{
    return a.code < b.code || (a.code == b.code && a.tkey < b.tkey);
}

static inline unsigned pair_byte(struct radix_pair p, unsigned byte_idx)
{
    uint64_t word = byte_idx >= 8u ? p.code : p.tkey;
    unsigned shift = (byte_idx & 7u) * 8u;
    return (unsigned)((word >> shift) & 0xFFu);
}

static void pair_insertion_sort(struct radix_pair *a, size_t n)
{
    for (size_t i = 1u; i < n; i++) {
        struct radix_pair v = a[i];
        size_t j = i;
        while (j > 0 && pair_lt(v, a[j - 1u])) {
            a[j] = a[j - 1u];
            j--;
        }
        a[j] = v;
    }
}

static void pair_heap_sift(struct radix_pair *a, size_t n, size_t i)
{
    for (;;) {
        size_t left = 2u * i + 1u;
        if (left >= n)
            return;
        size_t big = left;
        if (left + 1u < n && pair_lt(a[left], a[left + 1u]))
            big = left + 1u;
        if (!pair_lt(a[i], a[big]))
            return;
        struct radix_pair tmp = a[i];
        a[i] = a[big];
        a[big] = tmp;
        i = big;
    }
}

static void pair_heap_sort(struct radix_pair *a, size_t n)
{
    for (size_t i = n / 2u; i-- > 0;)
        pair_heap_sift(a, n, i);
    for (size_t end = n; end-- > 1u;) {
        struct radix_pair tmp = a[0];
        a[0] = a[end];
        a[end] = tmp;
        pair_heap_sift(a, end, 0);
    }
}

static int pair_partition(struct radix_pair *a, size_t n, unsigned byte_idx, size_t starts[256], size_t ends[256],
                          size_t next[256])
{
    memset(ends, 0, 256u * sizeof *ends);
    for (size_t i = 0; i < n; i++)
        ends[pair_byte(a[i], byte_idx)]++;

    unsigned first_b = pair_byte(a[0], byte_idx);
    if (ends[first_b] == n)
        return 0;

    size_t sum = 0;
    for (unsigned b = 0; b < 256u; b++) {
        starts[b] = sum;
        next[b] = sum;
        sum += ends[b];
        ends[b] = sum;
    }

    for (unsigned b = 0; b < 256u; b++) {
        while (next[b] < ends[b]) {
            struct radix_pair v = a[next[b]];
            unsigned target = pair_byte(v, byte_idx);
            if (target == b) {
                next[b]++;
                continue;
            }
            while (target != b) {
                size_t dst = next[target]++;
                struct radix_pair displaced = a[dst];
                a[dst] = v;
                v = displaced;
                target = pair_byte(v, byte_idx);
            }
            a[next[b]++] = v;
        }
    }
    return 1;
}

static void pair_sort_serial(struct radix_pair *a, size_t n, unsigned byte_idx, struct afs_scratch_pair *sc)
{
    for (;;) {
        if (n <= INSERTION_LIMIT) {
            pair_insertion_sort(a, n);
            return;
        }
        size_t *starts = sc->starts[byte_idx];
        size_t *ends = sc->ends[byte_idx];
        size_t *next = sc->next[byte_idx];
        if (!pair_partition(a, n, byte_idx, starts, ends, next)) {
            if (byte_idx == 0)
                return;
            byte_idx--;
            continue;
        }
        if (byte_idx == 0)
            return;
        for (unsigned b = 0; b < 256u; b++) {
            size_t len = ends[b] - starts[b];
            if (len > 1u)
                pair_sort_serial(a + starts[b], len, byte_idx - 1u, sc);
        }
        return;
    }
}

struct pair_pool {
    struct radix_pair *data;
    const struct sort_task *tasks;
    size_t task_count;
    size_t next_task;
    pthread_mutex_t lock;
};

static void pair_pool_run(struct pair_pool *pool, struct afs_scratch_pair *sc)
{
    for (;;) {
        pthread_mutex_lock(&pool->lock);
        size_t idx = pool->next_task;
        if (idx < pool->task_count)
            pool->next_task = idx + 1u;
        pthread_mutex_unlock(&pool->lock);
        if (idx >= pool->task_count)
            return;
        struct sort_task t = pool->tasks[idx];
        if (sc != NULL)
            pair_sort_serial(pool->data + t.start, t.len, t.byte_idx, sc);
        else
            pair_heap_sort(pool->data + t.start, t.len);
    }
}

static void *pair_pool_worker(void *arg)
{
    struct pair_pool *pool = arg;
    struct afs_scratch_pair *sc = sys_malloc(sizeof *sc);
    pair_pool_run(pool, sc);
    free(sc);
    return NULL;
}

void radix_sort_pairs(struct radix_pair *data, size_t n, unsigned threads)
{
    if (data == NULL || n <= 1u)
        return;
    if (n <= INSERTION_LIMIT) {
        pair_insertion_sort(data, n);
        return;
    }
    if (threads == 0)
        threads = radix_default_threads();
    if (threads > RADIX_MAX_THREADS)
        threads = RADIX_MAX_THREADS;

    struct afs_scratch_pair *sc = sys_malloc(sizeof *sc);
    if (sc == NULL) {
        pair_heap_sort(data, n);
        return;
    }
    if (threads <= 1u || n < PARALLEL_MIN_N) {
        pair_sort_serial(data, n, 15u, sc);
        free(sc);
        return;
    }

    size_t heavy_thresh = n / ((size_t)threads * 2u);
    if (heavy_thresh < HEAVY_MIN_N)
        heavy_thresh = HEAVY_MIN_N;

    struct sort_task *heavy = NULL, *tasks = NULL;
    size_t heavy_len = 0, heavy_cap = 0, task_len = 0, task_cap = 0;

    if (push_task(&heavy, &heavy_len, &heavy_cap, (struct sort_task){0, n, 15u}) != 0) {
        pair_sort_serial(data, n, 15u, sc);
        free(sc);
        return;
    }

    while (heavy_len > 0) {
        struct sort_task cur = heavy[--heavy_len];
        size_t *starts = sc->starts[cur.byte_idx];
        size_t *ends = sc->ends[cur.byte_idx];
        size_t *next = sc->next[cur.byte_idx];
        if (!pair_partition(data + cur.start, cur.len, cur.byte_idx, starts, ends, next)) {
            if (cur.byte_idx > 0) {
                if (push_task(&heavy, &heavy_len, &heavy_cap,
                              (struct sort_task){cur.start, cur.len, cur.byte_idx - 1u}) != 0)
                    pair_sort_serial(data + cur.start, cur.len, cur.byte_idx - 1u, sc);
            }
            continue;
        }
        if (cur.byte_idx == 0)
            continue;
        for (unsigned b = 0; b < 256u; b++) {
            size_t blen = ends[b] - starts[b];
            if (blen <= 1u)
                continue;
            struct sort_task sub = {cur.start + starts[b], blen, cur.byte_idx - 1u};
            if (blen > heavy_thresh) {
                if (push_task(&heavy, &heavy_len, &heavy_cap, sub) != 0)
                    pair_sort_serial(data + sub.start, sub.len, sub.byte_idx, sc);
            } else {
                if (push_task(&tasks, &task_len, &task_cap, sub) != 0)
                    pair_sort_serial(data + sub.start, sub.len, sub.byte_idx, sc);
            }
        }
    }
    free(heavy);

    if (task_len <= 1u) {
        if (task_len == 1u)
            pair_sort_serial(data + tasks[0].start, tasks[0].len, tasks[0].byte_idx, sc);
        free(tasks);
        free(sc);
        return;
    }

    qsort(tasks, task_len, sizeof *tasks, compare_task_desc);

    struct pair_pool pool;
    pool.data = data;
    pool.tasks = tasks;
    pool.task_count = task_len;
    pool.next_task = 0;
    if (pthread_mutex_init(&pool.lock, NULL) != 0) {
        for (size_t i = 0; i < task_len; i++)
            pair_sort_serial(data + tasks[i].start, tasks[i].len, tasks[i].byte_idx, sc);
        free(tasks);
        free(sc);
        return;
    }

    size_t want_workers = (size_t)(threads - 1u);
    if (want_workers > task_len - 1u)
        want_workers = task_len - 1u;

    sigset_t block_set, saved_set;
    sigemptyset(&block_set);
    sigaddset(&block_set, SIGINT);
    sigaddset(&block_set, SIGTERM);
    sigaddset(&block_set, SIGHUP);
    sigaddset(&block_set, SIGQUIT);
    sigaddset(&block_set, SIGPIPE);
    int masked = pthread_sigmask(SIG_BLOCK, &block_set, &saved_set) == 0;

    pthread_t tids[RADIX_MAX_THREADS];
    size_t spawned = 0;
    if (masked) {
        for (size_t t = 0; t < want_workers; t++) {
            if (sys_pthread_create(&tids[spawned], NULL, pair_pool_worker, &pool) == 0)
                spawned++;
        }
        pthread_sigmask(SIG_SETMASK, &saved_set, NULL);
    }

    pair_pool_run(&pool, sc);

    for (size_t t = 0; t < spawned; t++)
        pthread_join(tids[t], NULL);

    pthread_mutex_destroy(&pool.lock);
    free(tasks);
    free(sc);
}
