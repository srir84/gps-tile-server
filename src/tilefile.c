/* tilefile.c: reading v1 .gpt (mmap) or v2 .gpt2 (pure pread(), zero mmap) and finding slices,
 * declared in tilefile.h (DESIGN §5.4, §9.3). */
#define _POSIX_C_SOURCE 200809L /* open, fstat, pread, mmap with -std=c11 */

#include "tilefile.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef GPSTILES_WASM
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#endif
#include <unistd.h>

#include "gpt2.h"
#include "sys.h"
#include "threadctx.h"

static _Atomic uint64_t g_total_chunk_reads;
static _Atomic uint64_t g_total_png_encodes;

void tilefile_explain_reset(void)
{
    struct threadctx *t = threadctx_get();
    if (t != NULL)
        memset(&t->explain, 0, sizeof t->explain);
}

void tilefile_explain_get(struct tilefile_explain *out)
{
    if (out == NULL)
        return;
    const struct threadctx *t = threadctx_get();
    if (t != NULL)
        *out = t->explain;
    else
        memset(out, 0, sizeof *out);
}

void tilefile_explain_add(const struct tilefile_explain *delta)
{
    struct threadctx *t = threadctx_get();
    if (delta == NULL || t == NULL)
        return;
    t->explain.chunk_reads += delta->chunk_reads;
    t->explain.cache_hits += delta->cache_hits;
    t->explain.bytes_crc += delta->bytes_crc;
    t->explain.ranks += delta->ranks;
    t->explain.intervals += delta->intervals;
    t->explain.edges += delta->edges;
    t->explain.wm_extracts += delta->wm_extracts;
    t->explain.by_time += delta->by_time;
    t->explain.by_track += delta->by_track;
}

/* Adds to one of this thread's counters (nothing to add to when the thread has no context). */
#define COUNT_EXPLAIN(field, n)                 \
    do {                                        \
        struct threadctx *t_ = threadctx_get(); \
        if (t_ != NULL)                         \
            t_->explain.field += (n);           \
    } while (0)

void tilefile_explain_inc_chunk_reads(uint64_t n)
{
    COUNT_EXPLAIN(chunk_reads, n);
    atomic_fetch_add_explicit(&g_total_chunk_reads, n, memory_order_relaxed);
}

uint64_t tilefile_total_chunk_reads(void)
{
    return atomic_load_explicit(&g_total_chunk_reads, memory_order_relaxed);
}

void tilefile_inc_png_encodes(uint64_t n)
{
    atomic_fetch_add_explicit(&g_total_png_encodes, n, memory_order_relaxed);
}

uint64_t tilefile_total_png_encodes(void)
{
    return atomic_load_explicit(&g_total_png_encodes, memory_order_relaxed);
}

void tilefile_explain_inc_cache_hits(uint64_t n)
{
    COUNT_EXPLAIN(cache_hits, n);
}

void tilefile_explain_inc_bytes_crc(uint64_t n)
{
    COUNT_EXPLAIN(bytes_crc, n);
}

void tilefile_explain_inc_ranks(uint64_t n)
{
    COUNT_EXPLAIN(ranks, n);
}

void tilefile_explain_inc_intervals(uint64_t n)
{
    COUNT_EXPLAIN(intervals, n);
}

void tilefile_explain_inc_edges(uint64_t n)
{
    COUNT_EXPLAIN(edges, n);
}

void tilefile_explain_inc_wm_extracts(uint64_t n)
{
    COUNT_EXPLAIN(wm_extracts, n);
}

void tilefile_explain_inc_by_time(void)
{
    COUNT_EXPLAIN(by_time, 1u);
}

void tilefile_explain_inc_by_track(void)
{
    COUNT_EXPLAIN(by_track, 1u);
}

struct tilefile_counts_tls {
    uint64_t counts[256u * 256u];
    int in_use;
};

static void tf_counts_destroy(void *ptr)
{
    free(ptr);
}

uint64_t *tilefile_counts_acquire(int *owned_out)
{
    if (owned_out == NULL)
        return NULL;
    *owned_out = 0;
    struct tilefile_counts_tls *tls = threadctx_scratch(THREADCTX_COUNTS);
    if (tls == NULL) {
        tls = sys_malloc(sizeof *tls);
        if (tls != NULL) {
            tls->in_use = 1;
            if (threadctx_keep(THREADCTX_COUNTS, tls, tf_counts_destroy) == 0)
                return tls->counts;
            free(tls);
        }
    } else if (!tls->in_use) {
        tls->in_use = 1;
        return tls->counts;
    }
    uint64_t *fallback = sys_malloc(256u * 256u * sizeof *fallback);
    if (fallback != NULL && owned_out != NULL)
        *owned_out = 1;
    return fallback;
}

