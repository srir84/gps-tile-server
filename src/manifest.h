/* manifest.h: opt-in immutable disjoint time-epoch manifest (.gpsm, "GPSMAN1\0", step 38).
 * Sits above tilefile/gpt2/wm/area so historical standalone area.o and render.o builds stay untouched.
 * Provides fail-closed wire parsing, pinned-dir O_NOFOLLOW segment open/verify, atomic commit/add/drop/gc,
 * streaming K-way compaction merge, and unified manifest query/export/shared-budget polygon execution. */
#ifndef MANIFEST_H
#define MANIFEST_H

#include <stddef.h>
#include <stdint.h>

#include "area.h"
#include "build.h"
#include "gpt2.h"
#include "mapstats.h"
#include "tilefile.h"
#include "verify.h"

#define MANIFEST_MAGIC "GPSMAN1" /* 8 bytes with '\0' */
#define MANIFEST_VERSION 1u
#define MANIFEST_HEADER_SIZE 512u
#define MANIFEST_ENTRY_SIZE 128u
#define MANIFEST_MAX_SEGMENTS 64u
#define MANIFEST_MAX_FILES (MANIFEST_MAX_SEGMENTS + 1u) /* the segments and a rollup */
#define MANIFEST_NAME_MAX 64u
#define MANIFEST_MAX_FILE_SIZE (MANIFEST_HEADER_SIZE + MANIFEST_MAX_FILES * MANIFEST_ENTRY_SIZE + MAPSTATS_NOTES_SIZE)
#define MANIFEST_FLAG_ROLLUP 1u /* one more entry after the segments': the rollup, a .gpt2 without time that holds the
                                 * points of two or more whole segments. One file answers for all of them (step 41). */
#define MANIFEST_FLAG_NOTES 2u  /* after the entries: notes (mapstats.h), so that a commit reads only what changes (step 41) */

struct blkcache;

struct manifest_wire_entry {
    int64_t slot_index;
    int64_t t_epoch;
    int64_t t_data_min_q;
    int64_t t_data_max_q;
    uint64_t count;
    uint64_t file_size;
    uint64_t fp1;
    uint64_t fp2;
    char filename[MANIFEST_NAME_MAX];
};

struct manifest_wire {
    uint64_t generation;
    uint32_t seg_count;
    uint32_t file_count;    /* seg_count, or one more with a rollup, which is the last entry */
    uint64_t rollup_covers; /* bit i: the rollup holds the points of entries[i] */
    uint32_t grid_step;
    int64_t grid_anchor;
    int64_t t_min_q;
    int64_t t_max_q;
    uint64_t total_bytes;
    struct build_header header;
    int has_notes; /* they are the last MAPSTATS_NOTES_SIZE bytes of the file */
    struct manifest_wire_entry entries[MANIFEST_MAX_FILES];
};

struct manifest_seg {
    int64_t slot_index;
    int64_t t_epoch;
    int64_t t_data_min_q;
    int64_t t_data_max_q;
    uint64_t count;
    uint64_t file_size;
    uint64_t fp1;
    uint64_t fp2;
    char filename[MANIFEST_NAME_MAX];
    struct tilefile tf;
    int64_t t_first, t_last; /* tilefile_time_limits(); not of a rollup */
};

struct manifest {
    uint64_t generation;
    uint32_t seg_count;
    uint32_t file_count;    /* seg_count, or one more with a rollup, which is segs[seg_count] */
    uint64_t rollup_covers; /* bit i: the rollup holds the points of segs[i] */
    uint32_t grid_step;
    int64_t grid_anchor;
    int64_t t_min_q;
    int64_t t_max_q;
    uint64_t total_bytes;
    struct build_header header;
    uint64_t fp1;
    uint64_t fp2;
    int manifest_fd; /* >= 0 when file-backed, -1 when handle/buffer-backed */
    struct tilefile_stat_snap manifest_stat;
    unsigned char open_hdr[MANIFEST_HEADER_SIZE];
    int has_notes; /* no: written by step 38 */
    struct mapstats_notes notes;
    struct manifest_seg *segs; /* [file_count]; a rollup has no slot and no times */
};

