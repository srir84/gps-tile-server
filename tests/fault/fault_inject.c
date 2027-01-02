/* fault_inject.c: deterministic SQLite-style Nth malloc/pread/write/fsync/renameat fault injector
 * (DESIGN §12.9, step 29). Defines GPSTILES_FAULT_INJECT locally to type-check against src/sys.h
 * while forwarding directly to real libc/POSIX/ASan calls with zero recursion. Linked ONLY into
 * build/<mode>/tests/{fault_unit,gpstiles-fi}. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE /* malloc_size() */
#define GPSTILES_FAULT_INJECT 1

#include "fault_inject.h"
#include "sys.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __APPLE__
#include <malloc/malloc.h>
#define malloc_usable_size malloc_size
#else
#include <malloc.h>
#endif

#define FI_MAX_POISON 256u
#define FI_LARGE 32768u /* bytes */
#define FI_MAX_LARGE 1024u

struct fi_rule {
    _Atomic uint64_t calls;
    _Atomic uint64_t injected;
    _Atomic uint64_t fail_at; /* 1-based; 0 = disabled */
    _Atomic int sticky;
    _Atomic int action;
};

static struct fi_rule g_fi[FI_CLASS_N];
static _Atomic uint64_t g_fwrite_calls;
static _Atomic uint64_t g_pread_bytes; /* what a command read, whatever it says itself */
static _Atomic uint64_t g_fflush_calls;
static _Atomic int g_fi_force_1thread;
static _Atomic int g_dir_synced; /* since the last rename of anything but a manifest */
static _Atomic uint64_t g_unsafe_commits;
static _Atomic size_t g_most_bytes;
static _Atomic int g_watch;
static _Atomic int64_t g_held; /* what was taken since the watch began, less what was given back */
static _Atomic int64_t g_most_held;
static pthread_mutex_t g_large_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    void *ptr;
    int64_t bytes;
} g_large[FI_MAX_LARGE]; /* blocks taken since the watch began */
static int g_fi_dump_counts;
static void (*g_pread_hook)(uint64_t call_n, void *ctx);
static void *g_pread_hook_ctx;

struct fi_poison_slot {
    FILE *stream;
    int err;
};
static pthread_mutex_t g_poison_mu = PTHREAD_MUTEX_INITIALIZER;
static struct fi_poison_slot g_poison[FI_MAX_POISON];

static void poison_mark(FILE *f, int err)
{
    if (f == NULL)
        return;
    pthread_mutex_lock(&g_poison_mu);
    for (size_t i = 0u; i < FI_MAX_POISON; i++) {
        if (g_poison[i].stream == f) {
            g_poison[i].err = err;
            pthread_mutex_unlock(&g_poison_mu);
            return;
        }
    }
    for (size_t i = 0u; i < FI_MAX_POISON; i++) {
        if (g_poison[i].stream == NULL) {
            g_poison[i].stream = f;
            g_poison[i].err = err;
            pthread_mutex_unlock(&g_poison_mu);
            return;
        }
    }
    pthread_mutex_unlock(&g_poison_mu);
    fprintf(stderr, "fault_inject: poison table full (>%u streams)\n", (unsigned)FI_MAX_POISON);
    abort();
}

static int poison_check(FILE *f, int *err_out)
{
    if (f == NULL)
        return 0;
    pthread_mutex_lock(&g_poison_mu);
    for (size_t i = 0u; i < FI_MAX_POISON; i++) {
        if (g_poison[i].stream == f) {
            if (err_out != NULL)
                *err_out = g_poison[i].err;
            pthread_mutex_unlock(&g_poison_mu);
            return 1;
        }
    }
    pthread_mutex_unlock(&g_poison_mu);
    return 0;
}