void tilefile_counts_release(uint64_t *counts, int owned)
{
    if (counts == NULL)
        return;
    if (owned) {
        free(counts);
        return;
    }
    struct tilefile_counts_tls *tls = threadctx_scratch(THREADCTX_COUNTS);
    if (tls != NULL && tls->counts == counts)
        tls->in_use = 0;
}

void tilefile_clear_error(void)
{
    struct threadctx *t = threadctx_get();
    if (t != NULL) {
        t->last_error[0] = '\0';
        t->last_errno = 0;
    }
}

void tilefile_record_error(const char *source, const char *what, uint64_t where, int has_where, int sys_errno)
{
    struct threadctx *t = threadctx_get();
    if (t == NULL || t->last_error[0] != '\0')
        return; /* first error sticks until cleared */
    char *text = t->last_error;
    const size_t cap = sizeof t->last_error;
    t->last_errno = sys_errno;
    const char *msg = what != NULL && what[0] != '\0' ? what : "unknown error";
    char errbuf[96];
    errbuf[0] = '\0';
    if (sys_errno != 0) {
        /* strerror_r with _POSIX_C_SOURCE 200809L (XSI int return; fallback to numeric errno). */
        if (strerror_r(sys_errno, errbuf, sizeof errbuf) != 0)
            snprintf(errbuf, sizeof errbuf, "errno=%d", sys_errno);
    }
    int n = 0;
    if (source == NULL || source[0] == '\0') {
        n = snprintf(text, cap, "%s", msg);
    } else if (has_where && errbuf[0] != '\0') {
        n = snprintf(text, cap, "%s: %s (where=%" PRIu64 ", %s)", source, msg, where, errbuf);
    } else if (has_where) {
        n = snprintf(text, cap, "%s: %s (where=%" PRIu64 ")", source, msg, where);
    } else if (errbuf[0] != '\0') {
        n = snprintf(text, cap, "%s: %s (%s)", source, msg, errbuf);
    } else {
        n = snprintf(text, cap, "%s: %s", source, msg);
    }
    if (n <= 0) {
        text[0] = '\0';
        return;
    }
    size_t len = (size_t)n < cap ? (size_t)n : cap - 1u;
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)text[i];
        if (ch < 0x20u || ch >= 0x7fu || ch == '"')
            text[i] = ' ';
    }
    text[len] = '\0';
}

const char *tilefile_last_error(void)
{
    const struct threadctx *t = threadctx_peek(); /* no context: nothing recorded, or no memory to record it in */
    return t != NULL ? t->last_error : "";
}

static uint32_t load_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t load_le64(const unsigned char *p)
{
    return (uint64_t)load_le32(p) | (uint64_t)load_le32(p + 4) << 32;
}

int tilefile_stats_possible(const struct build_header *h)
{
    if (h->count == 0) {
        uint64_t any = (uint64_t)h->min_x | h->min_y | h->max_x | h->max_y | h->view_min_x | h->view_min_y |
                       h->view_max_x | h->view_max_y;
        for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++)
            any |= h->max_pixel_count[z];
        return any == 0;
    }
    if (h->min_x > h->max_x || h->min_y > h->max_y || h->view_min_x > h->view_max_x || h->view_min_y > h->view_max_y)
        return 0;
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++) {
        uint64_t m = h->max_pixel_count[z]; /* a pixel at zoom z + 1 is a quarter of one at zoom z */
        if (m < 1 || m > h->count || (z > 0 && m > h->max_pixel_count[z - 1]))
            return 0;
    }
    return 1;
}

enum tilefile_status tilefile_check(const unsigned char *data, size_t size, struct tilefile *tf)
{
    if (size >= 8 && memcmp(data, GPT2_MAGIC, 8) == 0) {
        struct gpt2_file *v2 = NULL;
        struct build_header hdr;
        enum tilefile_status status = gpt2_open_buf(data, size, &v2, &hdr);
        if (status != TILEFILE_OK)
            return status;
        memset(tf, 0, sizeof *tf);
        tf->header = hdr;
        tf->format = TILEFILE_FORMAT_V2;
        tf->size = size;
        tf->v2 = v2;
        return TILEFILE_OK;
    }

