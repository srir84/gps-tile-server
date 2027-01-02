/* ztable.h: how many points are in each zone at each time (step 48; docs/FORMAT.md 8 and 9). A .gpzone holds areas, the zones. A .gpzt lies beside
 * a .gpt2 and has the numbers of its points: running totals before every 64 steps of time, and between them the numbers of each step.
 * So a window of time is answered from what is stored at its two ends, however many points it has. zones.h makes these tables. */
#ifndef ZTABLE_H
#define ZTABLE_H

#include <stddef.h>
#include <stdint.h>

#include "tilefile.h"

#define ZONES_HEADER 64u
#define ZONES_MOST 4096u
#define ZONES_MOST_BYTES (16u << 20)
#define ZONES_MOST_ID 64u
#define ZONES_MOST_NAME 200u

#define ZTABLE_HEADER 512u
#define ZTABLE_STEPS 64u /* in a block */
#define ZTABLE_EXTRA 3u  /* columns before the zones' ones: all points, those in any zone, those in several */
#define ZTABLE_MOST_NUMBERS 262144u /* in one answer */

/* What a .gpzone says about itself. */
struct zones_head {
    uint32_t zones, polygons, rings, corners, names_bytes, shapes_bytes, names_crc, shapes_crc;
    uint64_t fp1, fp2; /* differ between any two versions of the zones */
};

struct zone_label { /* where they lie among the names, without a 0 at the end */
    const char *id, *name;
    uint32_t id_size, name_size;
};

/* Reads the 64 bytes at the start of a .gpzone that has `size` of them. 0, or -1 if it isn't one that this program knows. */
int zones_read_head(const unsigned char *data, uint64_t size, struct zones_head *out);
/* Finds the zones' ids and names in the names_bytes behind the header: out[0..zones). 0 or -1. */
int zones_read_names(const unsigned char *names, const struct zones_head *h, struct zone_label *out);

struct ztable {
    int fd; /* its own */
    uint64_t size;
    uint64_t fp1, fp2, count, data_bytes; /* of the .gpt2 that it was made from */
    int64_t epoch;                        /* when step 0 begins */
    uint32_t step;                        /* seconds; 0: the points have no times */
    uint32_t first, last;                 /* the steps with the first and the last point */
    uint32_t zones_bytes, kind;           /* the .gpzone in it; what its numbers are: 0, points */
    uint64_t block_bytes;                 /* of all blocks */
    uint32_t crc[3];                      /* of its sections */
    uint32_t row_start;                   /* ztable_row_start() */
    struct zones_head zones;
    struct zone_label *names; /* NULL: they weren't asked for */
    unsigned char *text; /* where these lie */
};

/* A file with points that may have tables: a .gpt2 alone, or one of a manifest's segments. */
struct zones_file {
    const char *name; /* in the dataset's folder */
    uint64_t fp1, fp2;
    const struct tilefile *tf;
};

/* Sets what the header of the file's table says about the file: fp1 to data_bytes, epoch to last. *base: the step of the file's own bucket 0. -1: its
 * times make no sense. */
int ztable_describe(struct ztable *t, const struct zones_file *file, uint64_t *base);
/* Writes the header that goes with these numbers: all but fd, zones, names and text. Every byte of it follows from them, so it is also how a header
 * is checked: by writing it again. */
void ztable_write_header(const struct ztable *t, unsigned char out[ZTABLE_HEADER]);
/* What the CRC-32 of each row goes on from: that of the data's fingerprint and of the zones' header. So whoever fetches a table in parts can't take
 * the row of another one. */
uint32_t ztable_row_start(uint64_t fp1, uint64_t fp2, const unsigned char zones[ZONES_HEADER]);

