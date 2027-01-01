/* unload.c: loads the shared library, uses it from four threads and unloads it, a thousand times, while the threads live on
 * (step 43). No file, pthread key or memory may pile up. Usage: unload LIBRARY FOLDER, after make_data.py FOLDER GPSTILES. */
#define _DARWIN_C_SOURCE // RTLD_NOLOAD
#define _GNU_SOURCE
#include "gpstiles.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <malloc/malloc.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

enum { WORKERS = 4, ROUNDS = 1000, ROWS = 100, SECONDS = 100 };
#ifndef __has_feature
#define __has_feature(x) 0
#endif
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || defined(__SANITIZE_ADDRESS__) ||                      \
    defined(__SANITIZE_THREAD__)
#define SANITIZED 1
size_t __sanitizer_get_current_allocated_bytes(void); // GCC doesn't come with the header that declares it
#else
#define SANITIZED 0
#endif
#if __has_feature(address_sanitizer) || defined(__SANITIZE_ADDRESS__)
// Keep freed blocks poisoned, but let the quarantine fill before round 100.
const char *__asan_default_options(void)
{
    return "quarantine_size_mb=4:thread_local_quarantine_size_kb=64";
}
#endif
#define REQUIRE(expr)                                                                                                            \
    do {                                                                                                                         \
        if (!(expr)) {                                                                                                           \
            fprintf(stderr, "%s:%d: %s failed in round %u\n", __FILE__, __LINE__, #expr, round_no);                              \
            exit(1);                                                                                                             \
        }                                                                                                                        \
    } while (0)
static unsigned round_no;

// There are no references to library symbols at link time.
typedef struct {
    int (*open)(const char *, const gpstiles_options *, gpstiles_dataset **, gpstiles_error *);
    void (*close)(gpstiles_dataset *);
    int (*count)(gpstiles_dataset *, const gpstiles_where *, uint64_t *, gpstiles_error *);
    int (*measure_points)(gpstiles_dataset *, const gpstiles_where *, gpstiles_measure *, gpstiles_error *);
    int (*time_quantiles)(gpstiles_dataset *, const gpstiles_where *, const double *, uint32_t, int64_t *, uint64_t *,
                          gpstiles_error *);
    int (*scan_open)(gpstiles_dataset *, const gpstiles_where *, gpstiles_scan **, uint64_t *, gpstiles_error *);
    int (*scan_fork)(gpstiles_scan *, gpstiles_scan **, gpstiles_error *);
    int (*scan_next)(gpstiles_scan *, gpstiles_batch *, gpstiles_error *);
    void (*scan_close)(gpstiles_scan *);
} Library;

static Library api;

static void *load(const char *path)
{
    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "dlopen: %s\n", dlerror());
        exit(1);
    }
#define BIND(name)                                                                                                               \
    do {                                                                                                                         \
        void *sym = dlsym(lib, "gpstiles_" #name);                                                                               \
        REQUIRE(sym != NULL);                                                                                                    \
        _Static_assert(sizeof sym == sizeof api.name, "incompatible pointer sizes");                                             \
        memcpy(&api.name, &sym, sizeof sym);                                                                                     \
    } while (0)
    BIND(open);
    BIND(close);
    BIND(count);
    BIND(measure_points);
    BIND(time_quantiles);
    BIND(scan_open);
    BIND(scan_fork);
    BIND(scan_next);
    BIND(scan_close);
#undef BIND
    return lib;
}