    if (size < 8 || memcmp(data, BUILD_MAGIC, 8) != 0)
        return TILEFILE_NOT_GPT;
    if (size < BUILD_HEADER_SIZE)
        return TILEFILE_CUT_SHORT;
    if (load_le32(data + 8) != BUILD_VERSION)
        return load_le32(data + 8) == 0 ? TILEFILE_UNFINISHED : TILEFILE_BAD_VERSION;
    if (load_le32(data + 12) != BUILD_HEADER_SIZE)
        return TILEFILE_BAD_HEADER;
    uint64_t count = load_le64(data + 16);
    if (count > (size - BUILD_HEADER_SIZE) / 8 || size - BUILD_HEADER_SIZE != count * 8)
        return TILEFILE_SIZE_MISMATCH; /* the first test keeps count * 8 from overflowing */
    struct build_header h;
    h.count = count;
    h.min_x = load_le32(data + 24);
    h.min_y = load_le32(data + 28);
    h.max_x = load_le32(data + 32);
    h.max_y = load_le32(data + 36);
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++)
        h.max_pixel_count[z] = load_le64(data + 40 + 8 * z);
    h.view_min_x = load_le32(data + 240);
    h.view_min_y = load_le32(data + 244);
    h.view_max_x = load_le32(data + 248);
    h.view_max_y = load_le32(data + 252);
    if (!tilefile_stats_possible(&h))
        return TILEFILE_BAD_STATS;
    memset(tf, 0, sizeof *tf);
    tf->header = h;
    tf->format = TILEFILE_FORMAT_V1;
    tf->points = data + BUILD_HEADER_SIZE;
    tf->map = NULL;
    tf->size = size;
    tf->v2 = NULL;
    return TILEFILE_OK;
}

#ifndef GPSTILES_WASM
void tilefile_stat_take(const struct stat *st, struct tilefile_stat_snap *out)
{
    memset(out, 0, sizeof *out);
    out->dev = (uint64_t)st->st_dev;
    out->ino = (uint64_t)st->st_ino;
    out->size = st->st_size >= 0 ? (uint64_t)st->st_size : 0u;
#ifdef __APPLE__
    out->mtime_sec = (int64_t)st->st_mtime;
    out->mtime_nsec = (int64_t)st->st_mtimensec;
    out->ctime_sec = (int64_t)st->st_ctime;
    out->ctime_nsec = (int64_t)st->st_ctimensec;
#else
    out->mtime_sec = (int64_t)st->st_mtim.tv_sec;
    out->mtime_nsec = (int64_t)st->st_mtim.tv_nsec;
    out->ctime_sec = (int64_t)st->st_ctim.tv_sec;
    out->ctime_nsec = (int64_t)st->st_ctim.tv_nsec;
#endif
    out->valid = 1;
}

void tilefile_stat_settle(const struct tilefile_stat_snap *snaps, uint32_t n)
{
#ifdef CLOCK_REALTIME_COARSE
    const clockid_t dates = CLOCK_REALTIME_COARSE; /* Linux takes its dates from this one */
#else
    const clockid_t dates = CLOCK_REALTIME;
#endif
    struct timespec now, began;
    if (clock_gettime(CLOCK_MONOTONIC, &began) != 0)
        return;
    do { /* a sleep may take much longer than it is asked to */
        if (clock_gettime(dates, &now) != 0)
            return;
        uint32_t i = 0u;
        for (; i < n; i++) {
            const int64_t sec = snaps[i].ctime_sec + (snaps[i].ctime_nsec == 0 ? 2 : 0);
            if ((int64_t)now.tv_sec < sec || ((int64_t)now.tv_sec == sec && (int64_t)now.tv_nsec <= snaps[i].ctime_nsec))
                break;
        }
        if (i == n)
            return;
        const struct timespec one_ms = {.tv_sec = 0, .tv_nsec = 1000000};
        (void)nanosleep(&one_ms, NULL);
    } while (clock_gettime(CLOCK_MONOTONIC, &now) == 0 && now.tv_sec - began.tv_sec < 4); /* a date from the future (the clock was set back) must not hold us up */
}

/* Closes fd, keeping errno, and returns status. */
static enum tilefile_status close_with(int fd, enum tilefile_status status)
{
    int error = errno;
    close(fd);
    errno = error;
    return status;
}

