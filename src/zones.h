/* zones.h: counts the points in areas (step 48; docs/FORMAT.md 8 and 9): finds which points of a .gpt2 lie in each zone of a .gpzone, and writes
 * their numbers at every time into a table (ztable.h). A point on an edge is in the zone. Everything is worked out in whole numbers. */
#ifndef ZONES_H
#define ZONES_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "tilefile.h"
#include "ztable.h"

struct zones;

/* Reads a .gpzone, whose bytes must stay where they are until zones_free(). NULL if it is broken or too large, or takes more than `mem` bytes with
 * these; then *why. */
struct zones *zones_read(const unsigned char *data, size_t size, uint64_t mem, const char **why);
void zones_free(struct zones *z);

struct zones_result {
    uint64_t points, in_any, in_several, bytes;
};

/* With `mem` below: or as much as it needs, if that is more. */
#define ZONES_OR_MORE (UINT64_C(1) << 63)

/* Counts the points of the .gpt2 `file` and writes their table to `out`, an empty file, or if that is NULL compares it with the one in `fd`. It takes
 * at most `mem` bytes, those of `z` among them; if that isn't enough, the reason says how much it needs. 0, or -1 with the reason in err: also a
 * difference. */
int zones_count(const struct zones *z, const struct zones_file *file, uint64_t mem, FILE *out, int fd, struct zones_result *result, char *err,
                size_t err_size);

/* ---- The tables beside a dataset's files: FILE.SET.gpzt for the zones of SET.gpzone ---- */

#define ZONES_MOST_SET 32u /* characters of a SET: a-z 0-9 - _ */

/* Counts the points of these files and writes their tables, but under other names, which it adds to `made`. *result has the sums. Returns for how
 * many of the files it did so: if not for all, err says what is wrong with the next one. */
size_t zones_make(const struct zones *z, const char *set, int dir_fd, const struct zones_file *files, size_t n, uint64_t mem, struct text *made,
               struct zones_result *result, char *err, size_t err_size);

/* Gives the finished tables their names, so that they are seen: all, or -1 with the reason in err. A table that was there before keeps another name.
 * In any case zones_end() must come next, and no signal in between: temp_hold_signals(). */
int zones_place(int dir_fd, struct text *made, char *err, size_t err_size);
/* `well`: all tables are placed, and the older ones go. Else the new ones go, placed or not, and the older ones are back. After that `made` is empty. */
void zones_end(int dir_fd, struct text *made, int well);

struct zones_set {
    char name[ZONES_MOST_SET + 1u];
    size_t n;
    struct ztable *table[]; /* one for each of the dataset's files, in their order */
};

/* Opens the tables of these n files, which are in the order of time. NULL, with the reason in err, if one isn't there, is broken, or was made from
 * other data or other zones than the rest (*http is 404), or can't be read (500). names: with the zones' names, for zonal_answer(). */
struct zones_set *zones_open_set(int dir_fd, const char *set, int names, const struct zones_file *files, size_t n, int *http, char *err,
                                 size_t err_size);
void zones_close_set(struct zones_set *s);

/* Adds each SET for which `file` has a table, in the order of the alphabet: ZONES_MOST_SET + 1 bytes for each. -1 with errno if the folder can't be
 * read. */
int zones_sets(int dir_fd, const char *file, struct text *sets);

#endif
