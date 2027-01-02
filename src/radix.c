/* radix.c: parallel in-place adaptive radix sort declared in radix.h (DESIGN §6, step 20). A record is 1, 2 or 3 numbers of 64 bits, the first one
 * deciding first. What is done for every record is compiled for each of these sizes, all else is there once. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE /* _SC_NPROCESSORS_ONLN alongside POSIX pthreads on macOS */
#else
#define _DEFAULT_SOURCE /* _SC_NPROCESSORS_ONLN on Linux/glibc */
#define _POSIX_C_SOURCE 200809L
#endif

#include "radix.h"

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "sys.h"

#define INSERTION_LIMIT 32u
#define PARALLEL_MIN_N 65536u
#define HEAVY_MIN_N 32768u
#define MOST_WORDS 3u
#ifndef CPU_MAX
#define CPU_MAX "/sys/fs/cgroup/cpu.max" /* a container's own (Linux, cgroup v2) */
#endif

/* One level's lists: where each byte value's records begin and end, and where its next one goes. */
struct level {
    size_t starts[256], ends[256], next[256];
};

ALWAYS_INLINE unsigned byte_of(const uint64_t *record, unsigned words, unsigned byte_idx)
{
    return (unsigned)(record[words - 1u - byte_idx / 8u] >> (byte_idx & 7u) * 8u & 0xFFu);
}

ALWAYS_INLINE int comes_before(const uint64_t *a, const uint64_t *b, unsigned words)
{
    for (unsigned w = 0u; w < words; w++) {
        if (a[w] != b[w])
            return a[w] < b[w];
    }
    return 0;
}

ALWAYS_INLINE void put(uint64_t *to, const uint64_t *from, unsigned words)
{
    for (unsigned w = 0u; w < words; w++)
        to[w] = from[w];
}

ALWAYS_INLINE void insertion_sort_of(uint64_t *a, size_t n, unsigned words)
{
    for (size_t i = 1u; i < n; i++) {
        uint64_t v[MOST_WORDS];
        put(v, a + i * words, words);
        size_t j = i;
        for (; j > 0 && comes_before(v, a + (j - 1u) * words, words); j--)
            put(a + j * words, a + (j - 1u) * words, words);
        put(a + j * words, v, words);
    }
}

/* Partitions n records in place on one byte (the last number's lowest is 0). Returns 0 if every record has the same byte value (nothing is
 * moved), or 1 with starts[] and ends[] filled. */
ALWAYS_INLINE int partition_of(uint64_t *a, size_t n, unsigned words, unsigned byte_idx, struct level *l)
{
    size_t *const starts = l->starts, *const ends = l->ends, *const next = l->next;
    memset(ends, 0, sizeof l->ends);
    for (size_t i = 0; i < n; i++)
        ends[byte_of(a + i * words, words, byte_idx)]++;
    if (ends[byte_of(a, words, byte_idx)] == n)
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
            uint64_t v[MOST_WORDS], displaced[MOST_WORDS];
            put(v, a + next[b] * words, words);
            unsigned target = byte_of(v, words, byte_idx);
            while (target != b) {
                uint64_t *const dst = a + next[target]++ * words;
                put(displaced, dst, words);
                put(dst, v, words);
                put(v, displaced, words);
                target = byte_of(v, words, byte_idx);
            }
            put(a + next[b]++ * words, v, words);
        }
    }
    return 1;
}

static void insertion_sort(uint64_t *a, size_t n, unsigned words)
{
    if (words == 1u)
        insertion_sort_of(a, n, 1u);
    else if (words == 2u)
        insertion_sort_of(a, n, 2u);
    else
        insertion_sort_of(a, n, 3u);
}

static NOINLINE int partition(uint64_t *a, size_t n, unsigned words, unsigned byte_idx, struct level *l)
{
    return words == 1u ? partition_of(a, n, 1u, byte_idx, l) : words == 2u ? partition_of(a, n, 2u, byte_idx, l) : partition_of(a, n, 3u, byte_idx, l);
}

/* O(1)-space heapsort, only if there is no memory for the levels' lists. */
static SELDOM void heap_sift(uint64_t *a, size_t n, size_t i, unsigned words)
{
    for (;;) {
        size_t big = 2u * i + 1u;
        if (big >= n)
            return;
        if (big + 1u < n && comes_before(a + big * words, a + (big + 1u) * words, words))
            big++;
        if (!comes_before(a + i * words, a + big * words, words))
            return;
        for (unsigned w = 0u; w < words; w++) {
            const uint64_t tmp = a[i * words + w];
            a[i * words + w] = a[big * words + w];
            a[big * words + w] = tmp;
        }
        i = big;
    }
}