enum tilefile_status tilefile_open(const char *path, struct tilefile *tf)
{
    /* O_NONBLOCK: opening a named pipe must not wait for a writer. It doesn't affect regular files. */
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return TILEFILE_OPEN_ERROR;
    struct stat st;
    if (fstat(fd, &st) != 0)
        return close_with(fd, TILEFILE_OPEN_ERROR);
    if (!S_ISREG(st.st_mode))
        return close_with(fd, TILEFILE_NOT_REGULAR);
    if (st.st_size < 0)
        return close_with(fd, TILEFILE_SIZE_MISMATCH);
    uint64_t size = (uint64_t)st.st_size;

    /* Probe magic before ever calling mmap so .gpt2 files use pure pread() and are never mapped.
     * A short read relative to st_size means the file shrank concurrently: fail instead of mapping. */
    unsigned char probe[8];
    size_t want_probe = size < sizeof probe ? (size_t)size : sizeof probe;
    size_t got_probe = 0;
    while (got_probe < want_probe && got_probe < sizeof probe) {
        size_t rem = want_probe - got_probe;
        if (rem > sizeof probe - got_probe)
            rem = sizeof probe - got_probe;
        ssize_t r = sys_pread(fd, probe + got_probe, rem, (off_t)got_probe);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0)
            return close_with(fd, TILEFILE_OPEN_ERROR);
        if (r == 0 || (size_t)r > rem)
            return close_with(fd, TILEFILE_CORRUPT);
        got_probe += (size_t)r;
    }
    if (got_probe == 8u && memcmp(probe, GPT2_MAGIC, 8) == 0) {
        struct gpt2_file *v2 = NULL;
        struct build_header hdr;
        enum tilefile_status status = gpt2_open_fd(fd, size, &v2, &hdr);
        if (status != TILEFILE_OK)
            return close_with(fd, status);
        memset(tf, 0, sizeof *tf);
        tf->header = hdr;
        tf->format = TILEFILE_FORMAT_V2;
        tf->points = NULL;
        tf->map = NULL;
        tf->size = size;
        tf->v2 = v2; /* owns fd */
        tilefile_stat_take(&st, &tf->open_stat);
        return TILEFILE_OK;
    }

    if (got_probe < 8u || memcmp(probe, BUILD_MAGIC, 8) != 0)
        return close_with(fd, TILEFILE_NOT_GPT);
    if (size < BUILD_HEADER_SIZE) { /* too small to be worth mapping: read it to say what is wrong */
        unsigned char head[BUILD_HEADER_SIZE];
        size_t want_head = (size_t)size;
        size_t got = 0;
        while (got < want_head && got < sizeof head) {
            size_t rem = want_head - got;
            if (rem > sizeof head - got)
                rem = sizeof head - got;
            ssize_t r = sys_pread(fd, head + got, rem, (off_t)got);
            if (r < 0 && errno == EINTR)
                continue;
            if (r < 0)
                return close_with(fd, TILEFILE_OPEN_ERROR);
            if (r == 0 || (size_t)r > rem)
                return close_with(fd, TILEFILE_CORRUPT);
            got += (size_t)r;
        }
        close(fd);
        return tilefile_check(head, got, tf);
    }
    if (size > SIZE_MAX)
        return close_with(fd, TILEFILE_SIZE_MISMATCH);
    void *map = mmap(NULL, (size_t)size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map == MAP_FAILED)
        return close_with(fd, TILEFILE_OPEN_ERROR);
    enum tilefile_status status = tilefile_check(map, (size_t)size, tf);
    if (status != TILEFILE_OK) {
        munmap(map, (size_t)size);
        return close_with(fd, status);
    }
    tf->map = map;
    tf->v1_fd_plus1 = fd + 1; /* kept open for fstat() mutation detection in /healthz */
    tilefile_stat_take(&st, &tf->open_stat);
    return TILEFILE_OK;
}
#else
enum tilefile_status tilefile_open(const char *path, struct tilefile *tf)
{
    (void)path;
    (void)tf;
    errno = ENOSYS;
    return TILEFILE_OPEN_ERROR;
}
#endif

