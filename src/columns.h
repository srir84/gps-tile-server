/* columns.h: the values that points have beside their place and time (docs/FORMAT.md, 4.10): what each column is called, which numbers
 * stand for its values, and what a question may ask about them. In every file 0 stands for "none"; 1 for the lowest value that the column
 * can have, or for a category's first name. */
#ifndef COLUMNS_H
#define COLUMNS_H

#include <stddef.h>
#include <stdint.h>

#define COLUMNS_MOST 8u         /* columns of a file */
#define COLUMNS_ROOM 11u        /* and with those that only its tracks have (tracks.h) */
#define COLUMN_NAME 32u         /* bytes of a column's name */
#define COLUMN_NAMES 1048575u   /* names of a category, */
#define COLUMN_NAMES_USUAL 255u /* if nobody says that there are more, */
#define COLUMN_TEXT 200u        /* and the bytes of one */
#define COLUMN_DECIMALS 9u
#define COLUMNS_HEAD 16u   /* a list of columns in a file: CRC-32 of all that follows, how many columns, the list's bytes, 4 zeros; then */
#define COLUMNS_RECORD 64u /* a record for each, and all names, each with its size in front as a LEB128 */
#define COLUMNS_LARGEST (UINT32_C(16) << 20) /* no list is larger */

struct column {
    char name[COLUMN_NAME + 1u];
    int category;      /* its numbers stand for names */
    uint32_t decimals; /* else for a multiple of 10^-decimals: */
    int64_t lowest;    /* 1 for so many of them, 2 for one more */
    uint32_t most;     /* no number is larger */
    uint32_t bits;     /* that `most` takes */
    uint32_t shift;    /* where a point's number stands in the 64 bits of all its columns: the first column's in the highest that are used */
    uint32_t word;     /* and in which 64 bits, for a record that has more of them */
    uint32_t names;
    const unsigned char **name_at; /* [names]: a LEB128 and the text */
};

struct columns {
    uint32_t n; /* 0: the points have no values */
    struct column c[COLUMNS_ROOM];
    unsigned char *bytes; /* what name_at points into, or NULL: it is somebody else's */
};

void columns_free(struct columns *cs);

/* What a message shows of a question: at most its first 60 bytes, whole characters, and a ? for each control character. Returns out. */
#define COLUMN_SHOWN 61u
const char *column_shown(const char *s, size_t n, char out[COLUMN_SHOWN]);

/* The column with this name, or NULL. */
const struct column *columns_named(const struct columns *cs, const char *name, size_t size);

/* Gives each column its place in 64 bits. Returns how many bits all of them take: more than 64 can't be kept. */
uint32_t columns_lay_out(struct columns *cs);

static inline uint32_t column_number(const struct column *c, uint64_t values)
{
    return (uint32_t)(values >> c->shift & (UINT64_MAX >> (64u - c->bits)));
}

/* No number of this column is larger: a category has only so many names. */
static inline uint32_t column_most(const struct column *c)
{
    return c->category ? c->names : c->most;
}

/* One option of `import`: NAME=COLUMN[:DECIMALS[:LOW..HIGH]] for numbers, NAME=COLUMN[:NAMES] for a category. *source: where COLUMN
 * begins in `text`, for *source_size bytes. Returns 0, or -1 and why. */
int column_read_option(struct columns *cs, int category, const char *text, const char **source, size_t *source_size, char *why, size_t why_size);

/* A plain decimal, "-12.5" or "1.2e3", as a multiple of 10^-decimals, cut towards zero. Returns how much was cut off: 0 nothing, 1 less than
 * a half, 2 a half, 3 more; or -1: it is no number, or -2: it is 2^62 or more. */
int decimal_units(const char *s, size_t n, uint32_t decimals, int64_t *out);

/* The number that stands for a value: 0 if it is none, outside of the column's range, or no number. *how: COLUMN_*. */
enum column_fit { COLUMN_NONE, COLUMN_EXACT, COLUMN_ROUNDED, COLUMN_OUTSIDE, COLUMN_UNREADABLE };
uint32_t column_from_text(const struct column *c, const char *s, size_t n, enum column_fit *how);
/* The same for a double: a NaN is none, and for a category it is the number of the name, or 0 for none. A decimal of up to 15 digits comes out as it would from its
 * text, if the column has so many units at most; beyond that two of them can share a double. */
