/* threadctx.c: makes and frees each thread's context (threadctx.h). */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdlib.h>

#include "sys.h"
#include "threadctx.h"

#ifndef LOOKS_AT_ONCE
#define LOOKS_AT_ONCE 16u /* of an answer's looks into the cache, one in so many costs a look at the clock, too */
#endif

enum { KEY_NONE, KEY_BEING_MADE, KEY_READY };

static pthread_key_t g_key;
static _Atomic int g_key_state; /* zero-initialized, unlike pthread_once_t on macOS: costs no bytes in the program */
static _Atomic int g_holds_locked;
static uint32_t g_holds;

static void threadctx_destroy(void *ptr)
{
    struct threadctx *t = ptr;
    if (t == NULL)
        return;
    for (int i = 0; i < THREADCTX_SLOTS; i++) {
        if (t->scratch[i] != NULL)
            t->destroy[i](t->scratch[i]);
    }
    free(t);
}

/* 1 once the key exists. If it can't be made now (the process has no key left), the next call tries again. */
static int key_ready(void)
{
    for (;;) {
        if (atomic_load_explicit(&g_key_state, memory_order_acquire) == KEY_READY)
            return 1;
        int none = KEY_NONE;
        if (atomic_compare_exchange_strong(&g_key_state, &none, KEY_BEING_MADE)) {
            int made = pthread_key_create(&g_key, threadctx_destroy) == 0;
            atomic_store_explicit(&g_key_state, made ? KEY_READY : KEY_NONE, memory_order_release);
            return made;
        }
        sched_yield(); /* another thread is making it right now */
    }
}

struct threadctx *threadctx_peek(void)
{
    return atomic_load_explicit(&g_key_state, memory_order_acquire) == KEY_READY ? pthread_getspecific(g_key) : NULL;
}

struct threadctx *threadctx_get(void)
{
    struct threadctx *t = threadctx_peek();
    if (t != NULL || !key_ready())
        return t;
    t = sys_calloc(1, sizeof *t);
    if (t != NULL && pthread_setspecific(g_key, t) != 0) {
        free(t);
        t = NULL;
    }
    return t;
}

int threadctx_keep(enum threadctx_slot slot, void *ptr, void (*destroy)(void *))
{
    struct threadctx *t = threadctx_get();
    if (t == NULL || t->scratch[slot] != NULL)
        return -1;
    t->scratch[slot] = ptr;
    t->destroy[slot] = destroy;
    return 0;
}

void *threadctx_scratch(enum threadctx_slot slot)
{
    struct threadctx *t = threadctx_get();
    return t != NULL ? t->scratch[slot] : NULL;
}

void threadctx_end(void)
{
    struct threadctx *t = threadctx_peek();
    if (t != NULL) {
        (void)pthread_setspecific(g_key, NULL);
        threadctx_destroy(t);
    }
}

#if !defined(GPSTILES_LIB) && !defined(GPSTILES_WASM)
static int64_t now_ns(void)
{
    struct timespec t;
    (void)sys_clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

void threadctx_ask_later(int64_t ns, int (*may_go_on)(void *ctx), void *ctx)
{
    struct threadctx *const t = threadctx_get();
    if (t == NULL)
        return;
    t->may_go_on = may_go_on;
    t->ctx = ctx;
    t->ask_at = now_ns() + ns;
    t->ended = 0;
}

int threadctx_ended(int read)
{
    struct threadctx *const t = threadctx_peek();
    if (t == NULL || t->may_go_on == NULL || (!t->ended && ((!read && ++t->looks % LOOKS_AT_ONCE != 0u) || now_ns() < t->ask_at)))
        return 0;
    if (!t->ended && t->may_go_on(t->ctx))
        t->may_go_on = NULL;
    else
        t->ended = 1;
    return t->ended;
}
#endif

struct threadctx *threadctx_new(void)
{
    return sys_calloc(1, sizeof(struct threadctx));
}

void threadctx_free(struct threadctx *t)
{
    threadctx_destroy(t);
}

int threadctx_swap(struct threadctx *t, struct threadctx **before)
{
    if (!key_ready())
        return -1;
    *before = pthread_getspecific(g_key);
    return pthread_setspecific(g_key, t) == 0 ? 0 : -1;
}

static void lock_holds(void)
{
    while (atomic_exchange_explicit(&g_holds_locked, 1, memory_order_acquire) != 0)
        sched_yield();
}

int threadctx_hold(void)
{
    lock_holds();
    const int ready = key_ready();
    g_holds += (uint32_t)ready;
    atomic_store_explicit(&g_holds_locked, 0, memory_order_release);
    return ready ? 0 : -1;
}

void threadctx_drop(void)
{
    lock_holds();
    if (--g_holds == 0u) {
        const pthread_key_t key = g_key;
        atomic_store_explicit(&g_key_state, KEY_NONE, memory_order_release);
        (void)pthread_key_delete(key);
    }
    atomic_store_explicit(&g_holds_locked, 0, memory_order_release);
}
