/* cache.c: bounded, sharded, refcounted CLOCK checked-data cache declared in cache.h (step 25). */
#define _POSIX_C_SOURCE 200809L /* posix_memalign with -std=c11 */

#include "cache.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "sys.h"

#define SHARD_INIT_RING 64u
#define SHARD_INIT_BUCKETS 128u
#define ENTRY_HDR_ALIGN 64u

struct blkcache_entry {
    struct blkcache_key key;
    uint64_t hash;
    size_t payload_bytes;
    size_t alloc_bytes;
    _Atomic uint32_t refcnt; /* 1 owned by cache (while in shard) + 1 per active reader pin */
    uint8_t referenced;      /* CLOCK second-chance bit (protected strictly by shard->lock) */
    size_t ring_idx;         /* index in shard->ring while resident */
    struct blkcache_entry *hash_next;
};

#define ENTRY_PAYLOAD_OFF \
    (((sizeof(struct blkcache_entry) + ENTRY_HDR_ALIGN - 1u) / ENTRY_HDR_ALIGN) * ENTRY_HDR_ALIGN)

struct cache_shard {
    pthread_mutex_t lock;
    int lock_ready;
    size_t cap_bytes;
    size_t used_bytes;
    struct blkcache_entry **buckets;
    size_t bucket_cnt; /* power of 2 */
    struct blkcache_entry **ring;
    size_t ring_cap;
    size_t ring_cnt;
    size_t clock_hand;
    /* Lock-free relaxed telemetry mirrors updated under s->lock so /metrics never locks shards. */
    _Atomic uint64_t used_bytes_pub;
    _Atomic uint64_t entries_pub;
    _Atomic uint64_t hits;
    _Atomic uint64_t misses;
};

struct blkcache {
    size_t cap_bytes;
    struct cache_shard shards[BLKCACHE_SHARDS];
};

static _Atomic uint64_t g_last_ds_id; /* 0 = none given yet */

uint64_t blkcache_next_dataset_id(void)
{
    return atomic_fetch_add_explicit(&g_last_ds_id, 1u, memory_order_relaxed) + 1u;
}