#define COLUMN_UNITS_OF_DOUBLES (INT64_C(1) << 51)
uint32_t column_from_double(const struct column *c, double x, enum column_fit *how);

/* The columns as bytes for a file, without the CRC-32 in the first four. The caller frees them. NULL: no memory, or *size (a multiple of 8) is
 * more than COLUMNS_LARGEST. */
unsigned char *columns_encode(const struct columns *cs, size_t *size);
/* How large the list is that begins with these COLUMNS_HEAD bytes, or 0: it can't be one. */
size_t columns_size(const unsigned char *head);

/* Reads such bytes, whose CRC-32 the caller has checked, and which must stay: the names point into them. sorted: each category's names must be in the order of their bytes, and
 * no two the same (in a .gpt2; a .pts has them as they came). Returns 0, -1: that isn't a list of columns, or -2: no memory. */
int columns_decode(const unsigned char *bytes, size_t size, int sorted, struct columns *cs);

/* 1 if no sum of so many points' numbers, or of what they stand for, is too large for 64 bits. */
int columns_sums_fit(const struct columns *cs, uint64_t points);

/* 1 if the points of two files with these columns can be put into one: the same but for the categories' names. */
int columns_alike(const struct columns *a, const struct columns *b);

/* The numbers that a file's names have in the columns of several files together. */
struct columns_map {
    uint32_t *to[COLUMNS_MOST]; /* [names + 1] for a category, else NULL */
};
/* Joins the columns of n files, which must stay: the names point into them. `all` gets every name once, in the order of their bytes; map[i] is for each[i] and to
 * be freed with columns_map_free(). Returns 0; -1: each[*wrong] isn't like the first one; -2: no memory; -3: column *wrong has more names than it may have. */
int columns_join(const struct columns *const *each, size_t n, struct columns *all, struct columns_map *map, size_t *wrong);
void columns_map_free(struct columns_map *map);
/* From one of the files' values of a point to those of all together. Returns 0, or -1: a number that stands for nothing, or bits that no column has. */
int columns_translate(const struct columns *its, const struct columns_map *map, uint64_t *values);

/* A name of a category. */
static inline const char *column_text(const struct column *c, uint32_t number, size_t *size)
{
    const unsigned char *p = c->name_at[number - 1u];
    *size = p[0] < 128u ? p[0] : (size_t)(p[0] & 127u) + 128u * p[1]; /* at most COLUMN_TEXT */
    return (const char *)p + (p[0] < 128u ? 1 : 2);
}
/* Its number, or 0. The names must be in the order of their bytes. */
uint32_t column_find(const struct column *c, const char *s, size_t size);

/* ---- Conditions: "type:Tanker,Cargo;speed:0.5..12" */

struct number_range {
    uint32_t lo, hi;
};

struct conditions {
    uint32_t n;
    struct {
        const struct column *column;
        uint32_t ranges, first; /* range[first..first + ranges): in order, and with a gap between two */
    } at[COLUMNS_ROOM];
    struct number_range *range; /* conditions_free() */
};

/* A column, ':' and what its value may be, for one or more columns with ';' between them. For a category names with ',' between them, for
 * numbers LOW..HIGH (both count, and either may be missing) or one number. `any` is any value; nothing at all is none. %XX is one byte of
 * a name. A name that this file doesn't have is no mistake here, but *unknown is where the first one stands in `text`, or else NULL. Returns 0, -1 and why, or
 * -2: no memory. */
int conditions_read(const struct columns *cs, const char *text, struct conditions *out, const char **unknown, char *why, size_t why_size);
void conditions_free(struct conditions *c);

/* The value that a number of units stands for, as a decimal with all its digits: "-12.50". Returns its size. */
#define DECIMAL_TEXT 32u
size_t decimal_text(int64_t units, uint32_t decimals, char out[DECIMAL_TEXT]);

/* units / n (n > 0) with six digits more than the column has, rounded half away from zero. */
#define AVERAGE_TEXT 40u
size_t average_text(int64_t units, uint64_t n, uint32_t decimals, char out[AVERAGE_TEXT]);

#endif
