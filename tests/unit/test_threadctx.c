/* Unit tests for src/threadctx.c (step 40): one context per thread, made safely by the first threads to ask,
 * private to each, and freed exactly once. Runs first in main.c, so the race to make the key is a real one. */
#include "suites.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "threadctx.h"

#define THREADS 8

static _Atomic int g_running, g_wrote, g_freed; /* g_running: how many threads take part, set once all are started */
static _Atomic uint64_t g_freed_sum;

struct worker {
    uint64_t id; /* 1..THREADS */
    int ok;
};

static void count_free(void *ptr)
{
    atomic_fetch_add(&g_freed_sum, ((struct worker *)ptr)->id);
    atomic_fetch_add(&g_freed, 1);
}

static void wait_until(_Atomic int *counter, int value)
{
    while (atomic_load(counter) < value)
        sched_yield();
}

static void *use_context(void *arg)
{
    struct worker *w = arg;
    wait_until(&g_running, 1); /* all at once: they race to make the key */
    struct threadctx *mine = threadctx_get();
    char want[32];
    snprintf(want, sizeof want, "t%d: broken", (int)w->id);
    char source[8];
    snprintf(source, sizeof source, "t%d", (int)w->id);
    tilefile_record_error(source, "broken", 0u, 0, 0);
    tilefile_explain_inc_ranks(w->id * 1000u);
    int kept = mine != NULL && threadctx_scratch(THREADCTX_COUNTS) == NULL &&
               threadctx_keep(THREADCTX_COUNTS, w, count_free) == 0;
    atomic_fetch_add(&g_wrote, 1);
    wait_until(&g_wrote, atomic_load(&g_running)); /* every thread has written its own: now nothing may have changed */
    struct tilefile_explain ex;
    tilefile_explain_get(&ex);
    w->ok = kept && threadctx_get() == mine && threadctx_scratch(THREADCTX_COUNTS) == w &&
            strcmp(tilefile_last_error(), want) == 0 && ex.ranks == w->id * 1000u && ex.edges == 0u;
    return NULL;
}

static void no_op(void *ptr)
{
    (void)ptr;
}

/* The key can't be made while the process has none left; that must not be remembered once one is free again. */
static void a_context_works_again_once_a_key_is_free(void)
{
    static pthread_key_t keys[4096];
    size_t n = 0;
    while (n < sizeof keys / sizeof keys[0] && pthread_key_create(&keys[n], no_op) == 0)
        n++;
    int without = n > 0 && n < sizeof keys / sizeof keys[0] && threadctx_get() == NULL && threadctx_get() == NULL &&
                  threadctx_scratch(THREADCTX_PNG) == NULL && threadctx_keep(THREADCTX_PNG, keys, no_op) != 0 &&
                  tilefile_last_error()[0] == '\0';
    threadctx_end();
    for (size_t i = 0; i < n; i++)
        pthread_key_delete(keys[i]);
    CHECK(without);
}

static void threads_get_their_own_context_and_free_it_once(void)
{
    pthread_t tid[THREADS];
    struct worker w[THREADS];
    int started = 0;
    while (started < THREADS) {
        w[started] = (struct worker){.id = (uint64_t)started + 1u};
        if (pthread_create(&tid[started], NULL, use_context, &w[started]) != 0)
            break;
        started++;
    }
    atomic_store(&g_running, started);
    for (int i = 0; i < started; i++)
        CHECK(pthread_join(tid[i], NULL) == 0);
    CHECK(started == THREADS);
    for (int i = 0; i < THREADS; i++)
        CHECK(w[i].ok);
    CHECK_EQ_U64(THREADS, (uint64_t)atomic_load(&g_freed));
    CHECK_EQ_U64(THREADS * (THREADS + 1) / 2, atomic_load(&g_freed_sum));
}

