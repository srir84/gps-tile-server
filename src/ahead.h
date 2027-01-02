/* ahead.h: reading ahead (step 47). A question about a file knows many of its reads before it makes the first of them. If the disk has
 * to be waited for, the system gets to know of them all at once and fetches them side by side; if the bytes are in memory anyway, saying
 * so would only take time. Which of the two it is, the reads themselves tell. No answer depends on any of this. */
#ifndef AHEAD_H
#define AHEAD_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "sys.h"

/* What will be read soon, said in pieces: `add` for each, in ascending order (neighbours go together), and `end` after the last. */
struct ahead {
    int fd;
    uint64_t off, end; /* not said yet */
};

#ifndef GPSTILES_WASM
/* pread(), which also notes whether the disk had to be waited for. Once this thread's answer has been told to end (threadctx_ask_later()) it reads nothing: -1 and ECANCELED, and nothing is said ahead. */
ssize_t ahead_pread(int fd, void *buf, size_t size, off_t off);

/* 1 if a read of this thread had to wait for the disk since this was last asked. */
int ahead_due(void);

void ahead_add(struct ahead *a, uint64_t off, uint64_t size);
void ahead_end(struct ahead *a);

/* For tests: `seen` hears of all that is said (1) and read (0), and of a read it tells whether that had to wait. NULL: the clock does. */
void ahead_watch_for_test(int (*seen)(int said, uint64_t off, uint64_t size));
#else /* the browser reader has its own way (wasm/remote.c) */
#define ahead_pread sys_pread
#define ahead_due() 0
static inline void ahead_add(struct ahead *a, uint64_t off, uint64_t size)
{
    (void)a, (void)off, (void)size;
}
#define ahead_end(a) ((void)(a))
#endif
#endif
