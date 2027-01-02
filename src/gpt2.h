/* gpt2.h: v2 out-of-RAM compressed tile file (.gpt2) builder, pure-pread() reader, and per-query
 * cursor (DESIGN §9.3, step 20). Uses superblocked FOR-64 with per-superblock CRC-32 and a sparse
 * dense-tile pyramid stored in Morton cell order. Zero mmap; immutable after open for thread safety. */
#ifndef GPT2_H
#define GPT2_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "build.h"
#include "for64.h"
#include "tilefile.h"
#include "wm.h"

#define GPT2_MAGIC "GPSTILE2"           /* 8 exact bytes (no NUL) */
#define GPT2_VERSION 2u
#define GPT2_HEADER_SIZE 512u
#define GPT2_FLAG_WM_TIME 1u            /* header flags bit 0: Wavelet Matrix time index present */
#define GPT2_FLAG_EPOCH_SLOT 2u         /* header flags bit 1: aligned 2^16-bucket epoch slot (requires bit 0) */
#define GPT2_FLAG_LOCAL_WM_BASE 4u      /* header flags bit 2: the time index counts from inside the slot (requires bit 1) */
#define GPT2_FLAG_SECTIONS 8u           /* header flags bit 3: there are sections, named in bytes 408..503 */
#define GPT2_FLAG_SECONDS 16u           /* header flags bit 4: the points' seconds are known, not only their time steps (requires bit 0) */
#define GPT2_SECTIONS 4u                /* so many at most */
#define GPT2_TIME_ORDER "TORD"          /* the section with the points once more, in the order of their times (requires bit 0) */
#define GPT2_SECONDS "SECS"             /* the section with the points' seconds; bit 4 without it: a time step is one second */
#define GPT2_VALUES "VALS"              /* the section with the points' values (requires bit 0) */
#define GPT2_TRACKS "TRAK"              /* the section with the points once more, name by name of one category (requires bit 4 and the values) */
#define GPT2_DEFAULT_PYR_THRESH 131072u /* 32 * 4096 points */
#define GPT2_MIN_PYR_THRESH 4096u       /* >= 4096 rejects empty-sibling pidx entries against first_keys[] */
#define GPT2_MAX_PYR_THRESH 131072u     /* caps sparse tile scans to at most 33 superblocks */
#define GPT2_TILE_PIXELS 65536u
#define GPT2_MAX_PYR_BLOB 655360u    /* 65,536 * 10 bytes worst-case LEB128 */
#define GPT2_PENTRY_WIRE_SIZE 32u

struct blkcache;
struct gpt2_file;
struct gpt2_writer;
struct columns;
struct gpt2_cursor;

enum gpt2_err_code {
    GPT2_OK = 0,
    GPT2_E_ARG,
    GPT2_E_IO,
    GPT2_E_CORRUPT,
    GPT2_E_NOMEM,
    GPT2_E_LIMIT
};

struct gpt2_error {
    enum gpt2_err_code code;
    int sys_errno;
    const char *what;
    uint64_t where; /* superblock index or tile_key */
};

/* ---- Streaming Out-of-Core Writer ---- */

/* Starts a streaming .gpt2 write to seekable read-write `out` (such as open_temp_beside's w+b FILE*).
 * Writes a 512-byte unfinished placeholder (version 0). `pyr_thresh` == 0 uses GPT2_DEFAULT_PYR_THRESH.
 * Returns BUILD_OK with *w_out allocated, or BUILD_NO_MEMORY / BUILD_WRITE_ERROR. */
enum build_status gpt2_writer_start(FILE *out, uint64_t total_points, uint64_t pyr_thresh,
                                    struct gpt2_writer **w_out);

/* Timed variant: when wm_p != NULL and total_points > 0, spools quantized uint16 buckets during
 * Phase 1 and appends a Wavelet Matrix section after pidx before backpatching the header. */
enum build_status gpt2_writer_start_timed(FILE *out, uint64_t total_points, uint64_t pyr_thresh,
                                          const struct wm_params *wm_p, const struct wm_tmp_factory *tmp,
                                          uint64_t mem_budget, struct gpt2_writer **w_out);

