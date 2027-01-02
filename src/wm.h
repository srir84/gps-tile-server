/* wm.h: optional Wavelet-Matrix time index inside .gpt2 (DESIGN §9.3, step 21).
 * Provides deterministic quantization, dual-path in-RAM/out-of-core builder, and pure-pread()
 * level-synchronous shared-prefix BFS queries with per-4 KiB chunk CRC-32 verification (zero mmap). */
#ifndef WM_H
#define WM_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "build.h"
#include "tilefile.h"

#define WM_MAGIC "GPSTWM1\0"      /* 8-byte WM section magic */
#define WM_HEADER_SIZE 192u       /* 64-byte fixed fields + 16 * 8-byte zeros[] table */
#define WM_LINE_BITS 448u         /* 7 * 64-bit words + 8-byte prefix1 = 64 bytes (1 cache line) */
#define WM_LINE_BYTES 64u
#define WM_CHUNK_LINES 64u        /* 64 lines = 4 KiB per independent CRC-32 chunk */
#define WM_MAX_BITS 16u
#define WM_IO_MAX (256u * 1024u)  /* max coalesced pread() size */
#define WM_GAP_LINES 8u           /* merge reads separated by <= 8 lines (512 B) */
#define WM_EXTRACT_MAX 4096u      /* points a query extracts in one wm_extract() batch */
#define WM_EXTRACT_LIMIT 262144u  /* a large batch: the more points at once, the less each one costs */
#define WM_EXTRACT_MOST 4194304u  /* most points wm_extract() takes */

enum wm_err {
    WM_OK = 0,
    WM_E_ARG = -1,
    WM_E_IO = -2,
    WM_E_CORRUPT = -3,
    WM_E_NOMEM = -4,
    WM_E_LIMIT = -5
};

/* Optional per-request work budget borrowed by wm_cursor / gpt2_cursor during bounded queries
 * (step 37). NULL means unlimited (all bbox/tile paths). payload_bytes_left counts demand-read
 * bytes on misses only; wm_positions_left applies equally on cache hits and misses. */
struct wm_work_budget {
    uint64_t wm_positions_left;
    uint64_t payload_bytes_left;
};

struct wm_params {
    int64_t t_min;       /* exact minimum raw input timestamp */
    int64_t t_max;       /* exact maximum raw input timestamp */
    int64_t t_epoch;     /* bucket 0 timestamp (== t_min, or before it in a file with a slot: wm_set_first()) */
    uint32_t t_step;     /* seconds per bucket (>= 1) */
    uint32_t wm_bits;    /* 1..16 */
    uint32_t max_bucket; /* (t_max - t_epoch) / t_step (< 2^wm_bits) */
    int seconds;         /* 1: the file knows each point's second (wm_set_seconds), not only its bucket */
};

/* A window of time: the points in the buckets lo..hi; of those in `lo` only the ones from its second `from` on, of those in `hi` only the ones before
 * its second `end`. 0: all of them, as always in a file that doesn't know the seconds. active=0: every point of the file. A window that begins with
 * the first point or before it has no start: `lo` is 0 then, also if the first point is in a later bucket. */
struct wm_time_filter {
    int active;
    int empty;
    uint32_t lo;
    uint32_t hi;
    uint32_t from;
    uint32_t end;
    double share; /* of the points that are asked about so many are in its buckets: as many as if all buckets had the same number, until somebody counts them */
};

/* 1 if a point in this bucket, at this second of it (0 if the file doesn't know it), is in the window. */
static inline int wm_inside(const struct wm_time_filter *in, uint32_t bucket, uint32_t second)
{
    return bucket >= in->lo && bucket <= in->hi && (bucket > in->lo || second >= in->from) && (bucket < in->hi || second <= in->end - 1u);
}

struct wm_interval {
    uint64_t a;
    uint64_t b; /* [a, b), sorted & non-overlapping in batches */
};

struct wm_tmp_factory {
    FILE *(*open)(void *ctx);
    void *ctx;
};

struct blkcache;
struct wm_index;
struct wm_cursor;

/* Chooses deterministic (t_epoch, t_step, wm_bits, max_bucket) from [t_min, t_max].
 * If user_step == 0, picks the smallest clean step keeping max_bucket <= 65535.
 * If user_step > 0 and span / user_step > 65535, sets *min_step_out (if non-NULL) and returns -1. */