static int poison_clear(FILE *f, int *err_out)
{
    if (f == NULL)
        return 0;
    pthread_mutex_lock(&g_poison_mu);
    for (size_t i = 0u; i < FI_MAX_POISON; i++) {
        if (g_poison[i].stream == f) {
            if (err_out != NULL)
                *err_out = g_poison[i].err;
            g_poison[i].stream = NULL;
            g_poison[i].err = 0;
            pthread_mutex_unlock(&g_poison_mu);
            return 1;
        }
    }
    pthread_mutex_unlock(&g_poison_mu);
    return 0;
}

static void poison_clear_all(void)
{
    pthread_mutex_lock(&g_poison_mu);
    memset(g_poison, 0, sizeof g_poison);
    pthread_mutex_unlock(&g_poison_mu);
}

void fi_reset_all(void)
{
    for (int i = 0; i < FI_CLASS_N; i++) {
        atomic_store(&g_fi[i].calls, 0u);
        atomic_store(&g_fi[i].injected, 0u);
        atomic_store(&g_fi[i].fail_at, 0u);
        atomic_store(&g_fi[i].sticky, 0);
        atomic_store(&g_fi[i].action, FI_ACT_NONE);
    }
    atomic_store(&g_most_bytes, 0u);
    atomic_store(&g_watch, 0);
    atomic_store(&g_fwrite_calls, 0u);
    atomic_store(&g_fflush_calls, 0u);
    atomic_store(&g_fi_force_1thread, 0);
    atomic_store(&g_dir_synced, 0);
    atomic_store(&g_unsafe_commits, 0u);
    g_pread_hook = NULL;
    g_pread_hook_ctx = NULL;
    poison_clear_all();
}

void fi_arm(enum fi_class cls, uint64_t fail_at_n, int sticky, enum fi_action act)
{
    if ((int)cls < 0 || (int)cls >= FI_CLASS_N)
        return;
    atomic_store(&g_fi[cls].calls, 0u);
    atomic_store(&g_fi[cls].injected, 0u);
    atomic_store(&g_fi[cls].fail_at, fail_at_n);
    atomic_store(&g_fi[cls].sticky, sticky ? 1 : 0);
    atomic_store(&g_fi[cls].action, (int)act);
}

void fi_set_force_single_thread(int enable)
{
    atomic_store(&g_fi_force_1thread, enable ? 1 : 0);
}

void fi_set_pread_hook(void (*fn)(uint64_t call_n, void *ctx), void *ctx)
{
    g_pread_hook = fn;
    g_pread_hook_ctx = ctx;
}

void fi_disarm(void)
{
    for (int i = 0; i < FI_CLASS_N; i++) {
        atomic_store(&g_fi[i].fail_at, 0u);
        atomic_store(&g_fi[i].sticky, 0);
        atomic_store(&g_fi[i].action, FI_ACT_NONE);
    }
    g_pread_hook = NULL;
    g_pread_hook_ctx = NULL;
    poison_clear_all();
}

uint64_t fi_calls(enum fi_class cls)
{
    return (int)cls >= 0 && (int)cls < FI_CLASS_N ? atomic_load(&g_fi[cls].calls) : 0u;
}

uint64_t fi_injected(enum fi_class cls)
{
    return (int)cls >= 0 && (int)cls < FI_CLASS_N ? atomic_load(&g_fi[cls].injected) : 0u;
}

uint64_t fi_unsafe_commits(void)
{
    return atomic_load(&g_unsafe_commits);
}

size_t fi_most_bytes(void)
{
    return atomic_load(&g_most_bytes);
}

/* What the program holds, by its own requests. An allocator's numbers say something else: macOS 15 now and then counts blocks that were given back,
 * and hands out a freed block of 20 MB whole for one of 12. Small blocks are counted as the allocator rounds them. */
static size_t find_large(const void *ptr)
{
    size_t i = 0u;
    while (i < FI_MAX_LARGE && g_large[i].ptr != ptr)
        i++;
    return i;
}