/* Optional Step 38 epoch-slot metadata (valid iff GPT2_FLAG_EPOCH_SLOT is set in header flags). */
struct gpt2_epoch_slot {
    int has_slot;
    int64_t grid_anchor;
    int64_t slot_index;
    int64_t t_epoch; /* where the slot starts; the time index starts at or after it */
    int64_t t_data_min;
    int64_t t_data_min_q;
    int64_t t_data_max_q;
};

/* Exact overflow-free grid math: maps raw timestamp `ts` onto global grid `(anchor, step)` with
 * 65,536-bucket slots (slot = floor_div(floor_div(ts - anchor, step), 65536), t_epoch = anchor + slot * 65536 * step).
 * Returns 0 on success, or -1 if inputs or t_epoch fall outside [IMPORT_TIME_MIN, IMPORT_TIME_MAX] or step == 0. */
int gpt2_compute_epoch_slot(int64_t anchor, uint32_t step, int64_t ts, int64_t *slot_out, int64_t *t_epoch_out);
/* Exact overflow-free reverse map: computes t_epoch = anchor + slot * 65536 * step in [IMPORT_TIME_MIN, IMPORT_TIME_MAX]. */
int gpt2_slot_epoch(int64_t anchor, uint32_t step, int64_t slot, int64_t *t_epoch_out);

/* The time index for a file holding [t_min, t_max] of one slot. Its buckets count from the slot's bucket `base`, a multiple of
 * 2^(wm_bits - 1), in the fewest bits that reach t_max: one bit more than the file's own length needs, at worst, wherever in
 * the slot it lies (counting from the slot's start took 15 bits for January 2010 of the NYC taxis instead of 11). The multiple keeps
 * histograms over many files exact: a bin never begins between two halves of an index level. -1: not all in `slot`. */
int gpt2_slot_wm_params(int64_t anchor, uint32_t step, int64_t slot, int64_t t_min, int64_t t_max, struct wm_params *out);

/* Tags an active timed writer to emit GPT2_FLAG_EPOCH_SLOT metadata in header bytes 380..403 (and GPT2_FLAG_LOCAL_WM_BASE
 * if its time index doesn't start with the slot). */
void gpt2_writer_set_epoch_slot(struct gpt2_writer *w, int64_t grid_anchor, int64_t slot_index, int64_t t_data_min);

/* Has the writer put the points into the file once more, in the order of their times. Before the first push. Changes nothing
 * for a writer without times. Returns BUILD_OK or BUILD_NO_MEMORY. */
enum build_status gpt2_writer_set_time_order(struct gpt2_writer *w);

/* Has the writer keep the points' seconds, not only their time steps. Before the first push; the limits of the times (in wm_params and
 * gpt2_writer_set_epoch_slot) must be exact then. Changes nothing for a writer without times. Returns BUILD_OK, BUILD_STEP_TOO_LONG,
 * BUILD_NO_MEMORY or BUILD_TEMP_ERROR. */
enum build_status gpt2_writer_set_seconds(struct gpt2_writer *w);
/* Before the first point: all points have values in these columns, which must stay. Returns BUILD_OK, BUILD_NO_MEMORY or BUILD_TEMP_ERROR. */
enum build_status gpt2_writer_set_values(struct gpt2_writer *w, const struct columns *cs);
/* And then: the points once more, in the order of the names in column `who`, a category, and of their times (tracks.h), sorted in so many bytes of memory. It needs their seconds,
 * and the times of the first and the last point must be exact. Returns BUILD_OK, BUILD_SPAN_TOO_LONG, BUILD_NO_MEMORY or BUILD_TEMP_ERROR. */
enum build_status gpt2_writer_set_tracks(struct gpt2_writer *w, uint32_t who, uint64_t bytes);

/* Pushes one sorted Z-order code (must be nondecreasing). Buffers 4,096 codes per FOR-64 superblock. With times: those of one place in
 * their order. */