static uint64_t splitmix64(uint64_t x)
{
    x += UINT64_C(0x9E3779B97F4A7C15);
    x = (x ^ (x >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94D049BB133111EB);
    return x ^ (x >> 31);
}

static uint64_t hash_key(struct blkcache_key k)
{
    uint64_t h = splitmix64(k.dataset_id ^ UINT64_C(0xA0761D6478BD642F));
    h ^= splitmix64((((uint64_t)k.section << 48) | ((uint64_t)k.level << 32)) ^ k.chunk_id);
    return splitmix64(h ^ (k.chunk_id * UINT64_C(0xE7037ED1A0B428DB)));
}

static int key_eq(struct blkcache_key a, struct blkcache_key b)
{
    return a.dataset_id == b.dataset_id && a.chunk_id == b.chunk_id && a.section == b.section && a.level == b.level;
}

static unsigned shard_of(uint64_t hash)
{
    return (unsigned)((hash ^ (hash >> 32)) & (BLKCACHE_SHARDS - 1u));
}

size_t blkcache_entry_bytes(size_t payload_bytes)
{
    if (payload_bytes > SIZE_MAX - ENTRY_PAYLOAD_OFF - ENTRY_HDR_ALIGN)
        return SIZE_MAX;
    size_t total = ENTRY_PAYLOAD_OFF + payload_bytes;
    return ((total + ENTRY_HDR_ALIGN - 1u) / ENTRY_HDR_ALIGN) * ENTRY_HDR_ALIGN;
}

struct blkcache_entry *blkcache_alloc(size_t payload_bytes)
{
    size_t aligned = blkcache_entry_bytes(payload_bytes);
    if (aligned == SIZE_MAX)
        return NULL;
    void *ptr = NULL;
    if (sys_posix_memalign(&ptr, ENTRY_HDR_ALIGN, aligned) != 0 || ptr == NULL)
        return NULL;
    struct blkcache_entry *e = ptr;
    memset(e, 0, sizeof *e);
    e->payload_bytes = payload_bytes;
    e->alloc_bytes = aligned;
    atomic_init(&e->refcnt, 1u);
    return e;
}

const void *blkcache_data(const struct blkcache_entry *e)
{
    return e != NULL ? (const unsigned char *)e + ENTRY_PAYLOAD_OFF : NULL;
}

void *blkcache_data_mut(struct blkcache_entry *e)
{
    return e != NULL ? (unsigned char *)e + ENTRY_PAYLOAD_OFF : NULL;
}

size_t blkcache_payload_bytes(const struct blkcache_entry *e)
{
    return e != NULL ? e->payload_bytes : 0u;
}

void blkcache_release(struct blkcache_entry *e)
{
    if (e == NULL)
        return;
    if (atomic_fetch_sub_explicit(&e->refcnt, 1u, memory_order_acq_rel) == 1u)
        free(e);
}

static void shard_destroy(struct cache_shard *s)
{
    if (s->ring != NULL) {
        for (size_t i = 0; i < s->ring_cnt; i++)
            blkcache_release(s->ring[i]);
        free(s->ring);
        s->ring = NULL;
    }
    free(s->buckets);
    s->buckets = NULL;
    s->ring_cnt = 0;
    s->ring_cap = 0;
    s->bucket_cnt = 0;
    s->used_bytes = 0;
    if (s->lock_ready) {
        pthread_mutex_destroy(&s->lock);
        s->lock_ready = 0;
    }
}

struct blkcache *blkcache_new_bytes(size_t max_bytes)
{
    if (max_bytes == 0u)
        return NULL;
    struct blkcache *c = sys_calloc(1, sizeof *c);
    if (c == NULL)
        return NULL;
    c->cap_bytes = max_bytes;
    size_t per_shard = max_bytes / BLKCACHE_SHARDS;
    size_t rem = max_bytes % BLKCACHE_SHARDS;
    for (unsigned i = 0; i < BLKCACHE_SHARDS; i++) {
        struct cache_shard *s = &c->shards[i];
        if (pthread_mutex_init(&s->lock, NULL) != 0) {
            blkcache_free(c);
            return NULL;
        }
        s->lock_ready = 1;
        s->cap_bytes = per_shard + (i < rem ? 1u : 0u);
        s->buckets = sys_calloc(SHARD_INIT_BUCKETS, sizeof *s->buckets);
        s->ring = sys_malloc(SHARD_INIT_RING * sizeof *s->ring);
        if (s->buckets == NULL || s->ring == NULL) {
            blkcache_free(c);
            return NULL;
        }
        s->bucket_cnt = SHARD_INIT_BUCKETS;
        s->ring_cap = SHARD_INIT_RING;
    }
    return c;
}

struct blkcache *blkcache_new(unsigned mib)
{
    if (mib == 0u || mib > BLKCACHE_MAX_MIB)
        return NULL;
    size_t cap = (size_t)mib;
    if (cap > (SIZE_MAX >> 20))
        return NULL;
    return blkcache_new_bytes(cap << 20);
}

void blkcache_free(struct blkcache *c)
{
    if (c == NULL)
        return;
    for (unsigned i = 0; i < BLKCACHE_SHARDS; i++)
        shard_destroy(&c->shards[i]);
    free(c);
}

/* Must be called with s->lock held. */
static struct blkcache_entry *shard_find_locked(const struct cache_shard *s, struct blkcache_key key, uint64_t hash)
{
    size_t bi = (size_t)(hash & (uint64_t)(s->bucket_cnt - 1u));
    for (struct blkcache_entry *cur = s->buckets[bi]; cur != NULL; cur = cur->hash_next) {
        if (cur->hash == hash && key_eq(cur->key, key))
            return cur;
    }
    return NULL;
}

/* Must be called with s->lock held. Unlinks `e` from hash table and CLOCK ring, updating used_bytes. */
static void shard_unlink_locked(struct cache_shard *s, struct blkcache_entry *e)
{
    size_t bi = (size_t)(e->hash & (uint64_t)(s->bucket_cnt - 1u));
    struct blkcache_entry **pp = &s->buckets[bi];
    while (*pp != NULL) {
        if (*pp == e) {
            *pp = e->hash_next;
            break;
        }
        pp = &(*pp)->hash_next;
    }
    e->hash_next = NULL;

    size_t idx = e->ring_idx;
    size_t last = s->ring_cnt - 1u;
    if (idx != last) {
        struct blkcache_entry *moved = s->ring[last];
        s->ring[idx] = moved;
        moved->ring_idx = idx;
    }
    s->ring_cnt = last;
    if (s->ring_cnt == 0u)
        s->clock_hand = 0u;
    else if (s->clock_hand >= s->ring_cnt)
        s->clock_hand = 0u;

    s->used_bytes -= e->alloc_bytes;
    atomic_store_explicit(&s->used_bytes_pub, (uint64_t)s->used_bytes, memory_order_relaxed);
    atomic_store_explicit(&s->entries_pub, (uint64_t)s->ring_cnt, memory_order_relaxed);
}

/* Must be called with s->lock held. Grows ring/buckets if needed; returns 0 or -1 on OOM. */
static int shard_ensure_capacity_locked(struct cache_shard *s)
{
    if (s->ring_cnt == s->ring_cap) {
        if (s->ring_cap > SIZE_MAX / (2u * sizeof *s->ring))
            return -1;
        size_t ncap = s->ring_cap * 2u;
        struct blkcache_entry **nr = sys_realloc(s->ring, ncap * sizeof *nr);
        if (nr == NULL)
            return -1;
        s->ring = nr;
        s->ring_cap = ncap;
    }
    if (s->ring_cnt * 4u >= s->bucket_cnt * 3u) {
        if (s->bucket_cnt > SIZE_MAX / (2u * sizeof *s->buckets))
            return 0; /* keep existing table if doubling would overflow */
        size_t nb = s->bucket_cnt * 2u;
        struct blkcache_entry **nt = sys_calloc(nb, sizeof *nt);
        if (nt == NULL)
            return 0; /* non-fatal: keep existing table */
        for (size_t i = 0; i < s->ring_cnt; i++) {
            struct blkcache_entry *e = s->ring[i];
            size_t bi = (size_t)(e->hash & (uint64_t)(nb - 1u));
            e->hash_next = nt[bi];
            nt[bi] = e;
        }
        free(s->buckets);
        s->buckets = nt;
        s->bucket_cnt = nb;
    }
    return 0;
}

struct blkcache_entry *blkcache_get(struct blkcache *c, struct blkcache_key key)
{
    if (c == NULL)
        return NULL;
    uint64_t h = hash_key(key);
    struct cache_shard *s = &c->shards[shard_of(h)];
    pthread_mutex_lock(&s->lock);
    struct blkcache_entry *e = shard_find_locked(s, key, h);
    if (e != NULL) {
        atomic_fetch_add_explicit(&e->refcnt, 1u, memory_order_relaxed);
        e->referenced = 1u;
        atomic_store_explicit(&s->hits, atomic_load_explicit(&s->hits, memory_order_relaxed) + 1u,
                              memory_order_relaxed);
    } else {
        atomic_store_explicit(&s->misses, atomic_load_explicit(&s->misses, memory_order_relaxed) + 1u,
                              memory_order_relaxed);
    }
    pthread_mutex_unlock(&s->lock);
    return e;
}

struct blkcache_entry *blkcache_put(struct blkcache *c, struct blkcache_key key,
                                    struct blkcache_entry *e, int keep_pin, int *admitted_out)
{
    if (admitted_out != NULL)
        *admitted_out = 0;
    if (e == NULL)
        return NULL;
    if (c == NULL) {
        if (keep_pin)
            return e;
        blkcache_release(e);
        return NULL;
    }
    uint64_t h = hash_key(key);
    struct cache_shard *s = &c->shards[shard_of(h)];
    if (e->alloc_bytes > s->cap_bytes) {
        if (keep_pin)
            return e;
        blkcache_release(e);
        return NULL;
    }

    struct blkcache_entry *deferred_head = NULL;
    struct blkcache_entry *ret = NULL;

    pthread_mutex_lock(&s->lock);
    struct blkcache_entry *existing = shard_find_locked(s, key, h);
    if (existing != NULL) {
        if (keep_pin) {
            atomic_fetch_add_explicit(&existing->refcnt, 1u, memory_order_relaxed);
            ret = existing;
        }
        existing->referenced = 1u;
        if (admitted_out != NULL)
            *admitted_out = 1;
        /* Discard the duplicate `e` after unlocking. */
        e->hash_next = deferred_head;
        deferred_head = e;
        pthread_mutex_unlock(&s->lock);
        while (deferred_head != NULL) {
            struct blkcache_entry *next = deferred_head->hash_next;
            deferred_head->hash_next = NULL;
            blkcache_release(deferred_head);
            deferred_head = next;
        }
        return ret;
    }

    /* Pre-check evictable unpinned space BEFORE unlinking anything, so a shard saturated by
     * pinned entries never discards innocent unpinned entries only to fail admission anyway.
     * Because blkcache_get() requires s->lock to increment refcnt, any entry with refcnt == 1
     * here remains unpinned for the entire lock hold. */
    if (s->used_bytes + e->alloc_bytes > s->cap_bytes) {
        size_t need = (s->used_bytes + e->alloc_bytes) - s->cap_bytes;
        size_t evictable = 0u;
        for (size_t i = 0; i < s->ring_cnt && evictable < need; i++) {
            if (atomic_load_explicit(&s->ring[i]->refcnt, memory_order_relaxed) == 1u)
                evictable += s->ring[i]->alloc_bytes;
        }
        if (evictable < need) {
            pthread_mutex_unlock(&s->lock);
            if (keep_pin)
                return e;
            blkcache_release(e);
            return NULL;
        }
    }

    /* Ensure metadata capacity BEFORE evicting anything, so an OOM during ring/bucket growth
     * never discards innocent resident entries only to fail admission anyway. */
    if (shard_ensure_capacity_locked(s) != 0) {
        pthread_mutex_unlock(&s->lock);
        if (keep_pin)
            return e;
        blkcache_release(e);
        return NULL;
    }

    /* CLOCK eviction: skip pinned entries (refcnt > 1) and give referenced entries one second chance.
     * Reset `no_evict_steps` on every eviction so swap-with-last moving pinned entries under the
     * hand can never cause premature loop termination: between any two evictions at most 2*ring_cnt
     * non-evicting steps can occur (one pass to clear ref bits, one pass to hit an unpinned ref==0). */
    size_t no_evict_steps = 0u;
    while (s->used_bytes + e->alloc_bytes > s->cap_bytes && s->ring_cnt > 0u &&
           no_evict_steps < s->ring_cnt * 2u + 1u) {
        if (s->clock_hand >= s->ring_cnt)
            s->clock_hand = 0u;
        struct blkcache_entry *cand = s->ring[s->clock_hand];
        /* Acquire load synchronizes with reader's acq_rel fetch_sub before deferred free. */
        if (atomic_load_explicit(&cand->refcnt, memory_order_acquire) > 1u) {
            no_evict_steps++;
            s->clock_hand = (s->clock_hand + 1u) % s->ring_cnt;
            continue;
        }
        if (cand->referenced) {
            cand->referenced = 0u;
            no_evict_steps++;
            s->clock_hand = (s->clock_hand + 1u) % s->ring_cnt;
            continue;
        }
        shard_unlink_locked(s, cand);
        cand->hash_next = deferred_head;
        deferred_head = cand;
        no_evict_steps = 0u;
    }

    if (s->used_bytes + e->alloc_bytes > s->cap_bytes) {
        /* Defensive fallback (unreachable given pre-check under s->lock): keep uncached. */
        pthread_mutex_unlock(&s->lock);
        while (deferred_head != NULL) {
            struct blkcache_entry *next = deferred_head->hash_next;
            deferred_head->hash_next = NULL;
            blkcache_release(deferred_head);
            deferred_head = next;
        }
        if (keep_pin)
            return e;
        blkcache_release(e);
        return NULL;
    }

    e->key = key;
    e->hash = h;
    e->referenced = 1u;
    e->ring_idx = s->ring_cnt;
    s->ring[s->ring_cnt++] = e;
    size_t bi = (size_t)(h & (uint64_t)(s->bucket_cnt - 1u));
    e->hash_next = s->buckets[bi];
    s->buckets[bi] = e;
    s->used_bytes += e->alloc_bytes;
    atomic_store_explicit(&s->used_bytes_pub, (uint64_t)s->used_bytes, memory_order_relaxed);
    atomic_store_explicit(&s->entries_pub, (uint64_t)s->ring_cnt, memory_order_relaxed);
    if (keep_pin) {
        atomic_fetch_add_explicit(&e->refcnt, 1u, memory_order_relaxed);
        ret = e;
    }
    if (admitted_out != NULL)
        *admitted_out = 1;
    pthread_mutex_unlock(&s->lock);

    while (deferred_head != NULL) {
        struct blkcache_entry *next = deferred_head->hash_next;
        deferred_head->hash_next = NULL;
        blkcache_release(deferred_head);
        deferred_head = next;
    }
    return ret;
}

static void blkcache_purge_impl(struct blkcache *c, uint64_t dataset_id, int clear_all)
{
    if (c == NULL || (!clear_all && dataset_id == 0u))
        return;
    for (unsigned i = 0; i < BLKCACHE_SHARDS; i++) {
        struct cache_shard *s = &c->shards[i];
        struct blkcache_entry *deferred_head = NULL;
        pthread_mutex_lock(&s->lock);
        size_t idx = 0u;
        while (idx < s->ring_cnt) {
            struct blkcache_entry *e = s->ring[idx];
            if (clear_all || e->key.dataset_id == dataset_id) {
                shard_unlink_locked(s, e);
                e->hash_next = deferred_head;
                deferred_head = e;
            } else {
                idx++;
            }
        }
        pthread_mutex_unlock(&s->lock);
        while (deferred_head != NULL) {
            struct blkcache_entry *next = deferred_head->hash_next;
            deferred_head->hash_next = NULL;
            blkcache_release(deferred_head);
            deferred_head = next;
        }
    }
}

void blkcache_purge(struct blkcache *c, uint64_t dataset_id)
{
    blkcache_purge_impl(c, dataset_id, 0);
}

void blkcache_clear(struct blkcache *c)
{
    blkcache_purge_impl(c, 0u, 1);
}

SELDOM size_t blkcache_used_bytes(const struct blkcache *c)
{
    if (c == NULL)
        return 0u;
    size_t total = 0u;
    for (unsigned i = 0; i < BLKCACHE_SHARDS; i++) {
        struct cache_shard *s = (struct cache_shard *)&c->shards[i];
        pthread_mutex_lock(&s->lock);
        total += s->used_bytes;
        pthread_mutex_unlock(&s->lock);
    }
    return total;
}

SELDOM size_t blkcache_entry_count(const struct blkcache *c)
{
    if (c == NULL)
        return 0u;
    size_t total = 0u;
    for (unsigned i = 0; i < BLKCACHE_SHARDS; i++) {
        struct cache_shard *s = (struct cache_shard *)&c->shards[i];
        pthread_mutex_lock(&s->lock);
        total += s->ring_cnt;
        pthread_mutex_unlock(&s->lock);
    }
    return total;
}

size_t blkcache_capacity_bytes(const struct blkcache *c)
{
    return c != NULL ? c->cap_bytes : 0u;
}

size_t blkcache_shard_cap_bytes(const struct blkcache *c)
{
    /* Remainder bytes go to shards 0..(rem-1), so shard BLKCACHE_SHARDS-1 holds the exact minimum cap. */
    return c != NULL ? c->shards[BLKCACHE_SHARDS - 1u].cap_bytes : 0u;
}

void blkcache_stats_snapshot(const struct blkcache *c, struct blkcache_stats *out)
{
    if (out == NULL)
        return;
    memset(out, 0, sizeof *out);
    if (c == NULL)
        return;
    out->capacity_bytes = (uint64_t)c->cap_bytes;
    for (unsigned i = 0; i < BLKCACHE_SHARDS; i++) {
        const struct cache_shard *s = &c->shards[i];
        out->used_bytes += atomic_load_explicit(&s->used_bytes_pub, memory_order_relaxed);
        out->entries += atomic_load_explicit(&s->entries_pub, memory_order_relaxed);
        out->hits += atomic_load_explicit(&s->hits, memory_order_relaxed);
        out->misses += atomic_load_explicit(&s->misses, memory_order_relaxed);
    }
}