int wm_choose_params(int64_t t_min, int64_t t_max, uint32_t user_step, struct wm_params *out,
                     uint32_t *min_step_out);

/* Maps raw timestamp ts in [p->t_min, p->t_max] to its 0..65535 bucket index. */
static inline uint16_t wm_bucket_of(const struct wm_params *p, int64_t ts)
{
    return (uint16_t)(((uint64_t)ts - (uint64_t)p->t_epoch) / p->t_step);
}

/* Quantized domain endpoints: time_min = t_epoch, time_max = t_epoch + max_bucket * t_step. */
static inline int64_t wm_time_min(const struct wm_params *p)
{
    return p->t_epoch;
}

static inline int64_t wm_time_max(const struct wm_params *p)
{
    return (int64_t)((uint64_t)p->t_epoch + (uint64_t)p->max_bucket * (uint64_t)p->t_step);
}

/* The first and the last time of a point, as the file knows them: its second, or else the start of its bucket. */
static inline int64_t wm_first_time(const struct wm_params *p)
{
    const uint64_t after = (uint64_t)p->t_min - (uint64_t)p->t_epoch;
    return (int64_t)((uint64_t)p->t_epoch + (p->seconds ? after : after - after % p->t_step));
}

static inline int64_t wm_last_time(const struct wm_params *p)
{
    return p->seconds ? p->t_max : wm_time_max(p);
}

/* The first bucket with a point: a file with a slot may have empty ones before it. */
static inline uint32_t wm_first_bucket(const struct wm_params *p)
{
    return wm_bucket_of(p, p->t_min);
}

/* The points from t0 to t1 (Unix seconds, both included). What counts is a point's time as the file knows it: its second, or else the start of its
 * bucket. Returns -1 if t0 > t1, else 0. */
int wm_make_filter(const struct wm_params *p, int64_t t0, int64_t t1, struct wm_time_filter *out);

/* Exact on-disk WM section byte length for n points and wm_bits (0 on invalid args or overflow). */
uint64_t wm_section_bytes(uint64_t n, uint32_t wm_bits);
#ifdef GPSTILES_WASM
/* The bytes at its end: a CRC-32 and a number of 1-bits for each chunk. */
uint64_t wm_tables_bytes(uint64_t n, uint32_t wm_bits);
#endif

/* The bytes of the points' seconds within their buckets: chunks of 4,096, each with as many whole numbers of bits(step - 1) bits as fit, and a CRC-32
 * at its end. 0 for a step of one second: there is nothing to say. UINT64_MAX if a chunk's number would need more than 32 bits. */
uint64_t wm_seconds_bytes(uint64_t n, uint32_t step);
/* A chunk's CRC-32, from the one of its numbers: it goes on with the section's, which is the one of all chunks' numbers' CRC-32s, and the chunk's place. */
uint32_t wm_seconds_crc(uint32_t payload, uint32_t section, uint64_t chunk);
#define WM_SECONDS_MOST_STEP 65536u

/* Heap bytes held by the WM chunk-CRC table for n points and wm_bits. */
uint64_t wm_meta_bytes(uint64_t n, uint32_t wm_bits);

/* Writes the complete WM section to `out` starting at its current offset (`wm_off`).
 * `spool` is a readable, seekable file containing `n` little-endian uint16_t buckets in sorted
 * point order. Uses in-RAM ping-pong when 4*n fits in mem_budget, else 4-handle streaming with
 * O(1) RAM (both paths produce byte-identical output). `sum` (or NULL) is the sum of the buckets
 * as they went into the spool: if what comes back from a temporary file adds up to another, a
 * wrong bit is noticed while the source is still there. Returns BUILD_OK or BUILD_* error. */
enum build_status wm_write_section(FILE *out, FILE *spool, uint64_t n, const struct wm_params *p,
                                   const struct wm_tmp_factory *tmp, uint64_t mem_budget, const uint64_t *sum,
                                   uint64_t *wm_bytes_out, uint32_t *wm_crc32_out);

/* Opens and validates the WM section of an already-open .gpt2 (fd >= 0 for pread, or buf != NULL).
 * Never calls mmap; borrows fd/buf (caller keeps ownership and closes fd after wm_close()). */