static SELDOM void heap_sort(uint64_t *a, size_t n, unsigned words)
{
    for (size_t i = n / 2u; i-- > 0;)
        heap_sift(a, n, i, words);
    for (size_t end = n; end-- > 1u;) {
        for (unsigned w = 0u; w < words; w++) {
            const uint64_t tmp = a[w];
            a[w] = a[end * words + w];
            a[end * words + w] = tmp;
        }
        heap_sift(a, end, 0, words);
    }
}

/* A range of records that are the same in all bytes above byte_idx. */
struct sort_task {
    size_t start;
    size_t len;
    unsigned byte_idx;
};

struct sort_pool {
    uint64_t *data;
    unsigned words;
    const struct sort_task *tasks;
    size_t task_count;
    size_t next_task;
    pthread_mutex_t lock;
};

/* Serial in-place American Flag Sort. levels: [8 * words] lists on the heap, so that a recursive call's stack frame is tiny; or NULL. */
static void sort_range(const struct sort_pool *p, struct sort_task t, struct level *levels)
{
    uint64_t *const a = p->data + t.start * p->words;
    if (t.len <= INSERTION_LIMIT) {
        insertion_sort(a, t.len, p->words);
        return;
    }
    if (levels == NULL) {
        heap_sort(a, t.len, p->words);
        return;
    }
    while (!partition(a, t.len, p->words, t.byte_idx, &levels[t.byte_idx])) {
        if (t.byte_idx-- == 0u)
            return; /* all records are the same */
    }
    for (unsigned b = 0; t.byte_idx != 0u && b < 256u; b++) {
        const struct level *const l = &levels[t.byte_idx];
        if (l->ends[b] - l->starts[b] > 1u)
            sort_range(p, (struct sort_task){t.start + l->starts[b], l->ends[b] - l->starts[b], t.byte_idx - 1u}, levels);
    }
}

static int compare_task_desc(const void *pa, const void *pb)
{
    const struct sort_task *a = pa;
    const struct sort_task *b = pb;
    return (b->len > a->len) - (b->len < a->len);
}

static struct level *make_levels(unsigned words)
{
    return sys_malloc(8u * words * sizeof(struct level));
}

static void pool_run(struct sort_pool *pool, struct level *levels)
{
    for (;;) {
        pthread_mutex_lock(&pool->lock);
        size_t idx = pool->next_task < pool->task_count ? pool->next_task++ : pool->task_count;
        pthread_mutex_unlock(&pool->lock);
        if (idx >= pool->task_count)
            return;
        sort_range(pool, pool->tasks[idx], levels);
    }
}

static SMALL void *pool_worker(void *arg)
{
    struct sort_pool *const pool = arg;
    struct level *const levels = make_levels(pool->words);
    pool_run(pool, levels);
    free(levels);
    return NULL;
}

struct task_list {
    struct sort_task *items;
    size_t len, cap;
};

/* Without memory for the list the range is sorted at once. */
static SMALL void push_task(struct task_list *list, struct sort_task t, const struct sort_pool *p, struct level *levels)
{
    if (list->len == list->cap) {
        size_t ncap = list->cap == 0 ? 512u : (list->cap <= SIZE_MAX / 2u ? list->cap * 2u : 0);
        struct sort_task *next = ncap == 0 || ncap > SIZE_MAX / sizeof *next ? NULL : sys_realloc(list->items, ncap * sizeof *next);
        if (next == NULL) {
            sort_range(p, t, levels);
            return;
        }
        list->items = next;
        list->cap = ncap;
    }
    list->items[list->len++] = t;
}

#if defined(_SC_NPROCESSORS_ONLN) && !defined(GPSTILES_LIB) && !defined(GPSTILES_WASM)
#define HAS_THREADS
/* How many whole processors the container may use ("250000 100000" are 2, and less than one counts as one), or 0 if it says nothing or "max". */
static SELDOM uint64_t its_share(void)
{
    char text[64] = "", *end;
    const int fd = open(CPU_MAX, O_RDONLY | O_CLOEXEC);
    const ssize_t n = fd >= 0 ? read(fd, text, sizeof text - 1u) : 0;
    if (fd >= 0)
        close(fd);
    const uint64_t time = n > 0 ? strtoull(text, &end, 10) : 0u, of = time > 0u ? strtoull(end, NULL, 10) : 0u;
    return of == 0u ? 0u : time < of ? 1u : time / of;
}
#endif