static void *took(void *ptr, size_t size)
{
    if (atomic_load(&g_watch) == 0 || ptr == NULL)
        return ptr;
    if (size >= FI_LARGE) {
        pthread_mutex_lock(&g_large_mu);
        const size_t i = find_large(NULL);
        if (i == FI_MAX_LARGE) {
            fprintf(stderr, "fault_inject: more than %u large blocks at a time\n", FI_MAX_LARGE);
            abort();
        }
        g_large[i].ptr = ptr;
        g_large[i].bytes = (int64_t)size;
        pthread_mutex_unlock(&g_large_mu);
    }
    const int64_t bytes = (int64_t)(size >= FI_LARGE ? size : malloc_usable_size(ptr)), held = atomic_fetch_add(&g_held, bytes) + bytes;
    for (int64_t most = atomic_load(&g_most_held); held > most && !atomic_compare_exchange_weak(&g_most_held, &most, held);) {
    }
    return ptr;
}

/* `ptr` is given back. Returns what it was counted as. */
static size_t gave(void *ptr)
{
    if (atomic_load(&g_watch) == 0 || ptr == NULL)
        return 0u;
    int64_t bytes = (int64_t)malloc_usable_size(ptr);
    if (bytes >= (int64_t)FI_LARGE) {
        pthread_mutex_lock(&g_large_mu);
        const size_t i = find_large(ptr);
        if (i < FI_MAX_LARGE) {
            bytes = g_large[i].bytes;
            g_large[i].ptr = NULL;
        }
        pthread_mutex_unlock(&g_large_mu);
    }
    atomic_fetch_sub(&g_held, bytes);
    return (size_t)bytes;
}

void fi_free(void *ptr)
{
    (void)gave(ptr);
    free(ptr);
}

void fi_watch_memory(void)
{
    memset(g_large, 0, sizeof g_large);
    atomic_store(&g_most_held, 0);
    atomic_store(&g_held, 0);
    atomic_store(&g_watch, 1);
}

size_t fi_most_held(void)
{
    return (size_t)atomic_load(&g_most_held);
}

int64_t fi_still_held(void)
{
    return atomic_load(&g_held);
}

static enum fi_action fi_step(enum fi_class cls)
{
    uint64_t n = atomic_fetch_add(&g_fi[cls].calls, 1u) + 1u;
    uint64_t target = atomic_load(&g_fi[cls].fail_at);
    if (target == 0u)
        return FI_ACT_NONE;
    int sticky = atomic_load(&g_fi[cls].sticky);
    if (n == target || (sticky && n > target)) {
        atomic_fetch_add(&g_fi[cls].injected, 1u);
        return (enum fi_action)atomic_load(&g_fi[cls].action);
    }
    return FI_ACT_NONE;
}

/* A request for memory: remembers the biggest one. */
static enum fi_action fi_alloc_step(size_t bytes)
{
    size_t most = atomic_load(&g_most_bytes);
    while (bytes > most && !atomic_compare_exchange_weak(&g_most_bytes, &most, bytes)) {
    }
    return fi_step(FI_ALLOC);
}

static int action_errno(enum fi_action act, int fallback)
{
    switch (act) {
    case FI_ACT_ENOMEM:
        return ENOMEM;
    case FI_ACT_EIO:
        return EIO;
    case FI_ACT_ESTALE:
        return ESTALE;
    case FI_ACT_ENOSPC:
        return ENOSPC;
    case FI_ACT_EROFS:
        return EROFS;
    case FI_ACT_EINVAL:
        return EINVAL;
    case FI_ACT_EINTR:
        return EINTR;
    case FI_ACT_EMFILE:
        return EMFILE;
    case FI_ACT_EHOSTUNREACH:
        return EHOSTUNREACH;
    default:
        return fallback;
    }
}

/* ---- Env-var CLI activation (GPSTILES_FAULT=class:N:action[:sticky]) ---- */

