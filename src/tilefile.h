/* tilefile.h: reads a v1 .gpt (mmap) or v2 .gpt2 (pure pread(), zero mmap) file (DESIGN §5.4,
 * §9.3) and finds the slice of sorted points inside a tile. Replace an open dataset only by
 * renaming a new file over it (build does): rewriting it in place can crash or corrupt a reader. */
#ifndef TILEFILE_H
#define TILEFILE_H

#include <stddef.h>
#include <stdint.h>

#include "build.h"

struct gpt2_file; /* defined in gpt2.h (only for TILEFILE_FORMAT_V2) */
struct blkcache;  /* defined in cache.h (optional checked-data cache for v2) */

enum tilefile_format {
    TILEFILE_FORMAT_V1 = 1,
    TILEFILE_FORMAT_V2 = 2
};

/* Open-time regular-file stat snapshot for reactor-inline ETag mutation detection (Step 27). */
struct tilefile_stat_snap {
    uint64_t dev;
    uint64_t ino;
    uint64_t size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    int64_t ctime_sec;
    int64_t ctime_nsec;
    int valid;
};

enum tilefile_stat_cmp {
    TILEFILE_STAT_UNCHANGED = 0,  /* dev, ino, size, mtime, ctime all identical */
    TILEFILE_STAT_CTIME_ONLY = 1, /* only ctime changed (e.g. chmod or atomic rename replacing path) */
    TILEFILE_STAT_MUTATED = 2,    /* fstat failed, or dev/ino/size/mtime changed */
    TILEFILE_STAT_NO_FD = 3       /* v1 mmap or buffer-backed handle without live fd */
};

struct tilefile {
    struct build_header header;
    enum tilefile_format format;
    const unsigned char *points; /* v1 only: header.count little-endian uint64 codes (NULL for v2) */
    void *map;                   /* v1 mmap base, or NULL (tilefile_check / v2) */
    int v1_fd_plus1;             /* v1 open fd + 1 for fstat() health checks (0 when buffer-backed or v2) */
    uint64_t size;               /* bytes in the whole file (64-bit safe on 32-bit platforms) */
    struct gpt2_file *v2;        /* v2 handle (NULL for v1); owns fd or borrows check buffer */
    struct tilefile_stat_snap open_stat;
};

enum tilefile_status {
    TILEFILE_OK,
    TILEFILE_OPEN_ERROR,    /* can't open or map it: errno says why */
    TILEFILE_NOT_REGULAR,   /* a folder, pipe or device */
    TILEFILE_NOT_GPT,       /* wrong label */
    TILEFILE_UNFINISHED,    /* version 0: written by a build that was stopped before the end */
    TILEFILE_BAD_VERSION,   /* a version this program can't read */
    TILEFILE_BAD_HEADER,    /* header size/flags/reserved fields invalid */
    TILEFILE_CUT_SHORT,     /* smaller than the header */
    TILEFILE_SIZE_MISMATCH, /* file size doesn't match header counts/section layout */
    TILEFILE_BAD_STATS,     /* header stats that no build writes */
    TILEFILE_CORRUPT,       /* CRC-32 mismatch or structurally inconsistent directory/pyramid */
    TILEFILE_NO_MEMORY      /* out of memory while loading metadata */
};

/* 1 if header stats could have been written by build (shared by v1 and v2 validation). */
int tilefile_stats_possible(const struct build_header *h);

/* Checks that the `size` bytes at `data` are a v1 .gpt or v2 .gpt2 and, if so, fills *tf (map NULL).
 * Pure: no files. For v2 buffers, callers must call tilefile_close(tf) when done (v1 has no
 * allocation when opened via tilefile_check). */
enum tilefile_status tilefile_check(const unsigned char *data, size_t size, struct tilefile *tf);

/* Opens and checks the .gpt (mmap) or .gpt2 (pure pread(), never mmap) at `path`. Only on
 * TILEFILE_OK is *tf filled and resources kept open until tilefile_close. */
enum tilefile_status tilefile_open(const char *path, struct tilefile *tf);

/* Why a file can't be used, for people; for TILEFILE_OPEN_ERROR it reads errno. */
const char *tilefile_reason(enum tilefile_status status);
/* Opens a v2 .gpt2 from an already-open regular-file descriptor (e.g. openat(..., O_NOFOLLOW)).
 * On TILEFILE_OK, *tf takes ownership of `fd` and records its fstat() snapshot. On error, caller still owns `fd`. */
