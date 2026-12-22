/* parallel.h: independent jobs on several threads (step 41). */
#ifndef PARALLEL_H
#define PARALLEL_H

#include <stddef.h>

/* Calls job(ctx, i) once for each i below `jobs`, on one thread per processor (8 at most), this one among them, and returns
 * when all have returned. Where no thread can be made, this one does the work alone. */
void parallel_run(size_t jobs, void (*job)(void *ctx, size_t i), void *ctx);

#endif