static void fi_dump_atexit(void)
{
    if (!g_fi_dump_counts)
        return;
    fprintf(stderr,
            "FI_COUNTS alloc=%" PRIu64 " pread=%" PRIu64 " write=%" PRIu64 " fwrite=%" PRIu64 " fflush=%" PRIu64
            " fsync_file=%" PRIu64 " fsync_dir=%" PRIu64 " rename=%" PRIu64 " thread=%" PRIu64 " tmpfile=%" PRIu64
            " pread_bytes=%" PRIu64 " most_held=%zu\n",
            fi_calls(FI_ALLOC), fi_calls(FI_PREAD), fi_calls(FI_WRITE), atomic_load(&g_fwrite_calls),
            atomic_load(&g_fflush_calls), fi_calls(FI_FSYNC_FILE), fi_calls(FI_FSYNC_DIR), fi_calls(FI_RENAME),
            fi_calls(FI_THREAD), fi_calls(FI_TMPFILE), atomic_load(&g_pread_bytes), fi_most_held());
}

static int action_valid_for_class(enum fi_class cls, enum fi_action act)
{
    switch (cls) {
    case FI_ALLOC:
        return act == FI_ACT_ENOMEM;
    case FI_PREAD:
        return act == FI_ACT_EIO || act == FI_ACT_EINTR || act == FI_ACT_EOF || act == FI_ACT_SHORT || act == FI_ACT_SLOW;
    case FI_WRITE:
        return act == FI_ACT_ENOSPC || act == FI_ACT_EIO || act == FI_ACT_SHORT || act == FI_ACT_FLIP || act == FI_ACT_ONCE ||
               act == FI_ACT_KILL_BEFORE || act == FI_ACT_KILL_AFTER;
    case FI_FSYNC_FILE:
    case FI_FSYNC_DIR:
        return act == FI_ACT_EIO || act == FI_ACT_ENOSPC || act == FI_ACT_EROFS || act == FI_ACT_EINVAL ||
               act == FI_ACT_KILL_BEFORE || act == FI_ACT_KILL_AFTER;
    case FI_RENAME:
        return act == FI_ACT_EIO || act == FI_ACT_ENOSPC || act == FI_ACT_EROFS || act == FI_ACT_KILL_BEFORE ||
               act == FI_ACT_KILL_AFTER || act == FI_ACT_TERM_AFTER;
    case FI_THREAD:
        return act == FI_ACT_ENOMEM || act == FI_ACT_EIO;
    case FI_TMPFILE:
        return act == FI_ACT_ENOSPC || act == FI_ACT_EIO || act == FI_ACT_ENOMEM;
    case FI_ACCEPT:
        return act == FI_ACT_EMFILE || act == FI_ACT_EHOSTUNREACH;
    default:
        return 0;
    }
}

static void fi_bad_env(const char *spec, const char *why)
{
    fprintf(stderr, "fault_inject: invalid GPSTILES_FAULT='%s' (%s)\n", spec, why);
    _exit(2);
}