SELDOM unsigned radix_processors(int *limited)
{
    unsigned n = 2u;
#ifdef HAS_THREADS
    static _Atomic unsigned known; /* twice the number, and 1 more if that is the container's; 0 before somebody has asked */
    if ((n = atomic_load_explicit(&known, memory_order_relaxed)) == 0u) {
        const long all = sysconf(_SC_NPROCESSORS_ONLN);
        const uint64_t share = its_share();
        n = all < 1 ? 2u : all > 65536 ? 131072u : 2u * (unsigned)all;
        if (share != 0u && share < n / 2u)
            n = 2u * (unsigned)share + 1u;
        atomic_store_explicit(&known, n, memory_order_relaxed);
    }
#endif
    if (limited != NULL)
        *limited = (int)(n & 1u);
    return n / 2u;
}

unsigned radix_default_threads(void)
{
    const unsigned n = radix_processors(NULL);
    return n < RADIX_MAX_THREADS ? n : RADIX_MAX_THREADS;
}

SMALL void radix_sort_records(uint64_t *data, size_t n, unsigned words, unsigned threads)
{
    if (data == NULL || n <= 1u)
        return;
#ifdef GPSTILES_LIB
    threads = 1u; /* a library starts no threads in somebody else's program: so it doesn't even have the code for that */
#else
    if (threads == 0)
        threads = radix_default_threads();
    if (threads > RADIX_MAX_THREADS)
        threads = RADIX_MAX_THREADS;
#endif
    struct sort_pool pool = {.data = data, .words = words};
    const struct sort_task all = {0, n, 8u * words - 1u};
    struct level *const levels = n > INSERTION_LIMIT ? make_levels(words) : NULL;
    if (threads <= 1u || n < PARALLEL_MIN_N || levels == NULL) {
        sort_range(&pool, all, levels);
        free(levels);
        return;
    }

    /* Adaptive MSB peeling: partition heavy ranges in place until every remaining task is small
     * enough to keep all worker threads balanced even under severe spatial skew. */
    size_t heavy_thresh = n / ((size_t)threads * 2u);
    if (heavy_thresh < HEAVY_MIN_N)
        heavy_thresh = HEAVY_MIN_N;
    struct task_list heavy = {0}, tasks = {0};
    push_task(&heavy, all, &pool, levels);
    while (heavy.len > 0) {
        const struct sort_task cur = heavy.items[--heavy.len];
        struct level *const l = &levels[cur.byte_idx];
        const int parts = partition(data + cur.start * words, cur.len, words, cur.byte_idx, l);
        if (cur.byte_idx == 0)
            continue;
        if (!parts) {
            push_task(&heavy, (struct sort_task){cur.start, cur.len, cur.byte_idx - 1u}, &pool, levels);
            continue;
        }
        for (unsigned b = 0; b < 256u; b++) {
            const struct sort_task sub = {cur.start + l->starts[b], l->ends[b] - l->starts[b], cur.byte_idx - 1u};
            if (sub.len > 1u)
                push_task(sub.len > heavy_thresh ? &heavy : &tasks, sub, &pool, levels);
        }
    }
    free(heavy.items);

    /* Longest-processing-time-first ordering keeps worker finish times balanced. */
    if (tasks.len > 1u)
        qsort(tasks.items, tasks.len, sizeof *tasks.items, compare_task_desc);
    pool.tasks = tasks.items;
    pool.task_count = tasks.len;
    if (tasks.len <= 1u || pthread_mutex_init(&pool.lock, NULL) != 0) {
        for (size_t i = 0; i < tasks.len; i++)
            sort_range(&pool, tasks.items[i], levels);
        free(tasks.items);
        free(levels);
        return;
    }

    /* Block fatal signals around pthread_create so worker threads inherit them blocked and never
     * race main.c's single-threaded temp-file signal cleanup. Calling thread participates too. */
    size_t want_workers = (size_t)(threads - 1u);
    if (want_workers > tasks.len - 1u)
        want_workers = tasks.len - 1u;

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
    pool_run(&pool, levels);

    for (size_t t = 0; t < spawned; t++)
        pthread_join(tids[t], NULL);

    pthread_mutex_destroy(&pool.lock);
    free(tasks.items);
    free(levels);
}
