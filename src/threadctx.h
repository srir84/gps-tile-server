/* threadctx.h: the one context each thread keeps: scratch it reuses between queries (cursors, count grid,
 * interval buffer, PNG encoder), its last error text and its EXPLAIN counters, all behind a single pthread key.
 * No _Thread_local, static initializer or atexit() anywhere. The program never deletes the key; libgpstiles, which can be
 * unloaded, does it when nothing is open any more, and lends its threads a context only for the time of a call. */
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
    int last_errno; /* that came with it, or 0 */
    int waited;     /* a read had to wait for the disk (ahead.h) */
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

/* ---- For the library (step 43) ---- */

/* A context that belongs to no thread yet, or NULL; and its end. */
struct threadctx *threadctx_new(void);
void threadctx_free(struct threadctx *t);
/* Gives the calling thread the context `t` (NULL: none) and puts the one it had into *before. 0, or -1: nothing changed. */
int threadctx_swap(struct threadctx *t, struct threadctx **before);
/* The pthread key exists from the first hold (0, or -1 if the process has none left) to the drop that matches it. */
int threadctx_hold(void);
void threadctx_drop(void);

#endif