__attribute__((constructor)) static void fi_init_from_env(void)
{
    const char *one_t = getenv("GPSTILES_FORCE_1THREAD");
    if (one_t != NULL && strcmp(one_t, "1") == 0)
        atomic_store(&g_fi_force_1thread, 1);
    const char *const ms = getenv("GPSTILES_LONG_MS");
    if (ms != NULL)
        sys_long_ns = strtoll(ms, NULL, 10) * 1000000;

    sys_cpu_max = getenv("GPSTILES_CPU_MAX") != NULL ? getenv("GPSTILES_CPU_MAX") : sys_cpu_max;

    const char *spec = getenv("GPSTILES_FAULT");
    if (spec == NULL || spec[0] == '\0')
        return;
    if (strcmp(spec, "count") == 0) {
        g_fi_dump_counts = 1;
        fi_watch_memory();
        atexit(fi_dump_atexit);
        return;
    }
    char buf[128];
    if (strlen(spec) >= sizeof buf)
        fi_bad_env(spec, "spec too long");
    memcpy(buf, spec, strlen(spec) + 1u);
    char *c1 = strchr(buf, ':');
    if (c1 == NULL)
        fi_bad_env(spec, "missing ':N:action'");
    *c1++ = '\0';
    char *c2 = strchr(c1, ':');
    if (c2 == NULL)
        fi_bad_env(spec, "missing ':action'");
    *c2++ = '\0';
    char *c3 = strchr(c2, ':');
    int sticky = 0;
    if (c3 != NULL) {
        *c3++ = '\0';
        if (strcmp(c3, "sticky") != 0)
            fi_bad_env(spec, "expected 'sticky' as 4th field");
        sticky = 1;
    }

    enum fi_class cls = FI_CLASS_N;
    if (strcmp(buf, "alloc") == 0)
        cls = FI_ALLOC;
    else if (strcmp(buf, "pread") == 0)
        cls = FI_PREAD;
    else if (strcmp(buf, "write") == 0)
        cls = FI_WRITE;
    else if (strcmp(buf, "fsync_file") == 0)
        cls = FI_FSYNC_FILE;
    else if (strcmp(buf, "fsync_dir") == 0)
        cls = FI_FSYNC_DIR;
    else if (strcmp(buf, "rename") == 0)
        cls = FI_RENAME;
    else if (strcmp(buf, "thread") == 0)
        cls = FI_THREAD;
    else if (strcmp(buf, "tmpfile") == 0)
        cls = FI_TMPFILE;
    else if (strcmp(buf, "accept") == 0)
        cls = FI_ACCEPT;
    if (cls == FI_CLASS_N)
        fi_bad_env(spec, "unknown fault class");

    if (c1[0] < '0' || c1[0] > '9')
        fi_bad_env(spec, "N must be a positive decimal integer");
    errno = 0;
    char *endp = NULL;
    unsigned long long n_ull = strtoull(c1, &endp, 10);
    if (errno != 0 || endp == c1 || *endp != '\0' || n_ull == 0ull)
        fi_bad_env(spec, "invalid positive integer N");
    uint64_t n = (uint64_t)n_ull;

    enum fi_action act = FI_ACT_NONE;
    if (strcmp(c2, "enomem") == 0)
        act = FI_ACT_ENOMEM;
    else if (strcmp(c2, "eio") == 0)
        act = FI_ACT_EIO;
    else if (strcmp(c2, "enospc") == 0)
        act = FI_ACT_ENOSPC;
    else if (strcmp(c2, "erofs") == 0)
        act = FI_ACT_EROFS;
    else if (strcmp(c2, "einval") == 0)
        act = FI_ACT_EINVAL;
    else if (strcmp(c2, "eintr") == 0)
        act = FI_ACT_EINTR;
    else if (strcmp(c2, "short") == 0)
        act = FI_ACT_SHORT;
    else if (strcmp(c2, "eof") == 0)
        act = FI_ACT_EOF;
    else if (strcmp(c2, "flip") == 0)
        act = FI_ACT_FLIP;
    else if (strcmp(c2, "once") == 0)
        act = FI_ACT_ONCE;
    else if (strcmp(c2, "kill_before") == 0)
        act = FI_ACT_KILL_BEFORE;
    else if (strcmp(c2, "kill_after") == 0)
        act = FI_ACT_KILL_AFTER;
    else if (strcmp(c2, "term_after") == 0)
        act = FI_ACT_TERM_AFTER;
    else if (strcmp(c2, "slow") == 0)
        act = FI_ACT_SLOW;
    else if (strcmp(c2, "emfile") == 0)
        act = FI_ACT_EMFILE;
    else if (strcmp(c2, "ehostunreach") == 0)
        act = FI_ACT_EHOSTUNREACH;
    if (act == FI_ACT_NONE || !action_valid_for_class(cls, act))
        fi_bad_env(spec, "unsupported action for class");
    if (act == FI_ACT_EINTR && sticky)
        fi_bad_env(spec, "sticky EINTR would retry forever");
    fi_arm(cls, n, sticky, act);
}