const char *tilefile_reason(enum tilefile_status status)
{
    switch (status) {
    case TILEFILE_OK:
        break;
    case TILEFILE_OPEN_ERROR:
        return errno != 0 ? strerror(errno) : "read error";
    case TILEFILE_NOT_REGULAR:
        return "not a regular file";
    case TILEFILE_NOT_GPT:
        return "not a .gpt file (it doesn't start with the GPSTILE or GPSTILE2 label)";
    case TILEFILE_UNFINISHED:
        return "an unfinished .gpt (its build was stopped before the end): build it again";
    case TILEFILE_BAD_VERSION:
        return "a .gpt version this gpstiles can't read (it reads v1 .gpt and v2 .gpt2)";
    case TILEFILE_BAD_HEADER:
        return "broken .gpt: invalid header size, flags or reserved bytes";
    case TILEFILE_CUT_SHORT:
        return "broken .gpt: cut short inside the header";
    case TILEFILE_SIZE_MISMATCH:
        return "broken .gpt: the file size doesn't match the header's point count or layout";
    case TILEFILE_BAD_STATS:
        return "broken .gpt: impossible header stats (bounds, view box or densest pixels)";
    case TILEFILE_CORRUPT:
        return "broken .gpt: checksum mismatch or corrupt structure";
    case TILEFILE_NO_MEMORY:
        return "out of memory";
    }
    return "can't be read";
}

enum tilefile_status tilefile_open_v2_fd(int fd, uint64_t size, const struct tilefile_stat_snap *open_stat,
                                         struct tilefile *tf)
{
    if (fd < 0 || tf == NULL)
        return TILEFILE_OPEN_ERROR;
    struct gpt2_file *v2 = NULL;
    struct build_header hdr;
    enum tilefile_status status = gpt2_open_fd(fd, size, &v2, &hdr);
    if (status != TILEFILE_OK)
        return status;
    memset(tf, 0, sizeof *tf);
    tf->header = hdr;
    tf->format = TILEFILE_FORMAT_V2;
    tf->size = size;
    tf->v2 = v2;
    if (open_stat != NULL)
        tf->open_stat = *open_stat;
    return TILEFILE_OK;
}

void tilefile_close(struct tilefile *tf)
{
    if (tf == NULL)
        return;
#ifndef GPSTILES_WASM
    if (tf->map != NULL)
        munmap(tf->map, (size_t)tf->size);
    if (tf->v1_fd_plus1 > 0) {
        close(tf->v1_fd_plus1 - 1);
        tf->v1_fd_plus1 = 0;
    }
#endif
    if (tf->v2 != NULL)
        gpt2_close(tf->v2);
    tf->map = NULL;
    tf->points = NULL;
    tf->v2 = NULL;
}

uint64_t tilefile_superblocks(const struct tilefile *tf)
{
    return tf != NULL && tf->format == TILEFILE_FORMAT_V2 ? gpt2_block_count(tf->v2) : 0u;
}

uint64_t tilefile_pyramid_tiles(const struct tilefile *tf)
{
    return tf != NULL && tf->format == TILEFILE_FORMAT_V2 ? gpt2_pyr_count(tf->v2) : 0u;
}

uint64_t tilefile_dataset_id(const struct tilefile *tf)
{
    return tf != NULL && tf->format == TILEFILE_FORMAT_V2 ? gpt2_dataset_id(tf->v2) : 0u;
}

void tilefile_set_cache(struct tilefile *tf, struct blkcache *cache)
{
    if (tf != NULL && tf->format == TILEFILE_FORMAT_V2 && tf->v2 != NULL)
        gpt2_set_cache(tf->v2, cache);
}

void tilefile_set_bypass_cache(const struct tilefile *tf, int bypass)
{
    if (tf != NULL && tf->format == TILEFILE_FORMAT_V2 && tf->v2 != NULL)
        gpt2_set_bypass_cache(tf->v2, bypass);
}

uint64_t tilefile_rotate_cache_epoch(const struct tilefile *tf)
{
    if (tf != NULL && tf->format == TILEFILE_FORMAT_V2 && tf->v2 != NULL)
        return gpt2_rotate_cache_epoch(tf->v2);
    return 0u;
}

void tilefile_purge_cache(const struct tilefile *tf)
{
    if (tf != NULL && tf->format == TILEFILE_FORMAT_V2 && tf->v2 != NULL)
        gpt2_purge_cache(tf->v2);
}

int tilefile_verify_open_header(const struct tilefile *tf)
{
    if (tf != NULL && tf->format == TILEFILE_FORMAT_V2 && tf->v2 != NULL)
        return gpt2_verify_open_header(tf->v2);
    return 0;
}

int tilefile_header_fingerprint(const struct tilefile *tf, uint64_t *fp1, uint64_t *fp2)
{
    if (tf == NULL || tf->format != TILEFILE_FORMAT_V2 || tf->v2 == NULL)
        return -1;
    gpt2_header_fingerprint(tf->v2, fp1, fp2);
    return 0;
}

