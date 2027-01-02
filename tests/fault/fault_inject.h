/* fault_inject.h: SQLite-style Nth-fault injection control API for tests/fault/ binaries only
 * (DESIGN §12.9, step 29). Never linked into production build/gpstiles. */
#ifndef FAULT_INJECT_H
#define FAULT_INJECT_H

#include <stddef.h>
#include <stdint.h>

enum fi_class {
    FI_ALLOC = 0,
    FI_PREAD,
    FI_WRITE,
    FI_FSYNC_FILE,
    FI_FSYNC_DIR,
    FI_RENAME,
    FI_THREAD,
    FI_TMPFILE,
    FI_STAT, /* fstat() */
    FI_LINK, /* linkat(): not every file system has links */
    FI_CLOCK, /* each look of an answer at the clock (threadctx.c) */
    FI_ACCEPT,
    FI_CLASS_N
};

enum fi_action {
    FI_ACT_NONE = 0,
    FI_ACT_ENOMEM,
    FI_ACT_EIO,
    FI_ACT_ESTALE, /* a file on a network drive that isn't there any more */
    FI_ACT_ENOSPC,
    FI_ACT_EROFS,
    FI_ACT_EINVAL,
    FI_ACT_EINTR,
    FI_ACT_SHORT,
    FI_ACT_EOF,
    FI_ACT_FLIP, /* one bit of what is written changes, and nobody is told */
    FI_ACT_ONCE, /* half of one write is lost, and all writes and flushes after it work: only a look at its result tells */
    FI_ACT_KILL_BEFORE,
    FI_ACT_KILL_AFTER,
    FI_ACT_TERM_AFTER, /* SIGTERM, which a program may handle or hold back */
    FI_ACT_SLOW,       /* a read that takes a millisecond, and is right */
    FI_ACT_LATE,       /* an hour later than it is */
    FI_ACT_EMFILE,     /* no more files: the connection goes on waiting */
    FI_ACT_EHOSTUNREACH /* Linux tells so of a connection that broke before it was accepted */
};

void fi_reset_all(void);
void fi_arm(enum fi_class cls, uint64_t fail_at_n, int sticky, enum fi_action act);
void fi_set_force_single_thread(int enable);
void fi_set_pread_hook(void (*fn)(uint64_t call_n, void *ctx), void *ctx);
void fi_disarm(void);
uint64_t fi_calls(enum fi_class cls);
uint64_t fi_injected(enum fi_class cls);
/* The most bytes that were asked for at once since fi_reset_all(). */
size_t fi_most_bytes(void);
/* From fi_watch_memory() on: the most bytes that the program held at a time, besides those that it held before. */
void fi_watch_memory(void);
size_t fi_most_held(void);
/* What it still holds of that. Less than 0: it has given back more than it took since then. */
int64_t fi_still_held(void);
void fi_free(void *ptr); /* what free() is in the files that are built for faults (Makefile), so that what is given back is counted, too */
/* Manifests (*.gpsm) renamed into place while the folder's names, those of their segments among them, weren't synced. */
uint64_t fi_unsafe_commits(void);

#endif /* FAULT_INJECT_H */