/* ---- Hooked Implementations of src/sys.h ---- */

void *sys_malloc(size_t size)
{
    if (fi_alloc_step(size) != FI_ACT_NONE) {
        errno = ENOMEM;
        return NULL;
    }
    return took(malloc(size), size);
}

void *sys_calloc(size_t nmemb, size_t size)
{
    if (fi_alloc_step(nmemb * size) != FI_ACT_NONE) {
        errno = ENOMEM;
        return NULL;
    }
    return took(calloc(nmemb, size), nmemb * size);
}

void *sys_realloc(void *ptr, size_t size)
{
    if (fi_alloc_step(size) != FI_ACT_NONE) {
        /* C11 §7.22.3.5: original block remains valid and unfreed on failure. */
        errno = ENOMEM;
        return NULL;
    }
    const size_t before = gave(ptr);
    void *now = realloc(ptr, size);
    if (now == NULL)
        (void)took(ptr, before);
    else if (atomic_load(&g_watch) != 0) /* for a moment there may have been both */
        atomic_fetch_add(&g_held, (int64_t)before);
    if (now != NULL)
        (void)took(now, size);
    if (now != NULL && atomic_load(&g_watch) != 0)
        atomic_fetch_sub(&g_held, (int64_t)before);
    return now;
}

char *sys_strdup(const char *s)
{
    if (fi_step(FI_ALLOC) != FI_ACT_NONE) {
        errno = ENOMEM;
        return NULL;
    }
    return took(strdup(s), strlen(s) + 1u);
}

int sys_posix_memalign(void **memptr, size_t alignment, size_t size)
{
    if (fi_alloc_step(size) != FI_ACT_NONE)
        return ENOMEM; /* POSIX: positive error code, *memptr untouched */
    const int rc = posix_memalign(memptr, alignment, size);
    if (rc == 0)
        (void)took(*memptr, size);
    return rc;
}

int sys_fstat(int fd, struct stat *st)
{
    const enum fi_action act = fi_step(FI_STAT);
    if (act != FI_ACT_NONE) {
        errno = action_errno(act, EIO);
        return -1;
    }
    return fstat(fd, st);
}

int sys_accept(int listener)
{
    const enum fi_action act = fi_step(FI_ACCEPT);
    if (act == FI_ACT_NONE)
        return accept(listener, NULL, NULL);
    if (act == FI_ACT_EHOSTUNREACH)
        (void)close(accept(listener, NULL, NULL));
    errno = action_errno(act, EMFILE);
    return -1;
}

int64_t sys_long_ns = 30000000; /* or what GPSTILES_LONG_MS says */
const char *sys_cpu_max = ""; /* or what GPSTILES_CPU_MAX says */

int sys_clock_gettime(clockid_t id, struct timespec *t)
{
    const enum fi_action act = fi_step(FI_CLOCK);
    const int rc = clock_gettime(id, t);
    t->tv_sec += act == FI_ACT_LATE ? 3600 : 0;
    return rc;
}

ssize_t sys_pread(int fd, void *buf, size_t count, off_t offset)
{
    enum fi_action act = fi_step(FI_PREAD);
    if (g_pread_hook != NULL)
        g_pread_hook(fi_calls(FI_PREAD), g_pread_hook_ctx);
    if (act == FI_ACT_EIO || act == FI_ACT_ESTALE || act == FI_ACT_EINTR) {
        errno = action_errno(act, EIO);
        return -1;
    }
    if (act == FI_ACT_EOF)
        return 0;
    if (act == FI_ACT_SLOW)
        nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    if (act == FI_ACT_SHORT) {
        if (count > 1u)
            return pread(fd, buf, count / 2u, offset);
        errno = EINTR;
        return -1;
    }
    ssize_t got = pread(fd, buf, count, offset);
    if (got > 0)
        atomic_fetch_add(&g_pread_bytes, (uint64_t)got);
    return got;
}