static gpstiles_dataset *dataset, *ships; // these have values
static gpstiles_scan *scans[WORKERS];
static unsigned seen[WORKERS][SECONDS], expected[SECONDS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t start = PTHREAD_COND_INITIALIZER, finished = PTHREAD_COND_INITIALIZER;
static unsigned generation, remaining;
static size_t available_keys(void);
static unsigned descriptors(void);

// The same points three times: counted, added up by their kind, and one by one, by a scan that ends in the middle.
static void query_values(unsigned id)
{
    static uint64_t first[WORKERS];
    gpstiles_error err;
    const gpstiles_where w = {.struct_size = sizeof w, .use = GPSTILES_WHERE_VALUES, .values = id % 2 ? "speed:any" : "depth:-300..;speed:1.."};
    uint64_t n, sum = 0;
    REQUIRE(api.count(ships, &w, &n, &err) == 0 && n > 100 && (round_no == 1 || n == first[id]));
    first[id] = n;
    gpstiles_sums groups[64];
    gpstiles_measure m = {.struct_size = sizeof m, .capacity = 64, .of = "speed", .by = "kind", .sums = groups};
    REQUIRE(api.measure_points(ships, &w, &m, &err) == 0);
    for (unsigned i = 0; i < m.groups; i++) {
        REQUIRE(groups[i].points == groups[i].with_value);
        sum += groups[i].points;
    }
    REQUIRE(sum == n);
    gpstiles_scan *scan;
    uint32_t speed[7];
    uint32_t *const values[8] = {speed, speed, speed}; // there are three columns; the last one stays
    gpstiles_batch batch = {.struct_size = sizeof batch, .capacity = 7, .values = values};
    REQUIRE(api.scan_open(ships, &w, &scan, NULL, &err) == 0);
    for (sum = 0; sum < n / 2; sum += batch.rows)
        REQUIRE(api.scan_next(scan, &batch, &err) == 0 && batch.rows >= 1 && batch.rows <= 7);
    api.scan_close(scan);
}

static void query(unsigned id)
{
    query_values(id);
    gpstiles_error err;
    uint64_t n;
    gpstiles_where w = {.struct_size = sizeof w, .use = GPSTILES_WHERE_TIME, .t0 = 42, .t1 = 42};
    REQUIRE(api.count(dataset, &w, &n, &err) == 0 && n == expected[42]);
    double q = .5;
    int64_t t;
    REQUIRE(api.time_quantiles(dataset, NULL, &q, 1, &t, &n, &err) == 0 && n == ROWS && t == 42);
    int64_t times[7];
    gpstiles_batch batch = {.struct_size = sizeof batch, .capacity = 7, .time = times};
    memset(seen[id], 0, sizeof seen[id]);
    for (;;) {
        int rc = api.scan_next(scans[id], &batch, &err);
        if (rc == GPSTILES_DONE) {
            REQUIRE(batch.rows == 0);
            break;
        }
        REQUIRE(rc == 0 && batch.rows >= 1 && batch.rows <= 7);
        for (unsigned i = 0; i < batch.rows; i++) {
            REQUIRE(times[i] >= 0 && times[i] < SECONDS);
            ++seen[id][times[i]];
        }
    }
    api.scan_close(scans[id]);
}

static void *worker(void *arg)
{
    unsigned id = *(unsigned *)arg;
    pthread_mutex_lock(&lock);
    for (unsigned i = 1; i <= ROUNDS; i++) {
        while (generation < i)
            pthread_cond_wait(&start, &lock);
        pthread_mutex_unlock(&lock);
        query(id);
        pthread_mutex_lock(&lock);
        if (!--remaining)
            pthread_cond_signal(&finished);
    }
    // Stay alive through the final dlclose as well.
    while (generation <= ROUNDS)
        pthread_cond_wait(&start, &lock);
    pthread_mutex_unlock(&lock);
    return NULL;
}

static void cycle(const char *library, const char *path, const char *with_values, size_t keys, unsigned fds)
{
    void *lib = load(library);
    gpstiles_error err;
    gpstiles_options opts = {.struct_size = sizeof opts, .cache_bytes = 1048576};
    REQUIRE(api.open(path, &opts, &dataset, &err) == 0 && api.open(with_values, &opts, &ships, &err) == 0);
    REQUIRE(api.scan_open(dataset, NULL, &scans[0], NULL, &err) == 0);
    for (unsigned i = 1; i < WORKERS; i++)
        REQUIRE(api.scan_fork(scans[0], &scans[i], &err) == 0);
    pthread_mutex_lock(&lock);
    remaining = WORKERS;
    generation = round_no;
    pthread_cond_broadcast(&start);
    while (remaining)
        pthread_cond_wait(&finished, &lock);
    pthread_mutex_unlock(&lock);
    for (unsigned i = 0; i < SECONDS; i++) {
        unsigned sum = 0;
        for (unsigned j = 0; j < WORKERS; j++)
            sum += seen[j][i];
        REQUIRE(sum == expected[i]);
    }
    api.close(dataset);
    api.close(ships);
    if (round_no == 100 || round_no == ROUNDS) {
        REQUIRE(available_keys() == keys);
        REQUIRE(descriptors() == fds);
    }
    REQUIRE(dlclose(lib) == 0);
#if !SANITIZED // a sanitizer keeps it
    REQUIRE(dlopen(library, RTLD_NOW | RTLD_NOLOAD) == NULL); // or nothing here would show anything
#endif
    api = (Library){0};
}

static size_t available_keys(void)
{
    size_t n = 0, capacity = 65536;
    pthread_key_t *keys = calloc(capacity, sizeof *keys);
    REQUIRE(keys);
    while (n < capacity) {
        int rc = pthread_key_create(keys + n, NULL);
        if (rc) {
            REQUIRE(rc == EAGAIN);
            break;
        }
        n++;
    }
    REQUIRE(n < capacity);
    for (size_t i = 0; i < n; i++)
        REQUIRE(!pthread_key_delete(keys[i]));
    free(keys);
    return n;
}

static unsigned descriptors(void)
{
    struct rlimit limit;
    REQUIRE(!getrlimit(RLIMIT_NOFILE, &limit));
    unsigned n = 0;
    for (int i = 0; i < 65536 && (rlim_t)i < limit.rlim_cur; i++) {
        if (fcntl(i, F_GETFD) != -1)
            n++;
        else
            REQUIRE(errno == EBADF);
    }
    return n;
}

static uint64_t resident(void)
{
#ifdef __APPLE__
    mach_task_basic_info_data_t info;
    mach_msg_type_number_t size = MACH_TASK_BASIC_INFO_COUNT;
    REQUIRE(task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &size) == KERN_SUCCESS);
    return info.resident_size;
#else
    FILE *f = fopen("/proc/self/statm", "r");
    unsigned long pages;
    REQUIRE(f && fscanf(f, "%*u%lu", &pages) == 1);
    REQUIRE(!fclose(f));
    return (uint64_t)pages * (uint64_t)sysconf(_SC_PAGESIZE);
#endif
}