enum tilefile_status wm_open(int fd, const unsigned char *buf, uint64_t file_size, uint64_t n,
                             uint64_t wm_off, uint64_t wm_bytes, int64_t hdr_t_epoch, uint32_t hdr_t_step,
                             uint32_t hdr_wm_bits, uint32_t hdr_wm_crc32, struct wm_index **out);

/* From here on the index knows the points' seconds, which lie in the file at `off` in wm_seconds_bytes(); their chunks' checksums go on with `crc32`,
 * which the file's header has. They are in the order of the index's last level: the buckets by their numbers with the bits reversed, and the points of
 * a bucket by place. The last time (params.t_max) is a second, too. */
void wm_set_seconds(struct wm_index *wm, uint64_t off, uint32_t crc32);
/* 0: from here on it knows only the buckets, as if there were no seconds. 1: the seconds again. Before anybody asks it. */
void wm_use_seconds(struct wm_index *wm, int use);
/* The earliest point's time, in a file whose buckets begin before it (wm_open() takes the start of bucket 0). */
void wm_set_first(struct wm_index *wm, int64_t t_min);

void wm_close(struct wm_index *wm);
void wm_set_cache(struct wm_index *wm, struct blkcache *cache, uint64_t dataset_id);
void wm_set_dataset_id(struct wm_index *wm, uint64_t dataset_id);
void wm_set_bypass_cache(struct wm_index *wm, int bypass);
void wm_meta_fingerprint(const struct wm_index *wm, uint64_t *fp1, uint64_t *fp2);
const struct wm_params *wm_get_params(const struct wm_index *wm);

/* Per-query heap cursor (one per query/thread, never shared).
 * wm_cursor_acquire / wm_cursor_release reuse one cursor per thread, kept in its context (threadctx.h). */
struct wm_cursor *wm_cursor_new(const struct wm_index *wm);
void wm_cursor_free(struct wm_cursor *c);
struct wm_cursor *wm_cursor_acquire(const struct wm_index *wm);
void wm_cursor_release(struct wm_cursor *c);
void wm_cursor_set_budget(struct wm_cursor *c, struct wm_work_budget *budget);
enum wm_err wm_cursor_error(const struct wm_cursor *c);
int wm_cursor_errno(const struct wm_cursor *c);
/* 1 if the cursor's pread I/O buffer is 64-byte cache-line aligned. */
int wm_cursor_is_aligned(const struct wm_cursor *c);
/* Query-order & I/O-coalescing diagnostics on a cursor (zero overhead on production paths). */
void wm_cursor_reset_stats(struct wm_cursor *c);
uint64_t wm_cursor_io_reads(const struct wm_cursor *c);
uint64_t wm_cursor_level_regressions(const struct wm_cursor *c);
uint64_t wm_cursor_multi_span_batches(const struct wm_cursor *c);
uint64_t wm_cursor_byte_cap_carries(const struct wm_cursor *c);

/* Exact count of positions j in [a, b) with lo <= bucket[j] <= hi. Returns 0 or -1 on error. */
int wm_range_count(struct wm_cursor *c, uint64_t a, uint64_t b, uint32_t lo, uint32_t hi, uint64_t *out);

/* The same for many intervals at once, level by level: iv[0..k) are sorted and don't overlap (they may touch or be empty). */
int wm_range_count_many(struct wm_cursor *c, const struct wm_interval *iv, size_t k,
                        uint32_t lo, uint32_t hi, uint64_t *counts);

/* Only their sum. */
int wm_range_count_total(struct wm_cursor *c, const struct wm_interval *iv, size_t k,
                         uint32_t lo, uint32_t hi, uint64_t *total_out);

/* For k intervals without gaps: interval i goes from pts[i] to before pts[i + 1], so there are k + 1 sorted ends. Each end is looked up
 * once, for both of its neighbors. Writes counts[0..k) and, if sum_out != NULL, their sum. Returns 0 or -1. */
int wm_range_count_partition(struct wm_cursor *c, const uint64_t *pts, size_t k,
                             uint32_t lo, uint32_t hi, uint64_t *counts, uint64_t *sum_out);