static inline uint32_t ztable_columns(const struct ztable *t)
{
    return ZTABLE_EXTRA + t->zones.zones;
}
static inline uint32_t ztable_blocks(const struct ztable *t)
{
    return t->step == 0u ? 0u : t->last / ZTABLE_STEPS - t->first / ZTABLE_STEPS + 1u;
}
static inline uint32_t ztable_row_bytes(uint32_t columns)
{
    return 24u + 8u * columns;
}

/* Reads the bytes from `at` on. 0; or -1, with errno 0 if the file ends before that, and ECANCELED if this thread's answer has been told to end (threadctx_ask_later()). */
int ztable_read(int fd, void *buf, size_t size, uint64_t at);

enum ztable_status { ZTABLE_OK, ZTABLE_NOT_ONE, ZTABLE_IO_ERROR, ZTABLE_NO_MEMORY };

/* Opens the table in `fd`, which belongs to it from then on. After anything but ZTABLE_OK the caller still has it. size 0: nobody knows it but the
 * table itself. names: with the zones' names, which the first table of an answer needs; up to 848 KB. */
enum ztable_status ztable_open(int fd, uint64_t size, int names, struct ztable **out);
void ztable_close(struct ztable *t);
/* NULL if the table was made from this file, and for the same zones as `first`. Else what is wrong with it. */
const char *ztable_unfit(const struct ztable *t, const struct zones_file *file, const struct ztable *first);

/* A text that grows. Whoever has it frees `data`. */
struct text {
    char *data;
    size_t length, capacity;
    int failed;
};
void text_put(struct text *t, const void *data, size_t size);
void text_cat(struct text *t, const char *s);
void text_number(struct text *t, uint64_t v);
void text_add(struct text *t, const char *format, ...) __attribute__((format(printf, 2, 3)));
/* What people write, s[0..n): digits for a number of at most `most`; or, perhaps with a - before them, for one of 64 bits. Return 0, or -1: it is something else. */
int text_to_number(const char *s, size_t n, uint64_t most, uint64_t *out);
int text_to_whole(const char *s, size_t n, int64_t *out);
/* In quotes, with `escape` before each quote and, if it is a backslash (JSON), before each of these. */
void text_quoted(struct text *t, const char *s, size_t size, char escape);
/* 1 if these bytes are UTF-8 without control characters. */
int text_is_plain(const char *s, size_t size);
/* Writes Unix seconds as 2008-02-02T15:36:08Z, like snprintf(). */
int text_utc(int64_t seconds, char *out, size_t cap);

struct zonal_ask {
    int has_time;
    int64_t t0, t1;    /* the first and the last second */
    uint64_t every;    /* a number for each so many seconds, counted from t0; 0: one for all */
    const char *zone;  /* only the zone with this id, or NULL */
    int csv;           /* instead of JSON */
    int seconds;       /* 1: the data knows its points' seconds, from `first` to `last`. A table counts whole steps, so the window may cut one only
                        * where there are no points: before the first or after the last. 0: a point has the time at which its step begins. */
    int64_t first, last;
};

enum zonal_status {
    ZONAL_OK,
    ZONAL_NO_ZONE,   /* none with this id */
    ZONAL_NO_TIME,   /* the points have no times */
    ZONAL_BAD_EVERY, /* not a whole number of the data's steps */
    ZONAL_CUTS_STEP, /* the window, or a part of it */
    ZONAL_TOO_MANY,  /* numbers in one answer */
    ZONAL_CORRUPT,
    ZONAL_IO_ERROR,
    ZONAL_NO_MEMORY
};

/* Why there is no answer, and which HTTP status says so. */
const char *zonal_reason(enum zonal_status status, int *http);

/* Adds the answer to `out`. The tables are those of a dataset's files in the order of time, all of the same zones. */
enum zonal_status zonal_answer(const struct ztable *const *tables, size_t n, const char *dataset, const char *set, const struct zonal_ask *ask,
                               struct text *out);
/* Adds the .gpzone in the table to `out`. */
enum zonal_status ztable_zones(const struct ztable *t, struct text *out);

#endif