enum tilefile_status tilefile_open_v2_fd(int fd, uint64_t size, const struct tilefile_stat_snap *open_stat,
                                         struct tilefile *tf);
void tilefile_close(struct tilefile *tf);

/* v2 metadata and cache helpers (return 0 / no-op for v1).
 * When a blkcache is attached, the caller must keep it alive until tilefile_close(tf)
 * or until detaching via tilefile_set_cache(tf, NULL). */
uint64_t tilefile_superblocks(const struct tilefile *tf);
uint64_t tilefile_pyramid_tiles(const struct tilefile *tf);
uint64_t tilefile_dataset_id(const struct tilefile *tf);
void tilefile_set_cache(struct tilefile *tf, struct blkcache *cache);
void tilefile_set_bypass_cache(const struct tilefile *tf, int bypass);
uint64_t tilefile_rotate_cache_epoch(const struct tilefile *tf);
void tilefile_purge_cache(const struct tilefile *tf);
int tilefile_verify_open_header(const struct tilefile *tf);
int tilefile_header_fingerprint(const struct tilefile *tf, uint64_t *fp1, uint64_t *fp2);
#ifndef GPSTILES_WASM
struct stat;
/* What fstat() or stat() said about a file, for tilefile_stat_compare(). */
void tilefile_stat_take(const struct stat *st, struct tilefile_stat_snap *out);
/* Call this between looking at n files and reading them. It waits until a file that changes from now on gets another ctime than
 * the one in `snaps`: Linux dates changes by a clock that stands still for 1 to 10 ms, and some file systems keep only whole
 * or even seconds. Files that weren't changed just now are not waited for, and none for more than 3 seconds. */
void tilefile_stat_settle(const struct tilefile_stat_snap *snaps, uint32_t n);
#endif
enum tilefile_stat_cmp tilefile_stat_compare(const struct tilefile_stat_snap *base,
                                             const struct tilefile_stat_snap *cur);
enum tilefile_stat_cmp tilefile_check_stat_against(const struct tilefile *tf,
                                                   const struct tilefile_stat_snap *base,
                                                   struct tilefile_stat_snap *cur_out);
enum tilefile_stat_cmp tilefile_check_stat(const struct tilefile *tf);

/* Optional Step 21 Wavelet-Matrix time index helpers (return 0 / NULL for v1 or untimed v2). */
struct wm_index;
int tilefile_has_time(const struct tilefile *tf);
const struct wm_index *tilefile_wm(const struct tilefile *tf);
int tilefile_time_info(const struct tilefile *tf, int64_t *time_min, int64_t *time_max,
                       uint32_t *time_step, uint32_t *time_bits);
struct gpt2_epoch_slot;
int tilefile_epoch_slot_info(const struct tilefile *tf, struct gpt2_epoch_slot *out);
/* The first and the last of a timed file's times, as it knows them: to the second, or the starts of two steps. */
void tilefile_time_limits(const struct tilefile *tf, int64_t *first, int64_t *last);
/* Counts points of tile zoom/x/y within inclusive quantized [t0, t1] into *count_out.
 * Returns 0 on success, -1 on invalid tile/no-time/t0>t1, -2 on OOM, -3 on corrupt data, or -4 on I/O error. */
int tilefile_count_tile_time(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y,
                             int64_t t0, int64_t t1, uint64_t *count_out);
/* Counts pixels (256 * 256) of a v2 .gpt2 tile zoom/x/y without PNG encoding (verifies all touched
 * superblock/pyramid CRCs). Returns 0 on success, -1 invalid/non-v2, -2 OOM, -3 corrupt, -4 I/O error. */
int tilefile_tile_counts_v2(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y,
                            uint64_t counts[256 * 256], uint64_t *points_out);
/* Counts pixels (256 * 256) of tile zoom/x/y within [t0, t1]. Returns 0 on success, -1 on invalid
 * tile/no-time/t0>t1, -2 on OOM, -3 on corrupt .gpt2/WM data, or -4 on pread I/O error. */
int tilefile_tile_counts_time(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y,
                              int64_t t0, int64_t t1, uint64_t counts[256 * 256], uint64_t *points_out);