/* The same three questions, and the one about a single interval, for a window that may begin and end within a bucket. */
int wm_window_count(struct wm_cursor *c, uint64_t a, uint64_t b, const struct wm_time_filter *in, uint64_t *out);
int wm_window_count_many(struct wm_cursor *c, const struct wm_interval *iv, size_t k, const struct wm_time_filter *in, uint64_t *counts);
int wm_window_count_total(struct wm_cursor *c, const struct wm_interval *iv, size_t k, const struct wm_time_filter *in, uint64_t *total_out);
int wm_window_count_partition(struct wm_cursor *c, const uint64_t *pts, size_t k, const struct wm_time_filter *in, uint64_t *counts, uint64_t *sum_out);

/* How many points of iv[0..k) in this bucket are at each second of it: adds to counts[0..t_step). For steps of more than one second only. */
int wm_seconds_count(struct wm_cursor *c, const struct wm_interval *iv, size_t k, uint32_t bucket, uint64_t *counts);

/* For somebody who knows where points are in the index's last level: there the buckets come in the order of their numbers' bits read from the last to the
 * first, and in a bucket the points in the order of their places. wm_runs() gives the cursor's room for n runs (NULL: no memory). Then wm_runs_count()
 * tells how many points of the first n runs, which ascend and don't overlap, are at the seconds first..last of their bucket: it adds them to
 * counts[prefix], if there are counts, and to *sum. */
struct wm_run {
    uint64_t pos;
    uint32_t n, prefix;
};
struct wm_run *wm_runs(struct wm_cursor *c, size_t n);
int wm_runs_count(struct wm_cursor *c, size_t n, uint32_t first, uint32_t last, uint64_t *counts, uint64_t *sum);

/* Top-`depth` level-synchronous Wavelet-Matrix histogram over k sorted, non-overlapping intervals
 * iv[0..k) (1 <= depth <= wm_bits), for the n (1..256) prefixes from `first` on: counts[j] is the exact number of
 * points in iv with bucket >> (wm_bits - depth) == first + j. A point with any other prefix is an error (the caller
 * knows the file's first and last bucket). Leaves counts untouched on error. Returns 0 or -1. */
int wm_histogram_window(struct wm_cursor *c, const struct wm_interval *iv, size_t k, uint32_t depth, uint32_t first,
                        uint32_t n, uint64_t *counts);

/* Questions about the points of k sorted, non-overlapping intervals in the order of their times, answered in one walk down
 * the index. The questions come in ascending order.
 *   by_rank 1: ask[i].bucket = the bucket of the point with ask[i].rank points before it; rank < the points in iv
 *   by_rank 0: ask[i].rank = how many of the points are earlier than second ask[i].second of ask[i].bucket: 0 is its start, and all that a file
 *              can say which doesn't know the seconds; bucket <= 2^wm_bits
 * Returns 0 or -1 on error. (Not in the browser reader, like the next two functions and wm_range_positions().) */
struct wm_order {
    uint64_t rank;
    uint32_t bucket, second;
};
int wm_order_many(struct wm_cursor *c, const struct wm_interval *iv, size_t k, struct wm_order *ask, size_t m, int by_rank);

/* The times that count in a window: from *first to before *end, in seconds after the file's epoch. */
static inline void wm_window_limits(const struct wm_params *p, const struct wm_time_filter *in, uint64_t *first, uint64_t *end)
{
    const uint64_t step = p->t_step;
    *first = in->active ? in->lo * step + in->from : 0u;
    *end = in->active ? in->hi * step + (in->end != 0u ? in->end : step) : (p->max_bucket + UINT64_C(1)) * step;
}

/* Asks wm_order_many() how many points are earlier than so many seconds after the epoch. (A point whose second isn't known has the time at which its step starts: all of a
 * step are earlier than its middle.) */
static inline struct wm_order wm_earlier(const struct wm_params *p, uint64_t when)
{
    const uint64_t past = when % p->t_step;
    return (struct wm_order){.bucket = (uint32_t)(when / p->t_step) + (past != 0u && !p->seconds), .second = p->seconds ? (uint32_t)past : 0u};
}

/* counts[i] += how many points of the k intervals are in the window and lie at edges[i] or later, but before edges[i + 1], for all i below m - 1. The edges are seconds
 * since 1970 and ascend. Returns 0 or -1. */
int wm_count_spans(struct wm_cursor *c, const struct wm_interval *iv, size_t k, const struct wm_time_filter *in, const int64_t *edges, size_t m, uint64_t *counts);

