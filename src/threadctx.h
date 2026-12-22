/* threadctx.h: the one context each thread keeps: scratch it reuses between queries (cursors, count grid,
 * interval buffer, PNG encoder), its last error text and its EXPLAIN counters, all behind a single pthread key.
 * No _Thread_local, static initializer or atexit() anywhere. The key is never deleted: a library that can be unloaded
 * will need a call for that first (step 43). */
#ifndef THREADCTX_H
#define THREADCTX_H

#include "tilefile.h"

enum threadctx_slot {
    THREADCTX_GPT2_CURSOR,
    THREADCTX_WM_CURSOR,
    THREADCTX_COUNTS,
    THREADCTX_INTERVALS,
    THREADCTX_PNG,
    THREADCTX_SLOTS
};

struct threadctx {
    struct tilefile_explain explain;
    char last_error[192];
    void *scratch[THREADCTX_SLOTS];
    void (*destroy[THREADCTX_SLOTS])(void *); /* frees the matching scratch */
};

/* The calling thread's context, made on first use. NULL only when it can't be allocated: callers then
 * use the heap for this one query and drop the counters. */
struct threadctx *threadctx_get(void);

/* The same, but only if the thread has one already: never makes it. */
struct threadctx *threadctx_peek(void);

/* Gives `ptr` to the calling thread's context, which frees it with `destroy` when the thread ends.
 * Returns 0, or -1 (nothing kept, `ptr` stays the caller's) when the thread has no context or the slot is taken. */
int threadctx_keep(enum threadctx_slot slot, void *ptr, void (*destroy)(void *));

/* The scratch kept in `slot`, or NULL. */
void *threadctx_scratch(enum threadctx_slot slot);

/* Frees the calling thread's context now. Threads that end do this by themselves; the main thread,
 * which returns from main() instead, calls it last. Using the context again afterwards makes a new one. */
void threadctx_end(void);

#endif
