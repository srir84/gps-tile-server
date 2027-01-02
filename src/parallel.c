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

#ifndef GPSTILES_LIB
/* With `more` threads beside this one. */
static void run_with(struct work *w, size_t more)
{
    pthread_t thread[RADIX_MAX_THREADS];
    size_t started = 0u;
    if (more > 0u) {
        sigset_t before;
        temp_hold_signals(&before); /* they are for the main thread */
        while (started < more && sys_pthread_create(&thread[started], NULL, work_main, w) == 0)
            started++;
        pthread_sigmask(SIG_SETMASK, &before, NULL);
    }
    work_main(w);
    for (size_t i = 0u; i < started; i++)
        pthread_join(thread[i], NULL);
}
#endif

void parallel_run(size_t jobs, void (*job)(void *ctx, size_t i), void *ctx)
{
    struct work w = {.jobs = jobs, .job = job, .ctx = ctx};
#ifdef GPSTILES_LIB /* a library starts no threads in somebody else's program */
    work_main(&w);
#else
    const size_t threads = radix_default_threads();
    run_with(&w, jobs == 0u ? 0u : (threads < jobs ? threads : jobs) - 1u);
#endif
}

void parallel_answer(size_t jobs, void (*job)(void *ctx, size_t i), void *ctx)
{
    struct work w = {.jobs = jobs, .job = job, .ctx = ctx};
#ifdef GPSTILES_LIB
    work_main(&w);
#else
    static _Atomic unsigned busy; /* threads that work for such calls now, the callers' own among them */
    const unsigned most = radix_processors(NULL) / 2u, want = jobs == 0u ? 0u : jobs < RADIX_MAX_THREADS ? (unsigned)jobs - 1u : RADIX_MAX_THREADS - 1u;
    unsigned now = atomic_fetch_add(&busy, 1u) + 1u, more;
    do {
        more = now >= most ? 0u : want < most - now ? want : most - now;
    } while (more > 0u && !atomic_compare_exchange_weak(&busy, &now, now + more));
    run_with(&w, more);
    atomic_fetch_sub(&busy, more + 1u);
#endif
}