/* ---- Pure Wire Parsing & Validation (fuzzed directly by fuzz_manifest) ---- */

int manifest_valid_filename(const char *name);
#define MANIFEST_NEWER (-2) /* it, or a segment of it, is of a kind that this program doesn't know: not damaged */
#define MANIFEST_RETRY (-1) /* instead of an errno: see manifest_open_at_stat() */
/* 0, -1 or MANIFEST_NEWER. */
int manifest_parse_buf(const unsigned char *buf, size_t len, struct manifest_wire *out, char *err, size_t err_cap);
/* The notes of a manifest file that manifest_parse_buf took, in *room; NULL if it has none. */
const struct mapstats_notes *manifest_load_notes(const struct manifest_wire *w, const unsigned char *buf, size_t len,
                                                 struct mapstats_notes *room);
/* Writes the notes too, unless they are NULL (w->has_notes doesn't matter). */
void manifest_encode_wire(const struct manifest_wire *w, const struct mapstats_notes *notes, unsigned char *out_buf,
                          size_t *out_len);

/* ---- Open / Close / Health / Cache Management ---- */

/* In place of a cache, to change, merge or check a manifest, not to ask for its points: what its files keep in memory for questions about
 * short times (docs/FORMAT.md 4.8), up to 150 MB for 64 of them, is freed as soon as it is checked. */
#define MANIFEST_UNASKED ((struct blkcache *)-1)

/* Opens a manifest and all its files from pre-read manifest bytes + open .gpt2 fds, the rollup's last (used by WASM and
 * tests). Takes unconditional ownership of fds[0..file_count-1]: keeps them open on success, closes all on error. */
int manifest_open_handles(const unsigned char *man_buf, size_t man_len, const int *fds, const uint64_t *sizes,
                          uint32_t file_count, struct blkcache *cache, struct manifest **out, char *err, size_t err_cap);

#ifndef GPSTILES_WASM
/* Opens a manifest inside pinned directory `dir_fd` via openat(..., O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC) + S_ISREG. */
int manifest_open_at(int dir_fd, const char *base_name, struct blkcache *cache, struct manifest **out, char *err,
                     size_t err_cap);
/* Same as manifest_open_at(), also capturing fstat(mfd) into *seen_stat_out (if opened) and why it failed into
 * *err_errno_out: the errno of what couldn't be opened, read or allocated; MANIFEST_RETRY if everything could be read, but a
 * file doesn't fit the manifest (perhaps one of them is just being replaced); 0 if the manifest itself is wrong. */
int manifest_open_at_stat(int dir_fd, const char *base_name, struct blkcache *cache, struct manifest **out,
                          struct tilefile_stat_snap *seen_stat_out, int *err_errno_out, char *err, size_t err_cap);
/* 0; or -1 or MANIFEST_NEWER, and then errno is 0 if everything could be read. */
int manifest_open(const char *path, struct blkcache *cache, struct manifest **out, char *err, size_t err_cap);
/* The same open files once more, without a cache, and with what they say and how long they are now: to verify a manifest that
 * is in use. Returns and errno as for manifest_open(). */
int manifest_reopen(const struct manifest *m, struct manifest **out, char *err, size_t err_cap);
/* Checks fstat() on the open manifest fd AND the fds of all its files against recorded snapshots.
 * Updates *man_stat and seg_stats[i] on TILEFILE_STAT_CTIME_ONLY; returns MUTATED if any fd mutated. */
enum tilefile_stat_cmp manifest_check_stat_all(const struct manifest *m, struct tilefile_stat_snap *man_stat,
                                               struct tilefile_stat_snap *seg_stats);
int manifest_verify_open_headers(const struct manifest *m);
/* For every command that writes a file, before it starts and again before it puts the file in place. Returns 0 if `name`
 * in dir_fd may be written; 1 if it is a manifest, has a name like those of a manifest's own files, or is a file that a
 * manifest beside it needs; or -1 if that can't be told. The reason is in err. */
int manifest_refuses_output(int dir_fd, const char *name, char *err, size_t err_cap);
#endif

