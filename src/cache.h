/* cache.h: bounded, sharded, refcounted CLOCK checked-data cache (DESIGN §12.9, step 25).
 * Stores immutable CRC-32- and structurally-verified WM 4 KiB chunks, FOR-64 superblocks, and
 * dense-tile pyramid blobs so warm queries skip disk reads, CRC-32, and repeated full decodes. */
#ifndef CACHE_H
#define CACHE_H

#include <stddef.h>
#include <stdint.h>

#define BLKCACHE_DEFAULT_MIB 64u
#define BLKCACHE_MAX_MIB 4096u
#define BLKCACHE_SHARDS 16u
/* On Linux, only issue POSIX_FADV_DONTNEED after verified cache admission when the cache is
 * configured as a large primary buffer pool (>= 256 MiB) and the file exceeds 4x cache capacity.
 * Smaller caches (including the 64 MiB default) act as a zero-CRC L1 cache in front of Linux's
 * page cache so >64 MiB working sets still benefit from OS page-cache hits instead of disk I/O. */
#define BLKCACHE_DONTNEED_MIN_BYTES (256u * 1024u * 1024u)
#define BLKCACHE_DONTNEED_FILE_RATIO 4u

enum blkcache_section {
    BLKCACHE_WM_CHUNK = 1, /* decoded & verified struct wm_line[] (<= 4096 B, 64B-aligned) */
    BLKCACHE_GPT2_SB = 2,  /* verified canonical compressed FOR-64 superblock (<= 32960 B) */
    BLKCACHE_GPT2_PYR = 3, /* verified canonical LEB128 dense-tile pyramid blob (<= 655360 B) */
    BLKCACHE_VALUES = 4,   /* a block of the points' values with 8 zeros behind it (<= 16712 B) */
    BLKCACHE_VALUES_PAGE = 5 /* 4096 B of the list of these blocks */
};

struct blkcache_key {
    uint64_t dataset_id; /* monotonic unique ID per open dataset handle (prevents ABA reuse) */
    uint64_t chunk_id;   /* superblock index, pidx index, or chunk index within a WM level */
    uint16_t section;    /* enum blkcache_section */
    uint16_t level;      /* WM level 0..15, or 0 for GPT2_SB / GPT2_PYR */
};

struct blkcache;
struct blkcache_entry;

/* Creates a sharded CLOCK cache bounded to `max_bytes` total resident entry allocations
 * (entry header + 64B-aligned payload; per-shard index arrays and transiently pinned/uncached
 * handles are excluded). Returns NULL if max_bytes == 0 or on allocation failure. */
struct blkcache *blkcache_new_bytes(size_t max_bytes);

/* Convenience wrapper for `mib` MiB (0 returns NULL). */
struct blkcache *blkcache_new(unsigned mib);

/* Destroys the cache and releases its reference to every resident entry. Any externally pinned
 * entries remain safely valid until their holders call blkcache_release(). */
void blkcache_free(struct blkcache *c);

/* Allocates a process-wide unique non-zero dataset ID (thread-safe, monotonic). */
uint64_t blkcache_next_dataset_id(void);

/* Allocates a 64-byte-aligned refcounted entry holding `payload_bytes` of writable memory.
 * Caller fills blkcache_data_mut(e) BEFORE calling blkcache_put() (immutable once published). */
struct blkcache_entry *blkcache_alloc(size_t payload_bytes);

/* Read-only pointer to an entry's 64-byte-aligned immutable payload, and its byte length. */
const void *blkcache_data(const struct blkcache_entry *e);
void *blkcache_data_mut(struct blkcache_entry *e);
size_t blkcache_payload_bytes(const struct blkcache_entry *e);

/* Looks up `key` in the cache. On hit, pins the entry (refcnt++) and marks its CLOCK bit; caller
 * MUST release it with blkcache_release(). Returns NULL on miss or when `c` is NULL, and always once
 * this thread's answer has been told to end (threadctx_ask_later()): then the read that follows fails, too. */
struct blkcache_entry *blkcache_get(struct blkcache *c, struct blkcache_key key);

/* Publishes a freshly populated entry `e` under `key`, taking ownership of caller's initial ref
 * when `keep_pin == 0`, or returning a pinned entry (either `e` or an already-resident winner if
 * another thread raced to insert the same key) when `keep_pin != 0`.
 * When `admitted_out != NULL`, writes 1 if `key` is resident in the cache after the call (either
 * freshly admitted or already resident), or 0 if refused (exceeds shard cap or insufficient
 * unpinned space without evicting pinned entries). Never evicts innocent entries when admission
 * cannot succeed. */
struct blkcache_entry *blkcache_put(struct blkcache *c, struct blkcache_key key,
                                    struct blkcache_entry *e, int keep_pin, int *admitted_out);

/* One reference more, for somebody who has one. */
void blkcache_retain(struct blkcache_entry *e);

/* Releases one reference to `e` (lock-free); frees `e` when the last reference drops. */
void blkcache_release(struct blkcache_entry *e);

/* Evicts all unpinned entries belonging to `dataset_id` from the cache (and unlinks pinned ones
 * so they free as soon as holders release them). Safe to call concurrently. */
void blkcache_purge(struct blkcache *c, uint64_t dataset_id);
/* Evicts all entries from the cache (fallback when a view's purge ring overflows). */
void blkcache_clear(struct blkcache *c);

/* Diagnostic totals across all shards (thread-safe). */
size_t blkcache_used_bytes(const struct blkcache *c);
size_t blkcache_entry_count(const struct blkcache *c);
size_t blkcache_capacity_bytes(const struct blkcache *c);
/* Minimum per-shard byte budget across all shards (safe upper bound for any key's shard). */
size_t blkcache_shard_cap_bytes(const struct blkcache *c);
/* Exact total resident byte cost (header + 64B-aligned payload) of an entry holding `payload_bytes`. */
size_t blkcache_entry_bytes(size_t payload_bytes);

/* Lock-free relaxed diagnostic snapshot for Prometheus /metrics (never acquires shard mutexes). */
struct blkcache_stats {
    uint64_t used_bytes;
    uint64_t capacity_bytes;
    uint64_t entries;
    uint64_t hits;
    uint64_t misses;
};
void blkcache_stats_snapshot(const struct blkcache *c, struct blkcache_stats *out);

#endif
