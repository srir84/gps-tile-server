/* ahead.c: reading ahead (ahead.h). */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE /* F_RDADVISE */
#else
#define _POSIX_C_SOURCE 200809L
#endif
#include "ahead.h"

#include <errno.h>
#include <fcntl.h>
#include <time.h>

#include "threadctx.h"

enum {
    MEMORY_NS = 40000, /* a read from memory takes 1 to 10 us, one from a fast disk 60 or more */
    GAP = 16384,       /* so many bytes between two pieces are read along with them */
    PIECE = 131072     /* Linux doesn't take more at once */
};

static int (*watcher)(int said, uint64_t off, uint64_t size);

void ahead_watch_for_test(int (*seen)(int said, uint64_t off, uint64_t size))
{
    watcher = seen;
}

ssize_t ahead_pread(int fd, void *buf, size_t size, off_t off)
{
    struct timespec a, b;
    if (threadctx_ended(1)) {
        errno = ECANCELED;
        return -1;
    }
    clock_gettime(CLOCK_MONOTONIC, &a);
    const ssize_t got = sys_pread(fd, buf, size, off);
    if (got < 0) /* errno says why, and stays as it is */
        return got;
    clock_gettime(CLOCK_MONOTONIC, &b);
    int waited = (int64_t)(b.tv_sec - a.tv_sec) * 1000000000 + b.tv_nsec - a.tv_nsec > MEMORY_NS + (int64_t)(size / 2u);
    if (watcher != NULL)
        waited = watcher(0, (uint64_t)off, size);
    struct threadctx *t = waited ? threadctx_peek() : NULL;
    if (t != NULL)
        t->waited = 1;
    return got;
}

int ahead_due(void)
{
    struct threadctx *t = threadctx_peek();
    if (t == NULL || !t->waited)
        return 0;
    t->waited = 0;
    return 1;
}

void ahead_end(struct ahead *a)
{
    for (; a->off < a->end; a->off += PIECE) {
        const uint64_t size = a->end - a->off < PIECE ? a->end - a->off : PIECE;
#if defined(__APPLE__)
        struct radvisory soon = {.ra_offset = (off_t)a->off, .ra_count = (int)size};
        (void)fcntl(a->fd, F_RDADVISE, &soon);
#elif defined(POSIX_FADV_WILLNEED)
        (void)posix_fadvise(a->fd, (off_t)a->off, (off_t)size, POSIX_FADV_WILLNEED);
#endif
        if (watcher != NULL)
            (void)watcher(1, a->off, size);
    }
}

void ahead_add(struct ahead *a, uint64_t off, uint64_t size)
{
    const struct threadctx *const t = threadctx_peek();
    if (t != NULL && t->ended) /* then the cache says of everything that it isn't there, and nobody is going to read it now */
        return;
    if (a->off == a->end || off < a->off || off > a->end + GAP) {
        ahead_end(a);
        a->off = off;
    }
    a->end = off + size;
}