enum tilefile_stat_cmp tilefile_stat_compare(const struct tilefile_stat_snap *base,
                                             const struct tilefile_stat_snap *cur)
{
    if (base == NULL || cur == NULL || !base->valid || !cur->valid)
        return TILEFILE_STAT_MUTATED;
    if (base->dev != cur->dev || base->ino != cur->ino || base->size != cur->size ||
        base->mtime_sec != cur->mtime_sec || base->mtime_nsec != cur->mtime_nsec)
        return TILEFILE_STAT_MUTATED;
    if (base->ctime_sec != cur->ctime_sec || base->ctime_nsec != cur->ctime_nsec)
        return TILEFILE_STAT_CTIME_ONLY;
    return TILEFILE_STAT_UNCHANGED;
}

enum tilefile_stat_cmp tilefile_check_stat_against(const struct tilefile *tf,
                                                   const struct tilefile_stat_snap *base,
                                                   struct tilefile_stat_snap *cur_out)
{
#ifdef GPSTILES_WASM
    (void)tf;
    (void)base;
    (void)cur_out;
    return TILEFILE_STAT_NO_FD;
#else
    if (tf == NULL || base == NULL || !base->valid)
        return TILEFILE_STAT_NO_FD;
    int fd = -1;
    if (tf->format == TILEFILE_FORMAT_V2 && tf->v2 != NULL)
        fd = gpt2_fd(tf->v2);
    else if (tf->format == TILEFILE_FORMAT_V1 && tf->v1_fd_plus1 > 0)
        fd = tf->v1_fd_plus1 - 1;
    if (fd < 0)
        return TILEFILE_STAT_NO_FD;
    struct stat st;
    if (sys_fstat(fd, &st) != 0)
        return TILEFILE_STAT_MUTATED;
    struct tilefile_stat_snap cur;
    tilefile_stat_take(&st, &cur);
    if (cur_out != NULL)
        *cur_out = cur;
    return tilefile_stat_compare(base, &cur);
#endif
}

enum tilefile_stat_cmp tilefile_check_stat(const struct tilefile *tf)
{
    if (tf == NULL)
        return TILEFILE_STAT_NO_FD;
    return tilefile_check_stat_against(tf, &tf->open_stat, NULL);
}

int tilefile_has_time(const struct tilefile *tf)
{
    return tf != NULL && tf->format == TILEFILE_FORMAT_V2 && gpt2_wm(tf->v2) != NULL;
}

const struct wm_index *tilefile_wm(const struct tilefile *tf)
{
    return tf != NULL && tf->format == TILEFILE_FORMAT_V2 ? gpt2_wm(tf->v2) : NULL;
}

int tilefile_time_info(const struct tilefile *tf, int64_t *time_min, int64_t *time_max,
                       uint32_t *time_step, uint32_t *time_bits)
{
    const struct wm_index *wm = tilefile_wm(tf);
    if (wm == NULL)
        return -1;
    const struct wm_params *p = wm_get_params(wm);
    if (time_min != NULL)
        *time_min = wm_time_min(p);
    if (time_max != NULL)
        *time_max = wm_time_max(p);
    if (time_step != NULL)
        *time_step = p->t_step;
    if (time_bits != NULL)
        *time_bits = p->wm_bits;
    return 0;
}

int tilefile_epoch_slot_info(const struct tilefile *tf, struct gpt2_epoch_slot *out)
{
    if (tf == NULL || tf->format != TILEFILE_FORMAT_V2 || tf->v2 == NULL) {
        if (out != NULL)
            memset(out, 0, sizeof *out);
        return 0;
    }
    return gpt2_epoch_slot_info(tf->v2, out);
}

void tilefile_time_limits(const struct tilefile *tf, int64_t *first, int64_t *last)
{
    const struct wm_params *p = wm_get_params(tilefile_wm(tf));
    *first = wm_first_time(p);
    *last = wm_last_time(p);
}