void manifest_close(struct manifest *m);
void manifest_set_cache(struct manifest *m, struct blkcache *cache);
void manifest_set_bypass_cache(const struct manifest *m, int bypass);
/* The ids its files have in the block cache. Returns how many. */
uint32_t manifest_cache_ids(const struct manifest *m, uint64_t ids[MANIFEST_MAX_FILES]);
void manifest_rotate_cache_epoch(const struct manifest *m, uint64_t prev_ids_out[MANIFEST_MAX_FILES],
                                 uint32_t *n_out);
void manifest_purge_cache_ids(const struct manifest *m, const uint64_t *ids, uint32_t n);
/* The rollup, or NULL; and how many segments it covers. */
const struct manifest_seg *manifest_rollup(const struct manifest *m, uint32_t *segments_out);
/* The files that together hold the points of a time window (or of all time), each point once. The rollup stands in for the
 * segments it covers if the window holds all their points; it is the only file to ask without the window. With by_time,
 * for whoever wants to know each point's time: only segments, in the order of their times. Returns how many. */
uint32_t manifest_files_to_ask(const struct manifest *m, int by_time, int has_time, int64_t t0, int64_t t1,
                               uint32_t files[MANIFEST_MAX_FILES]);
/* The first and the last of its points' times, as tilefile_time_limits() of a file. A manifest knows the seconds if all its segments do. */
void manifest_time_limits(const struct manifest *m, int64_t *first, int64_t *last);

/* What the interfaces say of the times of a file, or of a manifest (if m isn't NULL). */
struct shown_times {
    int64_t min, max;      /* the first and the last time, as the points have them: seconds, or starts of time steps */
    int64_t grid;          /* where the first one's step begins */
    uint32_t step, bits;
    int seconds;           /* 1: they are known to the second */
    uint64_t seconds_bytes; /* so much of the files is for that */
};
/* -1: the points have no times. */
int manifest_shown_times(const struct manifest *m, const struct tilefile *tf, struct shown_times *out);
int manifest_time_info(const struct manifest *m, int64_t *time_min, int64_t *time_max, uint32_t *time_step,
                       uint32_t *time_bits);

/* ---- Query Engine (Tiles, Counts, Histograms, Hotspots, Global-Order Exports, Shared-Budget Polygons) ---- */

int manifest_tile_counts(const struct manifest *m, unsigned zoom, uint32_t x, uint32_t y, uint64_t counts[256 * 256],
                         uint64_t *points_out);
int manifest_tile_counts_time(const struct manifest *m, unsigned zoom, uint32_t x, uint32_t y, int64_t t0, int64_t t1,
                              uint64_t counts[256 * 256], uint64_t *points_out);
int manifest_count_tile_time(const struct manifest *m, unsigned zoom, uint32_t x, uint32_t y, int has_time, int64_t t0,
                             int64_t t1, uint64_t *count_out);
int manifest_area_count(const struct manifest *m, const struct area_box *box, int has_time, int64_t t0, int64_t t1,
                        uint64_t *count_out);
int manifest_area_histogram(const struct manifest *m, const struct area_box *box, uint32_t req_bins,
                            struct area_histogram *out);
#ifdef GPSTILES_WASM
int manifest_histogram_bins(const struct manifest *m, uint32_t req_bins, struct area_histogram *out); /* its bins without counts */
#endif
int manifest_area_hotspots(const struct manifest *m, const struct area_box *box, int has_time, int64_t t0, int64_t t1,
                           int has_diff, int64_t t0b, int64_t t1b, uint32_t max_k, struct area_hotspots_result *out);
/* Rows in the order of their places, and of their times at one place. Without include_time a row's ts_sec means nothing. */
enum area_points_status manifest_area_points_export(const struct manifest *m, const struct area_box *box, int has_time,
                                                    int64_t t0, int64_t t1, int include_time, uint64_t limit,
                                                    int (*emit)(uint32_t x, uint32_t y, int64_t ts_sec, void *ctx),
                                                    void *ctx, uint64_t *emitted_out);
enum area_status manifest_poly_query_limits(const struct manifest *m, const struct area_polygon *poly,
                                            const struct area_poly_request *req, const struct area_poly_limits *limits,
                                            struct area_poly_result *out, const char **why_out);