enum build_status gpt2_writer_push(struct gpt2_writer *w, uint64_t code);
enum build_status gpt2_writer_push_timed(struct gpt2_writer *w, uint64_t code, int64_t ts);
/* A point with values: all of its columns' numbers in one (struct column). Points with the same place must come in the order of their times, and with the
 * same time in the order of these numbers; for a file that doesn't know the seconds, times in one time step are the same. */
enum build_status gpt2_writer_push_values(struct gpt2_writer *w, uint64_t code, int64_t ts, uint64_t values);

/* Flushes final superblock, builds the sparse dense-tile pyramid bottom-up (z=24..0) via pread()
 * without a 512 KiB grid, writes directory + pyramid index (+ optional WM section), and backpatches
 * the finalized 512-byte header with CRC-32s. Caller frees `w` via gpt2_writer_free(). */
enum build_status gpt2_writer_finish(struct gpt2_writer *w, const struct build_header *stats);

void gpt2_writer_free(struct gpt2_writer *w);

/* Approximate heap bytes held by the writer's directory + metadata for total_points, so build.c
 * can keep merge windows within --mem. */
uint64_t gpt2_writer_meta_bytes(uint64_t total_points, uint64_t pyr_thresh);
uint64_t gpt2_writer_meta_bytes_timed(uint64_t total_points, uint64_t pyr_thresh, uint32_t wm_bits);

/* ---- Immutable Pure-pread() / Buffer Reader ---- */

/* Opens and validates a .gpt2 from an already-open regular-file descriptor (size = st.st_size).
 * On TILEFILE_OK, *out takes ownership of `fd` (never calls mmap) and fills *header_out. On error,
 * *out is NULL and the caller still owns (and must close) `fd`. */
enum tilefile_status gpt2_open_fd(int fd, uint64_t file_size, struct gpt2_file **out,
                                  struct build_header *header_out);

/* Opens and validates a .gpt2 from an immutable in-memory buffer `data[0..size)` (for tilefile_check).
 * `data` must stay alive until gpt2_close(). */
enum tilefile_status gpt2_open_buf(const unsigned char *data, size_t size, struct gpt2_file **out,
                                   struct build_header *header_out);

void gpt2_close(struct gpt2_file *g);

uint64_t gpt2_block_count(const struct gpt2_file *g);
uint64_t gpt2_block_first_key(const struct gpt2_file *g, uint64_t block); /* from memory; block < gpt2_block_count(g) */
uint64_t gpt2_pyr_count(const struct gpt2_file *g);
uint64_t gpt2_pyr_thresh(const struct gpt2_file *g);
uint64_t gpt2_dataset_id(const struct gpt2_file *g);
const struct wm_index *gpt2_wm(const struct gpt2_file *g);
void gpt2_set_cache(struct gpt2_file *g, struct blkcache *cache);
void gpt2_set_bypass_cache(struct gpt2_file *g, int bypass);
/* Rotates cache dataset_id to a fresh monotonic ID and disables cached verification bits without
 * permanently disabling the shared block cache (used on ctime-only changes). Returns the previous ID
 * so a worker thread can purge stale cache entries. */
uint64_t gpt2_rotate_cache_epoch(struct gpt2_file *g);
void gpt2_purge_cache(const struct gpt2_file *g);
/* Re-reads the 512-byte header and checks fstat size against open-time values. Returns 0 if identical, else -1. */
int gpt2_verify_open_header(const struct gpt2_file *g);
int gpt2_fd(const struct gpt2_file *g);
void gpt2_header_fingerprint(const struct gpt2_file *g, uint64_t *fp1, uint64_t *fp2);
int gpt2_epoch_slot_info(const struct gpt2_file *g, struct gpt2_epoch_slot *out);

/* ---- Per-Query Heap Cursor (thread-safe: one per query/thread, never shared) ---- */

struct gpt2_cursor *gpt2_cursor_new(const struct gpt2_file *g);
void gpt2_cursor_free(struct gpt2_cursor *c);
/* One cursor per thread, kept for reuse in the thread's context (threadctx.h, which frees it). Always resets
 * sticky errors and private slots on acquire. */