// The bytes that the program itself holds, without the sanitizer's records and what the system keeps for later.
static uint64_t allocated(void)
{
#if SANITIZED
    return __sanitizer_get_current_allocated_bytes();
#elif defined(__APPLE__)
    malloc_statistics_t all;
    malloc_zone_statistics(NULL, &all);
    return all.size_in_use;
#elif defined(__GLIBC__) && (__GLIBC__ > 2 || __GLIBC_MINOR__ >= 33)
    const struct mallinfo2 all = mallinfo2();
    return all.uordblks + all.hblkhd;
#else
    return 0; // resident() has to do
#endif
}

static void fixture(char *path, char *with_values, size_t size, const char *folder)
{
    int len = snprintf(path, size, "%s/tiny.txt", folder);
    REQUIRE(len > 0 && (size_t)len < size);
    FILE *f = fopen(path, "r");
    REQUIRE(f);
    for (unsigned i = 0; i < ROWS; i++) {
        int t;
        REQUIRE(fscanf(f, "%*f%*f%d", &t) == 1 && t >= 0 && t < SECONDS);
        expected[t]++;
    }
    REQUIRE(!fclose(f));
    len = snprintf(path, size, "%s/tiny.gpt2", folder);
    REQUIRE(len > 0 && (size_t)len < size);
    len = snprintf(with_values, size, "%s/ships0.gpt2", folder);
    REQUIRE(len > 0 && (size_t)len < size);
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: unload LIBRARY FOLDER\n");
        return 2;
    }
    char path[4096], with_values[4096];
    fixture(path, with_values, sizeof path, argv[2]);
    pthread_t threads[WORKERS];
    unsigned ids[WORKERS];
    for (unsigned i = 0; i < WORKERS; i++) {
        ids[i] = i;
        REQUIRE(!pthread_create(&threads[i], NULL, worker, &ids[i]));
    }
    size_t keys = available_keys();
    unsigned fds = descriptors();
    uint64_t baseline = 0, end = 0, held = 0, held_at_end = 0;
    for (round_no = 1; round_no <= ROUNDS; round_no++) {
        cycle(argv[1], path, with_values, keys, fds);
        if (round_no == 100 || round_no == ROUNDS) {
            size_t free_keys = available_keys();
            unsigned open_fds = descriptors();
            uint64_t rss = resident(), heap = allocated();
            printf("%u rounds  %u fds  %zu available keys  %" PRIu64 " resident bytes  %" PRIu64 " allocated\n", round_no, open_fds,
                   free_keys, rss, heap);
            REQUIRE(fds == open_fds && free_keys == keys);
            if (round_no == 100)
                baseline = rss, held = heap;
            else
                end = rss, held_at_end = heap;
        }
    }
    pthread_mutex_lock(&lock);
    generation = ROUNDS + 1;
    pthread_cond_broadcast(&start);
    pthread_mutex_unlock(&lock);
    for (unsigned i = 0; i < WORKERS; i++)
        REQUIRE(!pthread_join(threads[i], NULL));
    // The bytes that the program holds show what is never given back: under a
    // sanitizer 72 more a round are too many, else 290, because the system's
    // allocator counts up to 160 KB that it keeps for the next caller.
    // Resident memory is for the rest, such as a mapping that stays: one page
    // a round is too much. The allocator spreads out by up to 5 MB, and the
    // sanitizers keep records of every load and every address: up to 200 KB a
    // round (ASan with GCC), 70 KB (TSan on macOS 15, which loads the library
    // at a new address each time).
    const uint64_t allowance = (SANITIZED ? 512 : held ? 8 : 2) * UINT64_C(1048576);
    REQUIRE(held_at_end <= held + (SANITIZED ? 65536 : 262144));
    REQUIRE(end <= baseline + allowance);
    return 0;
}
