/* parallel.c: runs independent jobs on several threads (parallel.h). */
#define _POSIX_C_SOURCE 200809L
#include "parallel.h"

#include <pthread.h>
#include <stdatomic.h>

#include "radix.h"
#include "sys.h"
#include "tempfile.h"

struct work {
    size_t jobs;
    void (*job)(void *ctx, size_t i);
    void *ctx;
    _Atomic size_t next;
};

static void *work_main(void *arg)
{
    struct work *w = arg;
    size_t i;
    while ((i = atomic_fetch_add_explicit(&w->next, 1u, memory_order_relaxed)) < w->jobs)
        w->job(w->ctx, i);
    return NULL;
}

void parallel_run(size_t jobs, void (*job)(void *ctx, size_t i), void *ctx)
{
    struct work w = {.jobs = jobs, .job = job, .ctx = ctx};
#ifdef GPSTILES_LIB /* a library starts no threads in somebody else's program */
    work_main(&w);
#else
    pthread_t thread[RADIX_MAX_THREADS];
    size_t threads = radix_default_threads(), started = 0u;
    if (threads > jobs)
        threads = jobs;
    if (threads > 1u) {
        sigset_t before;
        temp_hold_signals(&before); /* they are for the main thread */
        while (started + 1u < threads && sys_pthread_create(&thread[started], NULL, work_main, &w) == 0)
            started++;
        pthread_sigmask(SIG_SETMASK, &before, NULL);
    }
    work_main(&w);
    for (size_t i = 0u; i < started; i++)
        pthread_join(thread[i], NULL);
#endif
}
