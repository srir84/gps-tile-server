/* tracks.c: writes the points in the order of their names and seconds (tracks.h): a second sort beside the build's own. */
#include "tracks.h"

#include <errno.h>
#include <stdlib.h>

#include "geo.h"
#include "lanes.h"
#include "sorter.h"
#include "sys.h"
#include "values.h"

void tracks_columns(const struct columns *of_file, uint32_t who, int64_t first, int64_t last, struct columns *out)
{
    *out = (struct columns){.n = TRACK_VALUES,
                            .c = {[TRACK_SECOND] = {.lowest = first, .most = (uint32_t)((uint64_t)last - (uint64_t)first) + 1u, .bits = 32u},
                                  [TRACK_X] = {.lowest = 1, .most = UINT32_MAX, .bits = 32u, .shift = 32u, .word = 1u},
                                  [TRACK_Y] = {.lowest = 1, .most = UINT32_MAX, .bits = 32u, .word = 1u}}};
    for (uint32_t i = 0u; i < of_file->n; i++) {
        if (i == who)
            continue;
        out->c[out->n] = of_file->c[i];
        out->c[out->n++].word = 2u;
    }
}

struct tracks {
    struct sorter sorter;
    FILE *runs;
    struct columns columns;
    const struct columns *of_file;
    uint32_t who, names;
    uint64_t points;
    int64_t first;
    uint64_t sum; /* of all words of all records as they are written */
    /* While the section is written: */
    struct lanes *lanes;
    uint64_t done;    /* points */
    uint32_t begun;   /* so many names' first points are known */
    size_t filled;    /* records in the block */
    uint64_t *record; /* [VALUES_BLOCK * TRACK_WORDS] */
    unsigned char page[VALUES_PAGE];
};

enum build_status tracks_begin(struct tracks **out, const struct columns *cs, uint32_t who, uint64_t points, int64_t first, int64_t last, uint64_t bytes, FILE *runs)
{
    struct tracks *const t = *out = sys_calloc(1u, sizeof *t);
    if (t == NULL) {
        sys_fclose(runs);
        return BUILD_NO_MEMORY;
    }
    t->runs = runs;
    t->of_file = cs;
    t->who = who;
    t->names = cs->c[who].names;
    t->points = points;
    t->first = first;
    tracks_columns(cs, who, first, last, &t->columns);
    if (bytes > SIZE_MAX || sorter_begin(&t->sorter, (size_t)bytes, runs) != 0)
        return BUILD_NO_MEMORY;
    sorter_set_words(&t->sorter, TRACK_WORDS);
    return BUILD_OK;
}

/* A sorted record as lanes.c takes it: the second, x and y, the values. */
static void as_written(const uint64_t from[TRACK_WORDS], uint64_t to[TRACK_WORDS])
{
    uint32_t x, y;
    geo_split(from[1], &x, &y);
    to[0] = from[0] & UINT32_MAX;
    to[1] = (uint64_t)x << 32 | y;
    to[2] = from[2];
}

enum build_status tracks_add(struct tracks *t, uint64_t code, int64_t ts, uint64_t values)
{
    struct sorter *const s = &t->sorter;
    uint64_t *const r = s->chunk + s->filled * TRACK_WORDS, written[TRACK_WORDS];
    r[0] = (uint64_t)column_number(&t->of_file->c[t->who], values) << 32 | ((uint64_t)(ts - t->first) + 1u);
    r[1] = code;
    r[2] = values;
    as_written(r, written);
    t->sum += written[0] + written[1] + written[2];
    return ++s->filled == s->room ? sorter_flush(s) : BUILD_OK;
}

enum build_status tracks_added(struct tracks *t)
{
    return sorter_end(&t->sorter);
}

static void store64(unsigned char *p, uint64_t v)
{
    for (unsigned i = 0u; i < 8u; i++)
        p[i] = (unsigned char)(v >> 8u * i);
}

/* The next name's points begin here. */
static enum build_status begin_name(struct tracks *t)
{
    const uint32_t at = t->begun % TRACKS_BEGINS;
    enum build_status st = BUILD_OK;
    if (at == 0u && t->begun != 0u) {
        store64(t->page + 8u * TRACKS_BEGINS, t->done);
        st = lanes_page(t->lanes, t->begun / TRACKS_BEGINS - 1u, t->page);
    }
    store64(t->page + 8u * at, t->done);
    t->begun++;
    return st;
}

static enum build_status take_record(void *ctx, const uint64_t *r)
{
    struct tracks *const t = ctx;
    enum build_status st = BUILD_OK;
    const uint32_t name = (uint32_t)(r[0] >> 32);
    if (name != column_number(&t->of_file->c[t->who], r[2]) || name > t->names || name + 1u < t->begun || t->done == t->points) { /* that isn't what went into the temporary file */
        errno = EIO;
        return BUILD_TEMP_ERROR;
    }
    while (st == BUILD_OK && t->begun <= name)
        st = begin_name(t);
    as_written(r, t->record + t->filled++ * TRACK_WORDS);
    if (st == BUILD_OK && (++t->done == t->points || t->filled == VALUES_BLOCK)) {
        st = lanes_block(t->lanes, t->record, t->filled);
        t->filled = 0u;
    }
    return st;
}

enum build_status tracks_write(struct tracks *t, FILE *out, uint64_t at, uint64_t memory, uint64_t *size, uint32_t *crc)
{
    const uint64_t blocks[2] = {t->points / VALUES_BLOCK + (t->points % VALUES_BLOCK != 0u), 0u}, pages = tracks_pages(t->names);
    const uint64_t used = lanes_bytes(&t->columns, blocks) + VALUES_BLOCK * TRACK_WORDS * sizeof *t->record + pages * sizeof(uint32_t);
    const unsigned char head[TRACKS_HEAD] = {[4] = (unsigned char)t->who};
    t->record = sys_malloc(VALUES_BLOCK * TRACK_WORDS * sizeof *t->record);
    enum build_status st = t->record == NULL ? BUILD_NO_MEMORY : lanes_begin_behind(out, at, head, sizeof head, pages, &t->columns, TRACK_WORDS, blocks, &t->lanes);
    if (st == BUILD_OK)
        st = sorter_merge(&t->sorter, memory > used ? memory - used : 0u, take_record, t);
    while (st == BUILD_OK && t->begun < pages * TRACKS_BEGINS + 1u) /* names behind the last one that has points, and where that one ends */
        st = begin_name(t);
    return st == BUILD_OK ? lanes_end(t->lanes, t->sum, size, crc) : st;
}

void tracks_free(struct tracks *t)
{
    const int why = errno; /* of a failure before this */
    if (t != NULL) {
        sorter_free(&t->sorter);
        lanes_free(t->lanes);
        free(t->record);
        sys_fclose(t->runs);
    }
    free(t);
    errno = why;
}
