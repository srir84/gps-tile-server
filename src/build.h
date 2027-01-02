/* build.h: .pts → sorted .gpt with an external merge sort, and the .gpt header (DESIGN §5.3, §9.3).
 * Codes are read in chunks, each chunk is sorted and written as a run to one temp file, and the
 * runs are merged into the output. Header stats are counted during the merge. */
#ifndef BUILD_H
#define BUILD_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "columns.h"
#include "geo.h"

#define BUILD_MAGIC "GPSTILE"  /* 8 bytes with its '\0' */
#define BUILD_VERSION 1
#define BUILD_HEADER_SIZE 256
#define BUILD_MAX_RUNS 256     /* more → the caller should raise --mem */
#define BUILD_MERGE_MOST 65536 /* the merge reads each run through a window of at most so many bytes, */
#define BUILD_MERGE_MIN 4096   /* shrunk to chunk / runs (at least so many) to stay within --mem */

enum build_format {
    BUILD_FORMAT_V1 = 1, /* flat .gpt (256-byte header + sorted uint64 array) */
    BUILD_FORMAT_V2 = 2  /* compressed out-of-RAM .gpt2 (512-byte header + FOR-64 + sparse pyramid) */
};

/* Stats are 0 when count is 0. A pixel at zoom z is 1/256 of a tile's side: the top 2(z+8) bits
 * of a code. The view box is the middle 90% of points on each axis (5% cut from each end), widened
 * to 65,536-unit histogram buckets. */
struct build_header {
    uint64_t count;
    uint32_t min_x, min_y, max_x, max_y;            /* exact bounds of all points */
    uint64_t max_pixel_count[GEO_MAX_ZOOM + 1];     /* densest pixel at each zoom */
    uint32_t view_min_x, view_min_y, view_max_x, view_max_y;
};

enum build_status {
    BUILD_OK,
    BUILD_NO_MEMORY,
    BUILD_READ_ERROR,          /* reading an input failed */
    BUILD_BAD_INPUT,           /* an input's size is not a multiple of 8 bytes */
    BUILD_GPT_INPUT,           /* an input starts with a .gpt header (build_is_gpt): a .gpt given as a .pts */
    BUILD_TOO_MANY_RUNS,       /* more than BUILD_MAX_RUNS chunks */
    BUILD_TEMP_ERROR,          /* writing or reading the run file failed */
    BUILD_WRITE_ERROR,         /* writing the output failed */
    BUILD_MIXED_INPUT,         /* timed and untimed .pts inputs mixed in one build */
    BUILD_BAD_TIME,            /* corrupt timed .pts header, wrong count, or out-of-range timestamp */
    BUILD_TIME_NEEDS_V2,       /* timed input given with --format v1 */
    BUILD_TIME_STEP_TOO_SMALL, /* explicit --time-step cannot fit [t_min, t_max] in 16 bits */
    BUILD_BAD_GRID_SLOT,       /* --grid A:S input empty, spans multiple slots, or mismatches --slot K */
    BUILD_STEP_TOO_LONG,       /* the points' seconds don't fit into 16 bits: the time step has more than WM_SECONDS_MOST_STEP */
    BUILD_BAD_VALUE,           /* a point's number stands for no value of its column */
    BUILD_TOO_MANY_NAMES,      /* the names of all categories take more than COLUMNS_LARGEST */
    BUILD_SUMS_TOO_LARGE,      /* so many points' values could add up to more than 64 bits hold */
    BUILD_SPAN_TOO_LONG,       /* tracks: more than TRACKS_LONGEST seconds from the first point to the last */
    BUILD_VALUES_NEED_FILE     /* points with values given to build_add(): what they mean stands at the end of a file (build_add_values) */
};