struct gpt2_cursor *gpt2_cursor_acquire(const struct gpt2_file *g);
void gpt2_cursor_release(struct gpt2_cursor *c);
void gpt2_cursor_set_budget(struct gpt2_cursor *c, struct wm_work_budget *budget);
const struct gpt2_error *gpt2_cursor_error(const struct gpt2_cursor *c);

/* Reads keys[i] (i < count) into *code_out, checking superblock CRC-32 and canonical encoding. */
int gpt2_read_code(struct gpt2_cursor *c, uint64_t i, uint64_t *code_out);

/* Those of up to 64 points that follow each other, by place or in the order of time; `from` is the first one's position there, a multiple of 64 that there is. Returns 0 or -1. */
int gpt2_read_codes(struct gpt2_cursor *c, int by_time, uint64_t from, uint64_t codes[64]);

/* First index in [lo, hi) with key >= value into *out_idx. If `comparisons` != NULL, adds the
 * number of superblock directory + key comparisons performed. Returns 0 or -1 on I/O/CRC error. */
int gpt2_lower_bound(struct gpt2_cursor *c, uint64_t lo, uint64_t hi, uint64_t value,
                     uint64_t *out_idx, uint64_t *comparisons);

/* Populates row-major pixel counts[65536] for tile z/x/y (zoom <= GEO_MAX_ZOOM, x,y < 2^z) and
 * writes total tile points to *points_out. Uses sparse pyramid on dense hit or bounded coalesced
 * pread() on sparse miss. Returns 0 or -1 on argument/I/O/CRC/missing-pyramid error. */
int gpt2_tile_counts(struct gpt2_cursor *c, unsigned zoom, uint32_t x, uint32_t y,
                     uint64_t counts[GPT2_TILE_PIXELS], uint64_t *points_out);

/* Time-filtered tile pixel counts using the embedded Wavelet Matrix and pyramid Morton prefix sums
 * (or unified Morton scan for sparse tiles < pyr_thresh), solved via direct 1x1 contiguous WM
 * partition or 4x4->1x1 adaptive pruning for ultra-sparse windows, with first-use pixel-boundary
 * verification against FOR-64 superblocks. Returns 0 or -1 with *err_out set. */
int gpt2_tile_counts_time(const struct gpt2_file *g, unsigned zoom, uint32_t x, uint32_t y,
                          const struct wm_time_filter *flt, uint64_t counts[GPT2_TILE_PIXELS],
                          uint64_t *points_out, enum gpt2_err_code *err_out);

/* The points of a tile are those from *from to before *to. */
int gpt2_tile_range(struct gpt2_cursor *c, unsigned zoom, uint32_t x, uint32_t y, uint64_t *from, uint64_t *to);

/* The pixels of a tile that have points, in the order of their keys: fn(ctx, a, b, pixel) is told that those of pixel y * 256 + x are the points from a to before b. Ends
 * when fn returns something else than 0, and returns that; 0, or -1 (see gpt2_cursor_error). */
int gpt2_tile_pixels(struct gpt2_cursor *c, unsigned zoom, uint32_t x, uint32_t y,
                     int (*fn)(void *ctx, uint64_t a, uint64_t b, uint32_t pixel), void *ctx);

/* Scans sorted keys in [first, end) superblock-by-superblock, verifying each block's CRC-32 once
 * and invoking `fn(keys, n, ctx)` per contiguous slice. Stops early and returns 1 if `fn` returns
 * non-zero, 0 when the full range completes, or -1 on I/O/CRC error. */
int gpt2_scan(struct gpt2_cursor *c, uint64_t first, uint64_t end,
              int (*fn)(const uint64_t *keys, size_t n, void *ctx), void *ctx);

/* Reads, CRC-verifies, and decodes all n <= FOR64_SUPER sorted keys of superblock `blk_idx` into
 * `keys_out` (sets *n_out = n). Returns 0 on success or -1 on error (see gpt2_cursor_error). */
