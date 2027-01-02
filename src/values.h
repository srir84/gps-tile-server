/* values.h: the values of points in an open .gpt2 (docs/FORMAT.md, 4.10): how a block of numbers is packed, and what questions ask of them.
 * A column's numbers lie in blocks beside the points' own ones, once by place and, in a file with the points by time, once in that order. The points' tracks (tracks.h) are a second
 * set of such blocks, with columns of their own. */
#ifndef VALUES_H
#define VALUES_H

#include <stddef.h>
#include <stdint.h>

#include "columns.h"
#include "wm.h"

struct gpt2_cursor;

#define VALUES_BLOCK 4096u        /* points at most: FOR64_SUPER */
#define VALUES_FRAME 64u          /* points of a frame, whose numbers are packed together */
#define VALUES_BLOCK_BYTES 16704u /* at most: a byte and four more for each frame, and 32 bits for each point */
#define VALUES_PAGE 4096u         /* a page of the list of blocks: the first one's place in the file, their entries, 4 zeros, a CRC-32 */
#define VALUES_PAGE_BLOCKS 170u
#define VALUES_ENTRY 24u

/* What a page says about a block. */
struct values_entry {
    uint32_t size;        /* bytes; 0: all points have the same number */
    uint32_t none;        /* points without a value */
    uint32_t crc;
    uint32_t least, most; /* of the other points' numbers, or 0 */
    uint64_t sum;         /* of their numbers; for a category which ones there are: bit (number - 1) % 64 */
};

/* 1 if so many numbers, of which one is the least and one the largest, can add up to this sum. */
static inline int values_add_up(uint64_t numbers, uint32_t least, uint32_t most, uint64_t sum)
{
    return least != 0u && least <= most && sum >= (numbers - 1u) * least + most && sum <= (numbers - 1u) * most + least;
}

/* Packs n numbers (1..VALUES_BLOCK) into out[VALUES_BLOCK_BYTES]. */
void values_pack(const uint32_t *v, size_t n, int category, unsigned char *out, struct values_entry *e);

/* 1 if so many bytes with 8 more behind them can be a block of n numbers: its frames' widths add up to its size, and none is wider or begins higher than the entry allows. So reading
 * it doesn't go wrong, but its numbers can be others than the entry says, and up to twice as far above its least one as the largest is. */
int values_block_ok(const unsigned char *bytes, const struct values_entry *e, size_t n);

/* All n numbers of such a block. */
void values_unpack(const unsigned char *bytes, const struct values_entry *e, size_t n, uint32_t *out);

/* The section of an open file. */
struct values {
    struct columns columns;
    uint32_t crc;         /* the section's; all others go on with it */
    uint64_t own;         /* so many pages about something else lie before the first page, */
    uint64_t pages;       /* which begins here, */
    uint64_t data, end;   /* and where the blocks begin and end */
    uint64_t blocks[2];   /* of the points by place (or of the tracks), and by time */
};
/* So many pages the blocks of one order have: a page is about one column. */
static inline uint64_t values_pages(uint64_t blocks, uint32_t columns)
{
    return (blocks / VALUES_PAGE_BLOCKS + (blocks % VALUES_PAGE_BLOCKS != 0u)) * columns;
}

/* ---- Questions */

/* What is told about each group of points. */
struct values_sums {
    uint64_t *points;       /* [groups] so many the conditions let through, */
    uint64_t *with, *sum;   /* so many of them have a value, and the sum of their numbers (or NULL) */
    uint32_t *least, *most; /* must begin with UINT32_MAX and 0 (or NULL) */
};

enum { BY_PLACE, BY_TIME, BY_TRACK };

/* One question to one file, which must have values. All but `state` is for the caller to fill in; only one of the functions below may then be called with it. */
struct values_ask {
    struct gpt2_cursor *c;
    unsigned order;                 /* what positions are: BY_PLACE ...; BY_TRACK all columns below are those of gpt2_tracks() */
    const struct conditions *where; /* or NULL */
    const struct column *of;        /* the numbers to add up, or NULL */
    const struct column *by;        /* a point's group is the run's plus its number in this column, or NULL */
    struct values_sums sums;        /* of values_add() */
    uint64_t *left;                 /* so many numbers may be looked at; or NULL: as many as it takes */
    /* Which names there are, instead of a sum: `of` is a category, and `seen` isn't NULL but has room for each of its names and 0, with zeros at first. pair() then hears of each
     * group and each name in it, now and then more than once; if it returns something else than 0, values_add() returns -1. The names that tracks are put in order by stand in no
     * column: all points of a call have the name number `name`, `of` is NULL, and `seen` has room for each group. */
    uint32_t *seen, name;
    int (*pair)(void *ctx, uint64_t group, uint32_t name);
    void *ctx;
    struct values_state *state;     /* NULL at first; values_done() */
};

/* (A sum, a least or largest number may be one that the column can't have, if a file with right checksums is wrong: whoever tells them has to look at that, see measure().)
 * Adds the points of some runs to the groups that are the runs' prefixes. A position is 4096 x the block's number + the place in it; a run may go on in
 * the blocks behind its first one, but not past the end of one that isn't full. The runs must be in order. Returns 0, or -1 and the cursor's error. */
int values_add(struct values_ask *q, const struct wm_run *run, size_t n);
/* The next points in from..to-1 among which there are some that meet the conditions are those from *a to before *b; if there are none, *a = *b = to. */
int values_next(struct values_ask *q, uint64_t from, uint64_t to, uint64_t *a, uint64_t *b);
/* pass[i] becomes 1 if the conditions let the point at position from + i through, else 0. */
int values_pass(struct values_ask *q, uint64_t from, size_t n, unsigned char *pass);
/* The values of the points at positions from..from + n - 1, all columns of a point in one number as in struct column. columns: bit i for columns.c[i]; the
 * others become 0; those that are asked for must stand in the same word. Asks for no conditions. */
int values_read(struct values_ask *q, uint32_t columns, uint64_t from, size_t n, uint64_t *out);
void values_done(struct values_ask *q);

#endif