size_t sys_fread(void *ptr, size_t size, size_t nmemb, FILE *stream)
{
    int perr = 0;
    if (stream != stdin && poison_check(stream, &perr)) {
        errno = perr;
        return 0u;
    }
    if (stream != stdin) {
        enum fi_action act = fi_step(FI_PREAD);
        if (act == FI_ACT_EIO || act == FI_ACT_EINTR) {
            int e = action_errno(act, EIO);
            poison_mark(stream, e);
            errno = e;
            return 0u;
        }
        if (act == FI_ACT_EOF)
            return 0u;
        if (act == FI_ACT_SHORT) {
            size_t r = nmemb > 1u ? fread(ptr, size, nmemb / 2u, stream) : 0u;
            poison_mark(stream, EIO);
            errno = EIO;
            return r;
        }
    }
    return fread(ptr, size, nmemb, stream);
}

size_t sys_fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream)
{
    int perr = 0;
    if (stream != stdout && stream != stderr && poison_check(stream, &perr)) {
        errno = perr;
        return 0u;
    }
    if (stream != stdout && stream != stderr) {
        atomic_fetch_add(&g_fwrite_calls, 1u);
        enum fi_action act = fi_step(FI_WRITE);
        if (act == FI_ACT_KILL_BEFORE)
            raise(SIGKILL);
        if (act == FI_ACT_ENOSPC || act == FI_ACT_EIO) {
            int e = action_errno(act, ENOSPC);
            poison_mark(stream, e);
            errno = e;
            return 0u;
        }
        if (act == FI_ACT_SHORT) {
            if (nmemb > 1u) {
                size_t half = nmemb / 2u;
                size_t w = fwrite(ptr, size, half, stream);
                poison_mark(stream, ENOSPC);
                errno = ENOSPC;
                return w;
            }
            if (nmemb == 1u && size > 1u) {
                size_t partial = fwrite(ptr, 1u, size / 2u, stream);
                (void)partial;
            }
            poison_mark(stream, ENOSPC);
            errno = ENOSPC;
            return 0u;
        }
        if (act == FI_ACT_ONCE) {
            const size_t some = fwrite(ptr, size, nmemb / 2u, stream);
            errno = ENOSPC;
            return some;
        }
        size_t got = fwrite(ptr, size, nmemb, stream);
        if (act == FI_ACT_FLIP && got > 0u) {
            unsigned char last = (unsigned char)(((const unsigned char *)ptr)[got * size - 1u] ^ 1u);
            if (fseeko(stream, -1, SEEK_CUR) != 0 || fwrite(&last, 1u, 1u, stream) != 1u)
                abort();
        }
        if (act == FI_ACT_KILL_AFTER)
            raise(SIGKILL);
        return got;
    }
    return fwrite(ptr, size, nmemb, stream);
}

int sys_fflush(FILE *stream)
{
    int perr = 0;
    if (stream != NULL && stream != stdout && stream != stderr && poison_check(stream, &perr)) {
        errno = perr;
        return EOF;
    }
    if (stream != NULL && stream != stdout && stream != stderr) {
        atomic_fetch_add(&g_fflush_calls, 1u);
        enum fi_action act = fi_step(FI_WRITE);
        if (act == FI_ACT_KILL_BEFORE)
            raise(SIGKILL);
        if (act == FI_ACT_ENOSPC || act == FI_ACT_EIO || act == FI_ACT_SHORT || act == FI_ACT_ONCE) {
            int e = action_errno(act, ENOSPC);
            poison_mark(stream, e);
            errno = e;
            return EOF;
        }
        int rc = fflush(stream);
        if (act == FI_ACT_KILL_AFTER)
            raise(SIGKILL);
        return rc;
    }
    return fflush(stream);
}

int sys_fclose(FILE *stream)
{
    int perr = 0;
    int was_poisoned = poison_clear(stream, &perr);
    int rc = fclose(stream);
    if (was_poisoned) {
        errno = perr;
        return EOF;
    }
    return rc;
}