struct build_finish_opts {
    enum build_format format;
    uint64_t pyr_thresh;           /* 0 selects GPT2_DEFAULT_PYR_THRESH */
    uint32_t time_step;            /* 0 auto-selects a clean step; > 0 fixes seconds per bucket */
    uint32_t *min_time_step_out;   /* if non-NULL, receives minimum valid step on BUILD_TIME_STEP_TOO_SMALL */
    FILE *(*open_tmp)(void *ctx);  /* temp file factory for WM spool & streaming partition */
    void *tmp_ctx;
    int has_grid;                  /* 1 when building an epoch-slot segment on grid (grid_anchor, time_step) */
    int64_t grid_anchor;           /* global grid anchor A (Unix seconds in [IMPORT_TIME_MIN, IMPORT_TIME_MAX]) */
    int has_slot;                  /* 1 when --slot K pins the expected epoch slot index */
    int64_t want_slot;             /* expected slot index K when has_slot == 1 */
    int by_time;                   /* 1: the points once more, in the order of their times (gpt2_writer_set_time_order) */
    int seconds;                   /* 1: their seconds, too (gpt2_writer_set_seconds) */
    uint32_t tracks;               /* 1 + the place of a category: the points once more, name by name (gpt2_writer_set_tracks); 0: not */
};

struct build;

/* Starts a build that sorts `chunk_codes` codes (≥ 1) at a time and keeps its runs in `runs`, an
 * empty file open for reading and writing (the caller closes it). Returns NULL if out of memory. */
struct build *build_start(size_t chunk_codes, FILE *runs);

/* Adds every code (or timed {code, ts} pair) of one .pts stream.
 * `mode`: 0 = auto-detect (for pipes), 1 = force untimed legacy 8*N (regular file size % 8 == 0),
 * 2 = force timed 36 + 16*N (regular file size % 8 == 4). build_add() uses mode 0. */
enum build_status build_add_mode(struct build *b, FILE *in, int mode);
enum build_status build_add(struct build *b, FILE *in);

/* For points with values, before the first input: the columns of the file to make, which must stay (columns_join), the times of the earliest and the
 * latest point of all inputs, as their heads tell them, and the options that build_finish_opts() will get. */
enum build_status build_set_values(struct build *b, const struct columns *cs, int64_t first, int64_t last, const struct build_finish_opts *opts);
/* Adds the points of a .pts with values, a file of `size` bytes (pts.h). its: its columns; map: from them to those of the file to make. */
enum build_status build_add_values(struct build *b, FILE *in, uint64_t size, const struct columns *its, const struct columns_map *map);

/* 1 if any timed .pts input (empty or non-empty) has been added to `b`, 0 otherwise. */
int build_is_timed(const struct build *b);

/* Merges the runs into `out` (a new, seekable read-write file) with full v1/v2/time options. */
enum build_status build_finish_opts(struct build *b, FILE *out, const struct build_finish_opts *opts,
                                    struct build_header *header, size_t *runs_used);

/* Merges the runs into `out` (a new, seekable read-write file): v1 256-byte header + sorted codes,
 * or v2 .gpt2 (512-byte header + FOR-64 superblocks + sparse pyramid + directory). For v2,
 * `pyr_thresh` = 0 selects the default threshold (131,072). Fills *header and *runs_used. */
enum build_status build_finish_format(struct build *b, FILE *out, enum build_format format, uint64_t pyr_thresh,
                                      struct build_header *header, size_t *runs_used);

/* Convenience wrapper for v1 .gpt (BUILD_FORMAT_V1). */
enum build_status build_finish(struct build *b, FILE *out, struct build_header *header, size_t *runs_used);

void build_free(struct build *b);

/* 1 if 16 bytes start a v1 .gpt or v2 .gpt2, finished or not (version 0 while a build is still
 * writing it, so a killed build's leftover is recognized too). */
int build_is_gpt(const unsigned char head[16]);

/* The 256-byte little-endian header (DESIGN §9.3): magic 0, version 8, header size 12, count 16,
 * bounds 24 (min x, min y, max x, max y), densest pixel per zoom 40, view box 240 (same order). */
void build_encode_header(const struct build_header *header, unsigned char out[BUILD_HEADER_SIZE]);

#endif