int gpt2_read_block_keys(struct gpt2_cursor *c, uint64_t blk_idx, uint64_t keys_out[FOR64_SUPER], size_t *n_out);

/* ---- Checked pieces of the file, also for those who read others than the points (values.c) ---- */

struct blkcache_entry;
struct values;

/* A piece, and its place in the cache: enum blkcache_section, and which one of them it is. */
struct gpt2_piece {
    unsigned section;
    uint64_t id;
    uint64_t off;
    size_t size;
};

/* The bytes of a piece with 8 zeros behind them, from the cache or from the file. In the second case *fresh is 1, and the caller checks them and then calls gpt2_keep(),
 * so that others find them in the cache, or gpt2_wrong(). blkcache_release() gives the entry back. NULL: the cursor has the error. */
struct blkcache_entry *gpt2_fetch(struct gpt2_cursor *c, const struct gpt2_piece *p, int *fresh);
/* Returns the entry to go on with. */
struct blkcache_entry *gpt2_keep(struct gpt2_cursor *c, const struct gpt2_piece *p, struct blkcache_entry *e);
/* Gives a piece back that isn't right. damaged: by its CRC-32, so a file on a server is asked for it again. Returns -1. */
int gpt2_wrong(struct gpt2_cursor *c, const struct gpt2_piece *p, struct blkcache_entry *e, int damaged, const char *what);
/* 1: the piece lies on a server and isn't here. It is noted that it is wanted, and the caller goes on with something made up (remote.h). */
#ifdef GPSTILES_WASM
int gpt2_absent(const struct gpt2_cursor *c, const struct gpt2_piece *p);
#else
#define gpt2_absent(c, p) 0
#endif
const struct gpt2_file *gpt2_cursor_file(const struct gpt2_cursor *c);
/* The points' values (values.h), or NULL: the file has none. */
const struct values *gpt2_values(const struct gpt2_file *g);
/* The points once more, name by name of one category and for each name in the order of time (tracks.h), or NULL. They are read like values, but have columns of their own. *who (or
 * NULL): the category, one of gpt2_values()' columns. */
const struct values *gpt2_tracks(const struct gpt2_file *g, const struct column **who);
/* 1 if the cache has room for all of a section: then it is soon there. */
int gpt2_kept(const struct gpt2_file *g, const char *name);
/* Where in that order the points of the names 510 k to 510 k + 510 begin (0 is no name), and behind the last name how many points there are. Returns 0, or -1 and the cursor's
 * error. */
int gpt2_track_begins(struct gpt2_cursor *c, uint32_t k, uint64_t begin[511]);
/* How many points block b has, by place (order 0) or in the order of times (1). */
uint32_t gpt2_block_points(const struct gpt2_file *g, unsigned order, uint64_t b);
/* Notes an error, unless there is one already. Returns -1. */
int gpt2_cursor_fail(struct gpt2_cursor *c, enum gpt2_err_code code, int sys_errno, const char *what, uint64_t where);

/* ---- The points in the order of their times: a file can have them once more, for questions about short windows ---- */

/* Bytes of the file they take; 0 if it doesn't have them. */
uint64_t gpt2_time_order_bytes(const struct gpt2_file *g);
/* And those of any section that this program knows. */
uint64_t gpt2_section_bytes(const struct gpt2_file *g, const char *name);

/* Frees what the file keeps in memory for them, for somebody who won't ask short windows. gpt2_time_order_bytes still tells of them. */
void gpt2_drop_time_order(struct gpt2_file *g);

/* 0: from here on the file knows only its points' time steps, like one without their seconds. 1: their seconds, too, if it has them. Before anybody
 * asks it. */
void gpt2_use_seconds(struct gpt2_file *g, int use);

/* 1 and the name of a section that this program doesn't know, or 0: whoever makes a new file of this one would lose it. */
int gpt2_unknown_section(const struct gpt2_file *g, char name[5]);
int gpt2_section_known(const unsigned char name[4]);

/* A box of positions: its sides' bits lie as in a code, x in the even ones and y in the odd ones. */
struct gpt2_box {
    uint64_t x0, x1, y0, y1;
};