/* ---- CLI Operations: Verify, Add, Drop, GC, Compaction & Merge ---- */

#ifndef GPSTILES_WASM
struct manifest_verify_result {
    enum verify_status status;
    uint64_t generation;
    uint32_t seg_count;
    uint64_t total_points;
    uint64_t total_bytes;
    uint32_t rollup_segments; /* how many segments the rollup covers; 0 without one */
    uint64_t fp1;
    uint64_t fp2;
    int sys_errno; /* with VERIFY_IO_ERROR, or 0 if it isn't known */
    char section[32];
    char message[192];
};

enum verify_status manifest_verify_path(const char *path, struct manifest_verify_result *out);
/* The same for one that is open. Reads its points through its cache, if it has one. If a file is renamed or removed meanwhile,
 * or somebody writes into it and sets its time back, its ctime shows it: then all is read again, up to so many times in all. */
#define MANIFEST_VERIFY_TRIES 3
enum verify_status manifest_verify(const struct manifest *m, struct manifest_verify_result *out);

struct manifest_commit_info {
    uint64_t generation;
    uint32_t seg_count;
    uint64_t total_points;
    uint64_t total_bytes;
    int read_all; /* 1: every point of every segment was read for the map's statistics; 0: only those that came or went */
    uint32_t rollup_segments; /* how many segments the rollup covers; 0 without one */
    int rollup_removed;       /* the commit left out the rollup, because it held points that aren't in the data any more */
};

/* Opens the folder that a file is in, and finds the file's name in its path. -1 with errno and the reason in err. */
int manifest_open_folder(const char *path, int *dir_fd, const char **name, char *err, size_t err_cap);
struct zones_file;
/* A manifest's segments, up to MANIFEST_MAX_SEGMENTS, as zones.h wants them; how many. */
size_t manifest_zones_files(const struct manifest *m, struct zones_file *files);

/* 1 if only a manifest's commands give files such a name. */
int manifest_is_segment(const char *name);

/* Locks a folder for commands that write into it: waits for another one to end. Closing the descriptor frees it. -1 with the reason in err. */
int manifest_lock_folder(int dir_fd, char *err, size_t err_cap);

int manifest_cmd_add(const char *manifest_path, const char *const *seg_paths, size_t seg_n,
                     struct manifest_commit_info *info_out, char *err, size_t err_cap);

enum manifest_drop_kind {
    MANIFEST_DROP_BEFORE = 1,
    MANIFEST_DROP_SLOT = 2,
    MANIFEST_DROP_FILE = 3
};

int manifest_cmd_drop(const char *manifest_path, enum manifest_drop_kind kind, int64_t num_arg, const char *file_arg,
                      struct manifest_commit_info *info_out, uint32_t *dropped_out, char *err, size_t err_cap);
int manifest_cmd_gc(const char *manifest_path, int dry_run, uint32_t *removed_out, uint32_t *kept_out, char *err,
                    size_t err_cap);

struct manifest_merge_opts {
    uint64_t mem_bytes;
    int mem_given; /* somebody has set this limit: the tables of zones keep to it, too. 0: they take what they need */
    const char *tmp_dir;
    int has_grid;
    int64_t grid_anchor;
    uint32_t grid_step;
    int by_time; /* the result has its points in the order of their times, too; 0: only if all inputs do */
};

int manifest_cmd_merge_compact(const char *in_manifest, const char *out_manifest,
                               const struct manifest_merge_opts *opts, struct manifest_commit_info *info_out,
                               uint32_t *before_segs_out, char *err, size_t err_cap);
/* Writes a rollup of all segments into the manifest's folder and commits it. With one that covers them all, does nothing. */
int manifest_cmd_rollup(const char *manifest_path, const struct manifest_merge_opts *opts,
                        struct manifest_commit_info *info_out, char *err, size_t err_cap);
int manifest_cmd_merge_to_gpt2(const char *const *inputs, size_t input_n, const char *out_gpt2,
                               const struct manifest_merge_opts *opts, uint64_t *points_out, uint64_t *bytes_out,
                               char *err, size_t err_cap);
#endif

#endif /* MANIFEST_H */