/* Checked read of the i-th code (i < header.count). Returns 0 with *code_out set, -2 on OOM,
 * or -1 on I/O, CRC, or out-of-range error. */
int tilefile_read_code(const struct tilefile *tf, uint64_t i, uint64_t *code_out);

/* Checked lower bound in [lo, hi) whose code >= value. Returns 0 with *out_idx set (adding actual
 * comparisons to *comparisons when non-NULL), -2 on OOM, or -1 on I/O or CRC error. */
int tilefile_find_lower_bound(const struct tilefile *tf, uint64_t lo, uint64_t hi, uint64_t value,
                              uint64_t *out_idx, uint64_t *comparisons);

/* Checked slice of tile zoom/x/y (zoom <= GEO_MAX_ZOOM, x and y < 2^zoom). Returns 0, -2 on OOM,
 * or -1 on I/O or CRC error. */
int tilefile_find_tile(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y,
                       uint64_t *first, uint64_t *end);

/* Unchecked v1-only helpers (callers handling .gpt2 must use the checked variants above so
 * CRC/I/O/OOM errors are never hidden). */
uint64_t tilefile_code(const struct tilefile *tf, uint64_t i);
uint64_t tilefile_lower_bound(const struct tilefile *tf, uint64_t lo, uint64_t hi, uint64_t value);
uint64_t tilefile_lower_bound_counted(const struct tilefile *tf, uint64_t lo, uint64_t hi, uint64_t value,
                                      uint64_t *comparisons);
void tilefile_range(const struct tilefile *tf, uint64_t low, uint64_t high, uint64_t *first, uint64_t *end);
void tilefile_tile(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y, uint64_t *first,
                   uint64_t *end);

/* Thread-local forensic error detail recorded by gpt2/wm readers so HTTP 5xx logs report the exact
 * failing section, block/offset and errno without breaking Step 13 cross-builds of render.c. */
void tilefile_clear_error(void);
void tilefile_record_error(const char *source, const char *what, uint64_t where, int has_where, int sys_errno);
const char *tilefile_last_error(void);

/* Thread-local query execution counters for CLI --explain (DESIGN §12.9, step 25). */
struct tilefile_explain {
    uint64_t chunk_reads; /* pread() / source reads for WM chunks, superblocks, and pyramid blobs */
    uint64_t cache_hits;  /* checked-data cache hits (0 pread, 0 CRC-32) */
    uint64_t bytes_crc;   /* total bytes CRC-32 verified during the query */
    uint64_t ranks;       /* WM line rank1 evaluations */
    uint64_t intervals;   /* K: WM intervals evaluated */
    uint64_t edges;       /* boundary edge cells scanned during area walks */
    uint64_t wm_extracts; /* wm_extract() calls */
    uint64_t by_time;     /* files that were asked by their points in the order of times (docs/FORMAT.md 4.8), */
    uint64_t by_track;    /* and name by name (4.11) */
};

void tilefile_explain_reset(void);
void tilefile_explain_get(struct tilefile_explain *out);
void tilefile_explain_add(const struct tilefile_explain *delta);
void tilefile_explain_inc_chunk_reads(uint64_t n);
void tilefile_explain_inc_cache_hits(uint64_t n);
void tilefile_explain_inc_bytes_crc(uint64_t n);
void tilefile_explain_inc_ranks(uint64_t n);
void tilefile_explain_inc_intervals(uint64_t n);
void tilefile_explain_inc_edges(uint64_t n);
void tilefile_explain_inc_wm_extracts(uint64_t n);
void tilefile_explain_inc_by_time(void);
void tilefile_explain_inc_by_track(void);

/* Process-wide call-site counters for Prometheus /metrics (relaxed atomics, updated directly by
 * gpt2/wm read sites and render_png() on any thread — reactor or worker). */
uint64_t tilefile_total_chunk_reads(void);
void tilefile_inc_png_encodes(uint64_t n);
uint64_t tilefile_total_png_encodes(void);

/* One reusable 65,536-pixel count buffer (512 KiB) per thread for timed tile rendering (no 512 KiB malloc and
 * page faults per request); kept in the thread's context (threadctx.h, which frees it). */
uint64_t *tilefile_counts_acquire(int *owned_out);
void tilefile_counts_release(uint64_t *counts, int owned);

#endif