int tilefile_count_tile_time(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y,
                             int64_t t0, int64_t t1, uint64_t *count_out)
{
    if (tf == NULL || count_out == NULL || zoom > GEO_MAX_ZOOM ||
        ((uint64_t)x >> zoom) != 0u || ((uint64_t)y >> zoom) != 0u || !tilefile_has_time(tf))
        return -1;
    const struct wm_index *wm = tilefile_wm(tf);
    struct wm_time_filter flt;
    if (wm_make_filter(wm_get_params(wm), t0, t1, &flt) != 0)
        return -1;
    uint64_t first = 0, end = tf->header.count;
    if (zoom > 0u) {
        uint64_t low = geo_code((uint32_t)((uint64_t)x << (32u - zoom)), (uint32_t)((uint64_t)y << (32u - zoom)));
        uint64_t high = low | (UINT64_MAX >> (2u * zoom));
        struct gpt2_cursor *gc = gpt2_cursor_acquire(tf->v2);
        if (gc == NULL)
            return -2;
        int grc = gpt2_lower_bound(gc, 0u, tf->header.count, low, &first, NULL);
        if (grc == 0 && high < UINT64_MAX)
            grc = gpt2_lower_bound(gc, first, tf->header.count, high + 1u, &end, NULL);
        enum gpt2_err_code gerr = gpt2_cursor_error(gc)->code;
        gpt2_cursor_release(gc);
        if (grc != 0)
            return gerr == GPT2_E_NOMEM ? -2 : gerr == GPT2_E_ARG ? -1 : gerr == GPT2_E_IO ? -4 : -3;
    }
    if (flt.empty || first == end) {
        *count_out = 0;
        return 0;
    }
    if (!flt.active) {
        *count_out = end - first;
        return 0;
    }
    struct wm_cursor *wc = wm_cursor_acquire(wm);
    if (wc == NULL)
        return -2;
    int rc = wm_window_count(wc, first, end, &flt, count_out);
    enum wm_err we = wm_cursor_error(wc);
    wm_cursor_release(wc);
    if (rc != 0)
        return we == WM_E_NOMEM ? -2 : we == WM_E_ARG ? -1 : we == WM_E_IO ? -4 : -3;
    return 0;
}

int tilefile_tile_counts_v2(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y,
                            uint64_t counts[256 * 256], uint64_t *points_out)
{
    if (tf == NULL || counts == NULL || points_out == NULL || tf->format != TILEFILE_FORMAT_V2 || tf->v2 == NULL ||
        zoom > GEO_MAX_ZOOM || ((uint64_t)x >> zoom) != 0u || ((uint64_t)y >> zoom) != 0u)
        return -1;
    struct gpt2_cursor *cur = gpt2_cursor_acquire(tf->v2);
    if (cur == NULL)
        return -2;
    int rc = gpt2_tile_counts(cur, zoom, x, y, counts, points_out);
    enum gpt2_err_code err = gpt2_cursor_error(cur)->code;
    gpt2_cursor_release(cur);
    if (rc != 0)
        return err == GPT2_E_NOMEM ? -2 : err == GPT2_E_ARG ? -1 : err == GPT2_E_IO ? -4 : -3;
    return 0;
}

int tilefile_tile_counts_time(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y,
                              int64_t t0, int64_t t1, uint64_t counts[256 * 256], uint64_t *points_out)
{
    if (tf == NULL || counts == NULL || points_out == NULL || zoom > GEO_MAX_ZOOM ||
        ((uint64_t)x >> zoom) != 0u || ((uint64_t)y >> zoom) != 0u || !tilefile_has_time(tf))
        return -1;
    const struct wm_index *wm = tilefile_wm(tf);
    struct wm_time_filter flt;
    if (wm_make_filter(wm_get_params(wm), t0, t1, &flt) != 0)
        return -1;
    enum gpt2_err_code err = GPT2_OK;
    if (gpt2_tile_counts_time(tf->v2, zoom, x, y, &flt, counts, points_out, &err) != 0)
        return err == GPT2_E_NOMEM ? -2
               : err == GPT2_E_ARG ? -1
               : err == GPT2_E_IO  ? -4
                                   : -3;
    return 0;
}

int tilefile_read_code(const struct tilefile *tf, uint64_t i, uint64_t *code_out)
{
    if (tf == NULL || code_out == NULL || i >= tf->header.count)
        return -1;
    if (tf->format == TILEFILE_FORMAT_V2) {
        struct gpt2_cursor *c = gpt2_cursor_acquire(tf->v2);
        if (c == NULL)
            return -2;
        int rc = gpt2_read_code(c, i, code_out);
        enum gpt2_err_code err = gpt2_cursor_error(c)->code;
        gpt2_cursor_release(c);
        return rc == 0 ? 0 : (err == GPT2_E_NOMEM ? -2 : -1);
    }
    *code_out = load_le64(tf->points + 8 * i);
    return 0;
}