int sys_ferror(FILE *stream)
{
    return ferror(stream) || poison_check(stream, NULL);
}

FILE *sys_tmpfile(void)
{
    enum fi_action act = fi_step(FI_TMPFILE);
    if (act != FI_ACT_NONE) {
        errno = action_errno(act, ENOSPC);
        return NULL;
    }
    return tmpfile();
}

int sys_fsync(int fd)
{
    struct stat st;
    int is_dir = (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode));
    enum fi_class cls = is_dir ? FI_FSYNC_DIR : FI_FSYNC_FILE;
    enum fi_action act = fi_step(cls);
    if (act == FI_ACT_KILL_BEFORE)
        raise(SIGKILL);
    if (act == FI_ACT_EIO || act == FI_ACT_ENOSPC || act == FI_ACT_EROFS || act == FI_ACT_EINVAL) {
        errno = action_errno(act, EIO);
        return -1;
    }
    int rc = fsync(fd);
    if (is_dir && rc == 0)
        atomic_store(&g_dir_synced, 1);
    if (act == FI_ACT_KILL_AFTER)
        raise(SIGKILL);
    return rc;
}

int sys_fseeko(FILE *stream, off_t offset, int whence)
{
    int perr = 0;
    if (stream != NULL && poison_check(stream, &perr)) {
        errno = perr;
        return -1;
    }
    return fseeko(stream, offset, whence);
}

int sys_ftruncate(int fd, off_t length)
{
    enum fi_action act = fi_step(FI_WRITE);
    if (act == FI_ACT_KILL_BEFORE)
        raise(SIGKILL);
    if (act == FI_ACT_ENOSPC || act == FI_ACT_EIO || act == FI_ACT_SHORT) {
        errno = action_errno(act, EIO);
        return -1;
    }
    int rc = ftruncate(fd, length);
    if (act == FI_ACT_KILL_AFTER)
        raise(SIGKILL);
    return rc;
}

int sys_renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath)
{
    enum fi_action act = fi_step(FI_RENAME);
    if (act == FI_ACT_KILL_BEFORE)
        raise(SIGKILL);
    if (act == FI_ACT_EIO || act == FI_ACT_ENOSPC || act == FI_ACT_EROFS) {
        errno = action_errno(act, EIO);
        return -1;
    }
    int rc = renameat(olddirfd, oldpath, newdirfd, newpath);
    size_t len = strlen(newpath);
    if (len < 5u || strcmp(newpath + len - 5u, ".gpsm") != 0)
        atomic_store(&g_dir_synced, 0);
    else if (rc == 0 && !atomic_load(&g_dir_synced))
        atomic_fetch_add(&g_unsafe_commits, 1u);
    if (act == FI_ACT_KILL_AFTER || act == FI_ACT_TERM_AFTER)
        raise(act == FI_ACT_KILL_AFTER ? SIGKILL : SIGTERM);
    return rc;
}

int sys_linkat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath, int flags)
{
    const enum fi_action act = fi_step(FI_LINK);
    if (act != FI_ACT_NONE) {
        errno = action_errno(act, EIO);
        return -1;
    }
    return linkat(olddirfd, oldpath, newdirfd, newpath, flags);
}

FILE *sys_fdopen(int fd, const char *mode)
{
    enum fi_action act = fi_step(FI_ALLOC);
    if (act != FI_ACT_NONE) {
        errno = action_errno(act, ENOMEM);
        return NULL;
    }
    return fdopen(fd, mode);
}

int sys_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*start_routine)(void *), void *arg)
{
    if (atomic_load(&g_fi_force_1thread) != 0)
        return EAGAIN;
    if (fi_step(FI_THREAD) != FI_ACT_NONE)
        return EAGAIN;
    return pthread_create(thread, attr, start_routine, arg);
}