static void ending_a_context_frees_its_scratch_and_starts_afresh(void)
{
    struct worker w = {.id = 100u};
    int before = atomic_load(&g_freed);
    threadctx_end(); /* nothing yet, or what an earlier test left: both are fine */
    threadctx_end();
    CHECK(threadctx_peek() == NULL && threadctx_scratch(THREADCTX_PNG) == NULL && threadctx_peek() != NULL);
    CHECK(threadctx_keep(THREADCTX_PNG, &w, count_free) == 0);
    struct worker second = {.id = 1000u};
    CHECK(threadctx_keep(THREADCTX_PNG, &second, count_free) == -1 && threadctx_scratch(THREADCTX_PNG) == &w);
    tilefile_record_error("main", "broken", 0u, 0, 0);
    tilefile_explain_inc_edges(5u);
    CHECK(atomic_load(&g_freed) == before);
    threadctx_end();
    CHECK(atomic_load(&g_freed) == before + 1);
    struct tilefile_explain ex;
    tilefile_explain_get(&ex);
    CHECK(threadctx_scratch(THREADCTX_PNG) == NULL && tilefile_last_error()[0] == '\0' && ex.edges == 0u);
    threadctx_end();
    CHECK(atomic_load(&g_freed) == before + 1); /* never freed twice */
}

static int yes(void *asked)
{
    ++*(int *)asked;
    return 1;
}

static int no(void *asked)
{
    ++*(int *)asked;
    return 0;
}

static void who_looks_for_data_for_too_long_is_asked_once(void)
{
    int n = 0, more = 0;
    threadctx_end();
    threadctx_ask_later(0, no, &n);
    for (int i = 1; i < 16; i++) /* of the looks into the cache only each sixteenth one is worth a look at the clock */
        CHECK(!threadctx_ended(0) && n == 0);
    CHECK(threadctx_ended(0) && n == 1 && threadctx_peek()->ended);
    CHECK(threadctx_ended(0) && threadctx_ended(1) && n == 1); /* it stays so, and nobody is asked again */
    threadctx_ask_later(0, yes, &more); /* the next question */
    CHECK(!threadctx_peek()->ended && !threadctx_ended(1) && more == 1); /* each read of a file is worth it; and who may go on isn't asked again, either */
    for (int i = 0; i < 40; i++)
        CHECK(!threadctx_ended(0) && !threadctx_ended(1) && more == 1);
    threadctx_ask_later(INT64_C(3600000000000), no, &n); /* it isn't time yet */
    for (int i = 0; i < 40; i++)
        CHECK(!threadctx_ended(0) && !threadctx_ended(1) && n == 1);
    threadctx_ask_later(0, NULL, NULL);
    for (int i = 0; i < 40; i++)
        CHECK(!threadctx_ended(0) && !threadctx_ended(1) && n == 1);
}

const struct check_case threadctx_cases[] = {
    {"a_context_works_again_once_a_key_is_free",
     "one failed pthread_key_create() leaving every later query without counters, error texts and reusable buffers",
     a_context_works_again_once_a_key_is_free},
    {"threads_get_their_own_context_and_free_it_once",
     "two threads making the key at once, one thread seeing another's error text, counters or scratch, or a "
     "worker's scratch leaking (or being freed twice) when it ends",
     threads_get_their_own_context_and_free_it_once},
    {"ending_a_context_frees_its_scratch_and_starts_afresh",
     "the main thread's cursors and encoder leaking at exit, a double free, a second object in a slot leaking the first, or "
     "stale errors and counters in a new context",
     ending_a_context_frees_its_scratch_and_starts_afresh},
    {"who_looks_for_data_for_too_long_is_asked_once",
     "an answer whose data are all in the cache that is never asked whether it takes too long (step 52), one that is asked again and again, or one that goes on after a no; or the next answer, which ends "
     "because the one before it did",
     who_looks_for_data_for_too_long_is_asked_once},
};
const size_t threadctx_cases_count = sizeof threadctx_cases / sizeof threadctx_cases[0];
