/* threadctx.c: makes and frees each thread's context (threadctx.h). */
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdlib.h>

#include "sys.h"
#include "threadctx.h"

enum { KEY_NONE, KEY_BEING_MADE, KEY_READY };

static pthread_key_t g_key;
static _Atomic int g_key_state; /* zero-initialized, unlike pthread_once_t on macOS: costs no bytes in the program */

static void threadctx_destroy(void *ptr)
{
    struct threadctx *t = ptr;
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