int tilefile_find_lower_bound(const struct tilefile *tf, uint64_t lo, uint64_t hi, uint64_t value,
                              uint64_t *out_idx, uint64_t *comparisons)
{
    if (tf == NULL || out_idx == NULL)
        return -1;
    if (hi > tf->header.count)
        hi = tf->header.count;
    if (lo > hi)
        lo = hi;
    if (tf->format == TILEFILE_FORMAT_V2) {
        struct gpt2_cursor *c = gpt2_cursor_acquire(tf->v2);
        if (c == NULL)
            return -2;
        int rc = gpt2_lower_bound(c, lo, hi, value, out_idx, comparisons);
        enum gpt2_err_code err = gpt2_cursor_error(c)->code;
        gpt2_cursor_release(c);
        return rc == 0 ? 0 : (err == GPT2_E_NOMEM ? -2 : -1);
    }
    uint64_t probes = 0;
    while (lo < hi) {
        uint64_t middle = lo + (hi - lo) / 2;
        probes++;
        if (load_le64(tf->points + 8 * middle) < value)
            lo = middle + 1;
        else
            hi = middle;
    }
    if (comparisons != NULL)
        *comparisons += probes;
    *out_idx = lo;
    return 0;
}

int tilefile_find_tile(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y,
                       uint64_t *first, uint64_t *end)
{
    if (tf == NULL || first == NULL || end == NULL || zoom > GEO_MAX_ZOOM ||
        ((uint64_t)x >> zoom) != 0u || ((uint64_t)y >> zoom) != 0u)
        return -1;
    uint64_t count = tf->header.count;
    if (zoom == 0u) {
        *first = 0u;
        *end = count;
        return 0;
    }
    uint64_t low = geo_code((uint32_t)((uint64_t)x << (32u - zoom)), (uint32_t)((uint64_t)y << (32u - zoom)));
    uint64_t high = low | (UINT64_MAX >> (2u * zoom));
    if (tf->format == TILEFILE_FORMAT_V2) {
        struct gpt2_cursor *c = gpt2_cursor_acquire(tf->v2);
        if (c == NULL)
            return -2;
        int rc = gpt2_lower_bound(c, 0, count, low, first, NULL);
        if (rc == 0) {
            if (high == UINT64_MAX)
                *end = count;
            else
                rc = gpt2_lower_bound(c, *first, count, high + 1u, end, NULL);
        }
        enum gpt2_err_code err = gpt2_cursor_error(c)->code;
        gpt2_cursor_release(c);
        return rc == 0 ? 0 : (err == GPT2_E_NOMEM ? -2 : -1);
    }
    if (tilefile_find_lower_bound(tf, 0, count, low, first, NULL) != 0)
        return -1;
    *end = high == UINT64_MAX ? count : 0u;
    if (high < UINT64_MAX && tilefile_find_lower_bound(tf, *first, count, high + 1u, end, NULL) != 0)
        return -1;
    return 0;
}

uint64_t tilefile_code(const struct tilefile *tf, uint64_t i)
{
    uint64_t code = 0;
    if (tf->format == TILEFILE_FORMAT_V2) {
        (void)tilefile_read_code(tf, i, &code);
        return code;
    }
    return load_le64(tf->points + 8 * i);
}

uint64_t tilefile_lower_bound_counted(const struct tilefile *tf, uint64_t lo, uint64_t hi, uint64_t value,
                                      uint64_t *comparisons)
{
    uint64_t idx = hi > tf->header.count ? tf->header.count : hi;
    (void)tilefile_find_lower_bound(tf, lo, hi, value, &idx, comparisons);
    return idx;
}

uint64_t tilefile_lower_bound(const struct tilefile *tf, uint64_t lo, uint64_t hi, uint64_t value)
{
    return tilefile_lower_bound_counted(tf, lo, hi, value, NULL);
}

void tilefile_range(const struct tilefile *tf, uint64_t low, uint64_t high, uint64_t *first, uint64_t *end)
{
    uint64_t count = tf->header.count;
    *first = tilefile_lower_bound(tf, 0, count, low);
    if (low > high) {
        *end = *first;
        return;
    }
    *end = high == UINT64_MAX ? count : tilefile_lower_bound(tf, *first, count, high + 1);
}

void tilefile_tile(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y, uint64_t *first,
                   uint64_t *end)
{
    /* The tile's codes share their top 2 × zoom bits: the tile's corner, with every lower bit 0 to 1. */
    if (zoom == 0u) {
        *first = 0u;
        *end = tf->header.count;
        return;
    }
    uint64_t low = geo_code((uint32_t)((uint64_t)x << (32 - zoom)), (uint32_t)((uint64_t)y << (32 - zoom)));
    tilefile_range(tf, low, low | (UINT64_MAX >> (2 * zoom)), first, end);
}