/* Recovers bucket[pos] for a single position pos < n. Returns 0 or -1 on error. */
int wm_access(struct wm_cursor *c, uint64_t pos, uint16_t *bucket_out);

/* Finds the 0-based position of the `kth` (0-indexed) occurrence of `bucket` in [0, n).
 * Sets *found_out = 1 and *pos_out = pos if found, or *found_out = 0 if kth >= freq(bucket).
 * Returns 0 on success, or -1 on error. */
int wm_select(struct wm_cursor *c, uint16_t bucket, uint64_t kth, int *found_out, uint64_t *pos_out);

/* Extracts bucket[a..b) into out[0..b-a) in ascending position order (b - a <= WM_EXTRACT_MOST).
 * Returns 0 or -1 on error. */
int wm_extract(struct wm_cursor *c, uint64_t a, uint64_t b, uint16_t *out);

/* The same for the points of k sorted, non-overlapping intervals, one interval after the other (WM_EXTRACT_MOST points in all),
 * of which only those in the buckets lo..hi count: any other gets a bucket outside lo..hi. With exact == 0 one that counts
 * may get another bucket in lo..hi than its own. Points leave the walk as soon as that much is known. */
int wm_extract_many(struct wm_cursor *c, const struct wm_interval *iv, size_t k, uint32_t lo, uint32_t hi, int exact,
                    uint16_t *out);

/* The same for a window that may begin and end within a bucket, and for spans of `every` seconds, of which one begins at `begin`: a point that counts gets a
 * bucket and a second in the same span, not always its own. The longer the spans, the earlier that is known, and the less of the index is read. every = 0: only
 * wm_inside() is right about the two numbers. seconds[] may be NULL if neither the window nor a span begins within a bucket. */
int wm_extract_spans(struct wm_cursor *c, const struct wm_interval *iv, size_t k, const struct wm_time_filter *in, int64_t begin, uint64_t every,
                     uint16_t *out, uint16_t *seconds);
/* What that takes for so many points in so many pieces of a stretch of `extent` points, in nanoseconds. walks != 0: what it takes only to count each span's points, in so many. */
uint64_t wm_walk_ns(const struct wm_index *wm, const struct wm_time_filter *in, int64_t begin, uint64_t every, uint64_t points, uint64_t pieces, uint64_t extent, uint64_t walks);
/* And so much of it, twice, for each point whose second has to be read and compared with the borders of spans in its step: of these a wm_work_budget counts the points, too. */
uint32_t wm_second_ns(const struct wm_params *p, uint64_t every);
/* How often wm_order_many() walks through the index to say for m times how many points of k intervals are earlier: it takes few intervals at once, or many small ones. */
uint64_t wm_walks(const struct wm_interval *iv, size_t k, size_t m);

/* And with exact != 0 each point's own bucket, and its own second (0 if the file doesn't know it) */
static inline int wm_extract_times(struct wm_cursor *c, const struct wm_interval *iv, size_t k, const struct wm_time_filter *in, int exact,
                                   uint16_t *out, uint16_t *seconds)
{
    return wm_extract_spans(c, iv, k, in, 0, exact != 0, out, seconds);
}

/* The times of the points a..b-1, at most WM_EXTRACT_MAX, as the file knows them: their seconds, or else the starts of their buckets. One outside of the
 * window gets WM_NEVER; with exact == 0, one inside gets any other number. */
#define WM_NEVER INT64_MIN
int wm_times(struct wm_cursor *c, uint64_t a, uint64_t b, const struct wm_time_filter *in, int exact, int64_t *out);

/* Invokes fn(pos, bucket, ctx) for every pos in [a, b) with lo <= bucket <= hi in ascending pos
 * order. Stops early and returns 1 if fn returns non-zero, 0 on completion, or -1 on error. */
int wm_range_positions(struct wm_cursor *c, uint64_t a, uint64_t b, uint32_t lo, uint32_t hi,
                       int (*fn)(uint64_t pos, uint16_t bucket, void *ctx), void *ctx);

/* Popcount dispatch diagnostics & verification helpers (step 24). */
uint32_t wm_popcount64_sw(uint64_t x);
uint32_t wm_popcount64(uint64_t x);
int wm_has_hw_popcnt(void);
void wm_set_sw_popcnt_for_test(int enable);

#endif