/* The cursor is going to look for the edges of this box by place, so it knows which blocks it will read (ahead.h). */
void gpt2_expect_box(struct gpt2_cursor *c, const struct gpt2_box *box);

/* 1 if the window's points in the box are counted faster in the order of times than by place. Reads nothing. */
int gpt2_time_order_faster(const struct gpt2_file *g, const struct wm_time_filter *in, const struct gpt2_box *box);

/* Counts them in the order of times. Returns 0 or -1 (see gpt2_cursor_error). */
int gpt2_time_order_count(struct gpt2_cursor *c, const struct wm_time_filter *in, const struct gpt2_box *box, uint64_t *count_out);

/* Where points lie: in a box, and in the box perhaps in a shape, or in a map tile. */
enum gpt2_square { GPT2_OUTSIDE, GPT2_CUT, GPT2_INSIDE };
struct gpt2_where {
    const struct gpt2_box *box; /* NULL: the tile */
    /* How a square, or the half of one, between two corners given as codes lies to the shape; for a single point (low == high) never GPT2_CUT. NULL: all of the box counts. */
    enum gpt2_square (*shape)(void *ctx, uint64_t low, uint64_t high);
    void *ctx;
    uint32_t ns; /* that a look at a single point takes */
    unsigned zoom;
    uint32_t x, y;
};

#define PLACE_NS_BLOCK 8000u /* by place: each block that the box's edge cuts, with the questions to the time index that come of it */

/* What it takes to find the points of a window there in the order of times, in nanoseconds, as far as the directory tells; UINT64_MAX: this file doesn't have them in
 * that order, or the window cuts a time step. *points: so many of any time lie there at most. *find: what it takes to find a box's points by place. Reads nothing. */
uint64_t gpt2_time_order_cost(const struct gpt2_file *g, const struct wm_time_filter *in, const struct gpt2_where *where, uint64_t *points, uint64_t *find);

/* 16 points of the window that are spread evenly over all of them: where the groups of up to 64 in which they lie are in the order of times. *steps: about so many steps hold nearly all of
 * the window's points. Returns how many points the window's steps have; 0: none, and no groups; UINT64_MAX: this file doesn't have them in that order. Reads nothing. */
#define GPT2_CHOSEN 16u
uint64_t gpt2_chosen_points(const struct gpt2_file *g, const struct wm_time_filter *in, struct wm_interval group[GPT2_CHOSEN], uint64_t *steps);

/* Finds them. fn(ctx, run, n, ns) gets up to GPT2_RUNS of them at a time, as in values.h (order 1): a run's prefix is its bucket, or in a tile the pixel. It may change
 * them; `ns` is what it took to find them, about, and n can be 0. Returns 0 or -1 (see gpt2_cursor_error, but not if it was fn that returned something else than 0). */
#define GPT2_RUNS 8192u
int gpt2_time_order_runs(struct gpt2_cursor *c, const struct wm_time_filter *in, const struct gpt2_where *where, struct wm_run room[GPT2_RUNS],
                         int (*fn)(void *ctx, struct wm_run *run, size_t n, uint64_t ns), void *ctx);

/* For tests: 1 answers every question with a time by place, 2 in the order of times, 0 (usual) the faster way. */
void gpt2_set_way_for_test(int way);
int gpt2_way_for_test(void);

/* Encodes an unsigned 64-bit integer as canonical LEB128 (1..10 bytes). Shared by pyramid blobs
 * and GPSCNT1 .counts tiles (step 33). */
size_t gpt2_encode_leb128(uint64_t v, unsigned char out[10]);
/* Reads one at *pp, which moves behind it, and refuses any other way of writing the same number. 0 or -1. */
int gpt2_decode_leb128(const unsigned char **pp, const unsigned char *end, uint64_t *out);

/* Two numbers that tell versions of something apart whose every change shows in these bytes, a multiple of 8 (docs/FORMAT.md 4.7). */
void gpt2_fingerprint(const unsigned char *data, size_t size, uint64_t *fp1, uint64_t *fp2);

#endif
