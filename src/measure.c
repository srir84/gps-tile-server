/* measure.c: questions about points and their values (measure.h). Which points count is found out by place, for a short window in the order of their times, or name by name
 * (tracks.h). In any case they come as runs: points that lie next to each other in the file and belong to one group. values.c looks at the numbers of 64 points at a time. */
#include "measure.h"

#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpt2.h"
#include "listing.h"
#include "parallel.h"
#include "radix.h"
#include "sys.h"
#include "threadctx.h"
#include "tracks.h"
#include "wm.h"
#include "ztable.h"

/* The work for a question is counted in numbers to look at, about 8 in a nanosecond. */
#define NUMBERS_NS 8u
/* To find out by place in which span of time points lie, the more of them are asked for together, the less each one costs (wm_walk_ns). */
#ifndef TIMES_AT_ONCE
#define TIMES_AT_ONCE WM_EXTRACT_LIMIT
#endif
#ifndef PIECES_AT_ONCE
#define PIECES_AT_ONCE 65536u
#endif
#define RUN_MOST (UINT32_C(1) << 31)
#ifndef INTERVALS_MOST
#define INTERVALS_MOST (UINT32_C(1) << 20) /* of points that a box holds */
#endif
#define SIDE 16u                       /* to see where a place lies to one of a polygon's sides */
#define EVERY_MOST (UINT64_C(1) << 36) /* seconds, about 2,000 years */
/* A question that takes long is cut into shares of about so many nanoseconds, and up to 8 threads take one after the other. So those that are worked on at the same time lie side
 * by side, and need the same chunks of the time index. How a question is cut never depends on the machine. */
#define SHARES 65536u
#define HANDS 8u
#define SUMS_AT_ONCE 2097152u /* groups in all of a question's threads together, 64 MB; but at least one thread has its own */
#ifndef SHARE_NS
#define SHARE_NS UINT64_C(8000000)
#endif
#define EACH 4096u             /* so many points of tracks tell at once where or when each of them was */
#define SECOND_NS 4u           /* for a point's second in tracks, */
#define XY_NS 6u               /* and for its place */
#ifndef PAIRS_MOST
#define PAIRS_MOST (UINT64_C(1) << 23) /* a group and a name in it: so many different ones */
#endif
#ifndef PAIRS_AT_ONCE
#define PAIRS_AT_ONCE (UINT32_C(1) << 17) /* and so many that a thread keeps for itself */
#endif
#define PAIR_NS 40u            /* to keep such a pair, and to put all of them in order */
/* What a question takes is estimated for each way to answer it, and the least one wins. These were fitted to thousands of random questions about one day and four weeks of ships
 * that were asked in every way (docs/steps/step-51.md). */
#define CUT_NS 300u   /* one of the columns of a block of which only a part is asked for */
#define COLUMN_NS 4u  /* one of the columns of 64 points that lie side by side */
#define PIECE_NS 12u  /* those of 64 points that go to the same group and have the same name, for each column; or a point that goes there alone */
#define FEW_POINTS 8.0 /* a name with so many points has twice as many neighbors with other names as one with very many */
#define MANY_NS 100u  /* a pair, if they are so many that they have to be put in order more than once */
#define CODES_NS 1000u /* to get a block of points' places for a look at 64 of them */
#define SHAPE_NS 16u  /* to see whether a square lies in a polygon, and 1 more for each side */
/* In tracks: */
#define PAGE_NS 32u      /* what the pages say about a block, for each condition or column */
#define KEPT_NS 0.29     /* one of the numbers that are looked at, if the cache has room for all tracks, */
#define AFRESH_NS 0.56   /* and if not */
#define ITS_SECOND_NS 8u /* of a point that is read */
#define ITS_PLACE_NS 24u /* of such a point, and 2 more for each side of a polygon */
#define STRETCH_NS 14u   /* points of a name that follow each other in one span of time */
#define NAME_NS 12u      /* a name, if each one is counted or is a group of its own */
#define STRETCH 256u     /* so many of them, if there is no such span */

#ifdef GPSTILES_WASM
#define FAR_AWAY 1 /* a file that has neither tracks nor an order of times may be one on a server, and a look at a few more places takes long */
#else
#define FAR_AWAY 0
#endif

/* Groups and the names in them: group << 32 | name, for all segments together. The first `done` of them are in order, and different. */
struct pairs {
    uint64_t *its;
    size_t done, n, room;
};

/* What all threads that work on a question together may use, and what they have used so far, in numbers to look at; and the pairs that they have found. */
struct pot {
    uint64_t most, most_pairs;
    _Atomic uint64_t used;
    pthread_mutex_t lock; /* for the pairs */
    struct pairs all;
};

/* One file's part of the answer, or what one thread does of it. */
struct job {
    const struct measure *ask;
    struct pot *pot;
    uint64_t left, noted; /* of the pot, if nobody else takes any more; and when the others were told the last time */
    enum area_status st;
    int timed, by_time; /* the points' times matter; they are found in that order */
    int by_track;       /* they are found name by name; */
    int by_name;        /* and these names are the groups */
    uint32_t each;      /* then so many nanoseconds go into looking at each one's place or second, if that is needed */
    uint32_t groups;
    int paid;               /* for reading the times of all points in the place */
    struct wm_cursor *w;    /* NULL: all points in the place count, and their times don't matter */
    const struct wm_index *index;
    const struct wm_params *time;
    size_t seen; /* add.seen has so many entries; 0: nobody asked for names */
    size_t runs, pieces, points;
    uint64_t from, to;        /* by place: only points at these positions belong to the share */
    struct area_shape *shape; /* by time: it counts the looks at the polygon's sides. So many more were */
    uint64_t looks;           /* allowed when the last ones were paid for */
    int64_t begin;            /* of the first span */
    /* If the names in each group are to be counted. `direct`: a share has all points of a group one after the other, or all of a name, so that each name of a group is new only
     * once. Else the pairs are kept, and counted at the end. `named`: the names are those that the tracks are put in order by. */
    int alone, direct, named;
    double mixed[2];  /* so many different names 64 points have that lie side by side by place, and by time; or pairs of one that is counted and its group, a name or a pixel */
    uint64_t steps;   /* in about so many steps of time lie nearly all points of the window */
    const uint32_t *to_group, *to_name; /* a segment's groups and names among those of all, or NULL: the same */
    struct pairs pairs;
    struct wm_time_filter in;
    struct values_ask add;  /* adds up the numbers of the points in run[0..runs) */
    struct values_ask look; /* has only the conditions: if they let none of 64 points through, their times needn't be known */
    struct values_ask when, where; /* read the seconds and the places in tracks */
    struct wm_run run[GPT2_RUNS];
    union {
        struct wm_interval piece[PIECES_AT_ONCE]; /* `points` points, whose times are to be read, */
        uint64_t number[2][EACH];         /* or what `when` and `where` have read */
    };
    uint32_t group[PIECES_AT_ONCE];           /* and which pixels they are in */
    uint16_t bucket[TIMES_AT_ONCE], second[TIMES_AT_ONCE];
};

static int say(char *why, size_t size, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    (void)vsnprintf(why, size, format, args);
    va_end(args);
    return MEASURE_WRONG;
}

/* Tells the others what this one has used since the last time. If all together have used too much that is the end. */
static int note(struct job *j)
{
    const uint64_t more = j->noted - j->left;
    j->noted = j->left;
    if (atomic_fetch_add_explicit(&j->pot->used, more, memory_order_relaxed) + more <= j->pot->most)
        return 0;
    j->st = AREA_LIMIT;
    return -1;
}

static int spend(struct job *j, uint64_t ns)
{
    if (ns > j->left / NUMBERS_NS) {
        j->st = AREA_LIMIT;
        return -1;
    }
    j->left -= ns * NUMBERS_NS;
    return note(j);
}

/* Puts the pairs in order, and leaves each one only once. */
static void settle(struct pairs *p)
{
    size_t n = 0u;
    radix_sort_records(p->its, p->n, 1u, 1u);
    for (size_t i = 0u; i < p->n; i++) {
        if (i == 0u || p->its[i] != p->its[n - 1u])
            p->its[n++] = p->its[i];
    }
    p->n = p->done = n;
}

/* Gives the pairs that this thread has found to those of all. If there are too many different ones the question is refused, however it is cut into shares, and whoever sees it first. */
static int hand_over(struct job *j)
{
    struct pairs *const all = &j->pot->all, *const mine = &j->pairs;
    settle(mine);
    (void)pthread_mutex_lock(&j->pot->lock);
    size_t room = all->room;
    while (room - all->n < mine->n)
        room = room * 2u + PAIRS_AT_ONCE;
    uint64_t *const its = room != all->room ? sys_realloc(all->its, room * sizeof *its) : all->its;
    if (its != NULL) {
        memcpy(its + all->n, mine->its, mine->n * sizeof *its);
        *all = (struct pairs){its, all->done, all->n + mine->n, room};
        if (all->n / 2u > all->done)
            settle(all);
    }
    if (its == NULL || all->done > j->pot->most_pairs)
        j->st = its == NULL ? AREA_NO_MEMORY : AREA_LIMIT;
    (void)pthread_mutex_unlock(&j->pot->lock);
    mine->n = 0u;
    return j->st == AREA_OK ? 0 : -1;
}

/* values_add() has found a name that this group didn't have, as far as it knows. */
static int new_name(void *ctx, uint64_t group, uint32_t name)
{
    struct job *const j = ctx;
    struct pairs *const p = &j->pairs;
    if (j->direct) {
        j->add.sums.sum[group]++;
        return 0;
    }
    if (p->its == NULL && (p->its = sys_malloc(PAIRS_AT_ONCE * sizeof *p->its)) == NULL) {
        j->st = AREA_NO_MEMORY;
        return -1;
    }
    if (p->n == PAIRS_AT_ONCE && hand_over(j) != 0)
        return -1;
    p->its[p->n++] = (uint64_t)(j->to_group != NULL ? j->to_group[group] : (uint32_t)group) << 32 | (j->to_name != NULL ? j->to_name[name] : name);
    if (j->left < PAIR_NS * NUMBERS_NS) {
        j->st = AREA_LIMIT;
        return -1;
    }
    j->left -= PAIR_NS * NUMBERS_NS;
    return 0;
}

/* The end of a share. The next one begins as if it were the first, so that its work doesn't depend on who has done what before: the same questions are refused each time. */
static void end_share(struct job *j)
{
    if (j->add.seen == NULL || j->direct)
        return;
    if (j->pairs.n != 0u)
        (void)hand_over(j);
    memset(j->add.seen, 0, j->seen * sizeof *j->add.seen);
}

static int add_up(struct job *j, const struct wm_run *run, size_t n)
{
    const int count = j->add.where == NULL && j->add.of == NULL && j->add.by == NULL && j->add.seen == NULL; /* and the file needn't have values */
    for (size_t i = 0u; i < n && count; i++)
        j->add.sums.points[run[i].prefix] += run[i].n;
    if (count || values_add(&j->add, run, n) == 0)
        return note(j);
    j->st = j->st != AREA_OK ? j->st : area_gpt2_status(j->add.c);
    return -1;
}

static int add_run(struct job *j, uint64_t pos, uint32_t n, uint32_t group)
{
    struct wm_run *const r = j->run + j->runs;
    if (j->runs > 0u && r[-1].prefix == group && r[-1].pos + r[-1].n == pos && n <= RUN_MOST - r[-1].n) {
        r[-1].n += n;
        return 0;
    }
    *r = (struct wm_run){.pos = pos, .n = n, .prefix = group};
    if (++j->runs < GPT2_RUNS)
        return 0;
    j->runs = 0u;
    return add_up(j, j->run, GPT2_RUNS);
}

/* The span of time in which a point of this step lies. A time before the first or after the last point's is none of the data's: the browser reader made it up for a piece that
 * isn't here yet, or the file lies about its limits, which only gpstiles verify finds out. */
ALWAYS_INLINE uint32_t span_at(const struct job *j, int64_t time)
{
    const uint64_t span = time > j->begin ? ((uint64_t)time - (uint64_t)j->begin) / j->ask->every : 0u;
    return span < j->groups ? (uint32_t)span : j->groups - 1u;
}

ALWAYS_INLINE uint32_t span_of(const struct job *j, uint32_t bucket, uint32_t second)
{
    return span_at(j, (int64_t)((uint64_t)j->time->t_epoch + (uint64_t)bucket * j->time->t_step + second));
}

/* What it costs to read the times of all points in a place, which lie in n intervals */
static uint64_t times_cost(const struct job *j, uint64_t points, size_t n)
{
    const uint64_t many = points / TIMES_AT_ONCE, rest = points % TIMES_AT_ONCE, pieces = n / (many + 1u) + 1u, every = j->ask->every;
    return many * wm_walk_ns(j->index, &j->in, j->begin, every, TIMES_AT_ONCE, pieces, TIMES_AT_ONCE, 0) + wm_walk_ns(j->index, &j->in, j->begin, every, rest, pieces, rest, 0);
}

/* Reads the times of the points in the pieces: those in the window count. */
static int read_times(struct job *j)
{
    const size_t n = j->pieces;
    const int spans = j->ask->every != 0u, seconds = j->time->seconds && j->time->t_step > 1u;
    if (!j->paid && spend(j, wm_walk_ns(j->index, &j->in, j->begin, j->ask->every, j->points, n, j->piece[n - 1u].b - j->piece[0].a, 0)) != 0)
        return -1;
    j->pieces = 0u;
    j->points = 0u;
    if (wm_extract_spans(j->w, j->piece, n, &j->in, j->begin, j->ask->every, j->bucket, seconds ? j->second : NULL) != 0) {
        j->st = area_wm_status(j->w);
        return -1;
    }
    size_t at = 0u;
    for (size_t i = 0u; i < n; i++) {
        for (uint64_t pos = j->piece[i].a; pos < j->piece[i].b; pos++, at++) {
            const uint32_t second = seconds ? j->second[at] : 0u;
            if ((!j->in.active || wm_inside(&j->in, j->bucket[at], second)) && add_run(j, pos, 1u, spans ? span_of(j, j->bucket[at], second) : j->group[i]) != 0)
                return -1;
        }
    }
    return 0;
}

/* Looks at a polygon's sides are paid for in numbers to look at, too: so many are allowed, */
static void allow_looks(struct job *j)
{
    j->looks = j->shape->geom_left = j->left / SIDE;
}

/* and so many of them there were. */
static void pay_looks(struct job *j)
{
    const uint64_t numbers = (j->looks - j->shape->geom_left) * SIDE;
    j->left -= numbers < j->left ? numbers : j->left;
}

/* Points of tracks from a to before b: their seconds say which span of time they belong to, and their places which pixel, or if they lie in the polygon. */
static int take_each(struct job *j, uint64_t a, uint64_t b, uint32_t group)
{
    const struct measure *const ask = j->ask;
    const int tile = ask->box == NULL && ask->poly == NULL, spans = ask->every != 0u;
    const int64_t before = spans ? gpt2_tracks(gpt2_cursor_file(j->add.c), NULL)->columns.c[TRACK_SECOND].lowest - 1 : 0;
    for (size_t n; a < b; a += n) {
        n = b - a < EACH ? (size_t)(b - a) : EACH;
        if (spend(j, n * (uint64_t)j->each) != 0)
            return -1;
        if ((spans && values_read(&j->when, 1u << TRACK_SECOND, a, n, j->number[0]) != 0) ||
            ((tile || ask->poly != NULL) && values_read(&j->where, 1u << TRACK_X | 1u << TRACK_Y, a, n, j->number[1]) != 0)) {
            j->st = area_gpt2_status(j->add.c);
            return -1;
        }
        allow_looks(j);
        for (size_t i = 0u, end; i < n; i = end) {
            const uint32_t x = (uint32_t)(j->number[1][i] >> 32), y = (uint32_t)j->number[1][i];
            end = i + 1u;
            if (tile) {
                group = (y >> (24u - ask->zoom) & 255u) << 8 | (x >> (24u - ask->zoom) & 255u);
            } else if (spans) {
                const uint64_t number = j->number[0][i];
                group = span_at(j, before + (int64_t)number);
                const int64_t next = (int64_t)((uint64_t)j->begin + (group + UINT64_C(1)) * ask->every) - before;
                while (ask->poly == NULL && end < n && j->number[0][end] >= number && (int64_t)j->number[0][end] < next)
                    end++; /* this name's next points lie in the same span */
            }
            if (ask->poly != NULL && !area_shape_has(j->shape, x, y))
                continue;
            if (add_run(j, a + i, (uint32_t)(end - i), group) != 0)
                return -1;
        }
        pay_looks(j);
    }
    return note(j);
}

/* The points from a to before b lie in the place, and in this pixel. Of tracks: they have this name. */
static int take(void *ctx, uint64_t a, uint64_t b, uint32_t group)
{
    struct job *const j = ctx;
    if (j->direct && (a < j->from || a >= j->to)) /* it belongs as a whole to the share in which it begins */
        return 0;
    a = a > j->from ? a : j->from;
    b = b < j->to || j->direct ? b : j->to;
    while (a < b) {
        uint64_t end = b;
        if (j->w == NULL && (!j->by_track || j->each == 0u)) {
            const uint32_t n = b - a < RUN_MOST ? (uint32_t)(b - a) : RUN_MOST;
            if (add_run(j, a, n, group) != 0)
                return -1;
            a += n;
            continue;
        }
        if (j->look.where != NULL && values_next(&j->look, a, b, &a, &end) != 0) {
            j->st = area_gpt2_status(j->look.c);
            return -1;
        }
        if (j->by_track) {
            if (take_each(j, a, end, group) != 0)
                return -1;
            a = end;
        }
        while (a < end) {
            const size_t room = TIMES_AT_ONCE - j->points, n = end - a < room ? (size_t)(end - a) : room;
            j->piece[j->pieces] = (struct wm_interval){a, a + n};
            j->group[j->pieces++] = group;
            j->points += n;
            a += n;
            if ((n == room || j->pieces == PIECES_AT_ONCE) && read_times(j) != 0)
                return -1;
        }
    }
    return 0;
}

/* These lie in the place and in the window. */
static int take_runs(void *ctx, struct wm_run *run, size_t n, uint64_t ns)
{
    struct job *const j = ctx;
    const int tile = j->ask->box == NULL && j->ask->poly == NULL;
    for (size_t i = 0u; i < n && !tile; i++)
        run[i].prefix = j->ask->every != 0u ? span_of(j, run[i].prefix, 0u) : 0u;
    pay_looks(j);
    const int rc = spend(j, ns) != 0 ? -1 : add_up(j, run, n);
    allow_looks(j);
    return rc;
}

/* 1 if all points of any step are in the same span. */
static int whole_steps(const struct job *j)
{
    const uint64_t step = j->time->t_step, every = j->ask->every;
    const int64_t begin = j->begin, epoch = j->time->t_epoch;
    const uint64_t apart = begin < epoch ? (uint64_t)epoch - (uint64_t)begin : (uint64_t)begin - (uint64_t)epoch;
    return every == 0u || !j->time->seconds || (every % step == 0u && apart % step == 0u);
}

#ifndef GPSTILES_WASM
/* The time index does it alone. So much is already paid for: that is right if the same part of the place's points lies in the window as of all points. If it is more, it costs more, and
 * the index is told how many points' seconds it may read at most. */
static void count_spans(struct job *j, const struct wm_interval *iv, size_t n, uint64_t paid)
{
    const uint64_t twice = wm_second_ns(j->time, j->ask->every) | 1u, most = (j->left / NUMBERS_NS + paid) * 2u / twice;
    struct wm_work_budget left = {.wm_positions_left = most, .payload_bytes_left = UINT64_MAX};
    int64_t *const edges = sys_malloc((j->groups + (size_t)1u) * sizeof *edges);
    j->w = wm_cursor_acquire(j->index);
    if (edges == NULL || j->w == NULL) {
        j->st = AREA_NO_MEMORY;
        goto done;
    }
    for (uint32_t i = 0u; i < j->groups; i++)
        edges[i] = (int64_t)((uint64_t)j->begin + i * j->ask->every);
    edges[j->groups] = INT64_MAX;
    wm_cursor_set_budget(j->w, &left);
    if (wm_count_spans(j->w, iv, n, &j->in, edges, j->groups + (size_t)1u, j->add.sums.points) != 0)
        j->st = area_wm_status(j->w);
    const uint64_t took = ((most - left.wm_positions_left) * twice + 1u) / 2u;
    if (j->st == AREA_OK && took > paid)
        (void)spend(j, took - paid);
done:
    free(edges);
    wm_cursor_release(j->w);
    j->w = NULL;
}
#endif

/* So many blocks tell enough about all in a place, and about all tracks: there a question's points lie closer together. */
#define SAMPLES 64u
#define SAMPLES_OF_TRACKS 256u
#define SAMPLES_OF_NAMES 8u /* so many groups of 64 tell how names are mixed, by place and by time */
#define TIMES_LOOK 64u       /* to count how many of a piece's points are in the window takes as long as to load so many blocks */
#define EXPECTED 4u /* and what was expected of the tracks counts like so many blocks; */
#define UNSURE 32u   /* if they seem to take so many times as long as another way, nobody looks into them */

/* What a few of some points' blocks tell about all of them. */
struct part {
    double pass, some; /* so many meet the conditions, and so many lie in those 64s of which one does: by place the times of all these have to be read */
    double looks;      /* so many numbers are looked at for each point to see that, */
    double of_64;      /* and so many in each group of 64 that holds one of them */
};

/* So many points or numbers as a double, and x of each as a whole number again. There are never 2^63 of them: for a signed number the processor has an instruction. */
static double many(uint64_t n)
{
    return (double)(int64_t)n;
}

static APART uint64_t of_each(uint64_t n, double x)
{
    return (uint64_t)(int64_t)(many(n) * x);
}

static uint64_t least(uint64_t a, uint64_t b)
{
    return a < b ? a : b;
}

/* So many numbers are looked at for each point if a block can't be ruled out: its share of what it costs to get the block, and one for each range. */
static double all_looks(const struct conditions *where)
{
    double looks = 0.0;
    for (uint32_t i = 0u; where != NULL && i < where->n; i++)
        looks += 2.0 + where->at[i].ranges;
    return looks;
}

/* So many of the points' blocks are looked at, if so many numbers are looked at for each of their points: every fourth one at most, and all of them take a tenth of the time that
 * there is, at most. */
static uint64_t samples(uint64_t points, double looks, uint64_t ns, uint64_t enough)
{
    return least(least(ns / (of_each(10u * VALUES_BLOCK / NUMBERS_NS, looks) + 1u), points / (4u * VALUES_BLOCK)) + 1u, enough);
}

/* Asks the conditions in so many of the blocks; the points lie in these n pieces. What was expected counts like `weight` more points that were looked at: a few blocks where no
 * point meets the conditions don't prove that there is none. */
static struct part let_through(struct job *j, struct values_ask *q, const struct wm_interval *iv, size_t n, uint64_t points, uint64_t turns, const struct part *expected, uint32_t weight)
{
    uint64_t before = 0u, seen = 0u, some = 0u, pass = 0u, frames = 0u;
    const uint64_t left = j->left;
    size_t i = 0u;
    for (uint64_t turn = 0u; turn < turns && i < n;) {
        const uint64_t want = points / turns * turn + points / turns / 2u, size = iv[i].b - iv[i].a;
        if (before + size <= want) {
            before += size;
            i++;
            continue;
        }
        const uint64_t pos = iv[i].a + (want - before), block = pos - pos % VALUES_BLOCK, next = block + VALUES_BLOCK;
        size_t k = i;
        while (k > 0u && iv[k - 1u].b > block)
            k--;
        for (; k < n && iv[k].a < next; k++) { /* all pieces in this block: it's loaded once for all of them */
            const uint64_t end = next < iv[k].b ? next : iv[k].b;
            for (uint64_t a = block > iv[k].a ? block : iv[k].a, m; a < end; a += m) {
                unsigned char in[VALUES_FRAME];
                uint64_t these = 0u;
                m = VALUES_FRAME - a % VALUES_FRAME;
                m = m < end - a ? m : end - a;
                if (values_pass(q, a, (size_t)m, in) != 0) {
                    j->st = area_gpt2_status(q->c);
                    return (struct part){0};
                }
                for (uint64_t at = 0u; at < m; at++)
                    these += in[at];
                seen += m;
                frames++;
                pass += these;
                some += these != 0u ? m : 0u;
            }
        }
        turn++;
    }
    const double all = many(seen + weight), groups = weight / (double)VALUES_FRAME, looks = many(left - j->left);
    return (struct part){(many(pass) + weight * expected->pass) / all, (many(some) + weight * expected->some) / all, (looks + weight * expected->looks) / all,
                         (looks + groups * expected->of_64) / (many(frames) + groups)};
}

/* Looks at the names in n groups of up to 64 points. */
static SELDOM void look_at_names(struct job *j, const struct tilefile *tf, unsigned order, const struct wm_interval *group, uint64_t n)
{
    const struct measure *const ask = j->ask;
    const int tile = ask->box == NULL && ask->poly == NULL;
    const struct column *const all = gpt2_values(tf->v2)->columns.c;
    const uint32_t columns = (j->seen != 0u ? 1u << (j->add.of - all) : 0u) | (j->add.by != NULL ? 1u << (j->add.by - all) : 0u);
    struct values_ask q = {.order = order, .c = j->look.c, .left = &j->left};
    uint64_t found = 0u;
    for (uint64_t i = 0u; i < n && j->st == AREA_OK; i++) {
        uint64_t set[4] = {0u}, word[VALUES_FRAME], code[VALUES_FRAME] = {0u}; /* the different ones, but for a few that fall on the same bit */
        const size_t size = (size_t)(group[i].b - group[i].a);
        if (values_read(&q, columns, group[i].a, size, word) != 0 || (tile && (spend(j, CODES_NS) != 0 || gpt2_read_codes(j->look.c, order == BY_TIME, group[i].a, code) != 0)))
            j->st = j->st != AREA_OK ? j->st : area_gpt2_status(j->look.c);
        for (size_t k = 0u; k < size; k++) {
            const uint64_t pixel = code[k] >> (48u - 2u * ask->zoom), bit = (word[k] * UINT64_C(0x9E3779B97F4A7C15) + pixel * UINT64_C(0xD1342543DE82EF95)) >> 56u;
            found += ~set[bit / 64u] >> bit % 64u & 1u;
            set[bit / 64u] |= UINT64_C(1) << bit % 64u;
        }
    }
    values_done(&q);
    j->mixed[order] = many(found) / many(n);
}

/* Room for so many groups, all empty. Returns 0 or -1. */
static int make_sums(struct values_sums *s, size_t groups, int numbers)
{
    s->points = sys_calloc(groups, numbers ? 3u * sizeof(uint64_t) + 2u * sizeof(uint32_t) : sizeof(uint64_t));
    if (s->points == NULL || !numbers)
        return s->points != NULL ? 0 : -1;
    s->with = s->points + groups;
    s->sum = s->with + groups;
    s->least = (uint32_t *)(void *)(s->sum + groups);
    s->most = s->least + groups;
    memset(s->least, 0xFF, groups * sizeof *s->least);
    return 0;
}

/* Adds the groups of one thread or segment to those of all: group i goes to to[i], or stays i. */
static void join_sums(struct values_sums *all, const struct values_sums *its, const uint32_t *to, size_t groups)
{
    for (size_t i = 0u; i < groups; i++) {
        const size_t g = to != NULL ? to[i] : i;
        all->points[g] += its->points[i];
        if (all->with == NULL)
            continue;
        all->with[g] += its->with[i];
        all->sum[g] += its->sum[i];
        all->least[g] = its->least[i] < all->least[g] ? its->least[i] : all->least[g];
        all->most[g] = its->most[i] > all->most[g] ? its->most[i] : all->most[g];
    }
}

/* What one thread has worked out */
struct hand {
    struct values_sums sums;
    struct area_shape shape;
    struct tilefile_explain told;
    enum area_status st;
    uint32_t at; /* the share that went wrong, and how */
    int error_no;
    char error[sizeof ((struct threadctx *)0)->last_error];
};

struct shares {
    const struct job *j; /* the question, and how it is to be answered */
    const struct tilefile *tf;
    struct gpt2_where where;
    const struct wm_interval *iv; /* its place, or its names' points in tracks: */
    size_t n;        /* (if the job goes by name, interval i is about name i) */
    uint64_t points; /* in these intervals */
    uint32_t count;
    _Atomic uint32_t next; /* the first share that nobody has taken yet */
    struct hand hand[HANDS];
};

/* Goes through the points of the job, which has none before interval i. */
static void walk(struct job *j, const struct shares *s, size_t i, struct area_shape *shape)
{
    struct gpt2_where where = s->where;
    int rc = -1;
    where.ctx = j->shape = shape;
    allow_looks(j);
    j->add.left = j->look.left = j->when.left = j->where.left = &j->left;
    j->add.order = j->look.order = j->when.order = j->where.order = j->by_track ? BY_TRACK : j->by_time ? BY_TIME : BY_PLACE;
    j->add.c = j->look.c = j->when.c = j->where.c = gpt2_cursor_acquire(s->tf->v2);
    j->add.pair = new_name;
    j->add.ctx = j;
    if (j->add.c == NULL || (j->timed && !j->by_time && (j->w = wm_cursor_acquire(j->index)) == NULL))
        j->st = AREA_NO_MEMORY;
    else if (j->by_time)
        rc = gpt2_time_order_runs(j->add.c, &j->in, &where, j->run, take_runs, j);
    else if (where.box == NULL && !j->by_track)
        rc = gpt2_tile_pixels(j->add.c, j->ask->zoom, j->ask->x, j->ask->y, take, j);
    else
        for (rc = 0; rc == 0 && i < s->n && s->iv[i].a < j->to; i++) {
            if (j->named && j->runs > 0u && (rc = add_up(j, j->run, j->runs)) == 0) /* all runs of a call have the same name */
                j->runs = 0u;
            j->add.name = (uint32_t)i;
            rc = rc == 0 ? take(j, s->iv[i].a, s->iv[i].b, j->by_name ? (uint32_t)i : 0u) : rc;
        }
    if (rc == 0 && j->points > 0u)
        rc = read_times(j);
    if (rc == 0 && !j->by_time)
        rc = add_up(j, j->run, j->runs);
    if (rc == 0)
        end_share(j);
    if (j->st == AREA_OK)
        j->st = rc != 0 ? area_gpt2_status(j->add.c) : shape->too_much ? AREA_LIMIT : AREA_OK;
    values_done(&j->add);
    values_done(&j->look);
    values_done(&j->when);
    values_done(&j->where);
    wm_cursor_release(j->w);
    gpt2_cursor_release(j->add.c);
    j->w = NULL;
    j->add.c = j->look.c = NULL;
    j->runs = j->pieces = j->points = 0u;
}

#ifndef GPSTILES_WASM
static unsigned shares_for_test;

void measure_set_shares_for_test(unsigned shares)
{
    shares_for_test = shares;
}

/* Where share i begins: at this position, or by time with this bucket. By place it is a block's border, so that a block that is asked for as a whole stays so. No interval before
 * *k has points from there on, and those have *before points. A later share is found by going on from here. */
static uint64_t begin_of(const struct shares *s, uint32_t i, size_t *k, uint64_t *before)
{
    if (s->j->by_time) {
        const uint32_t lo = s->j->in.lo, last = s->j->in.hi < s->j->time->max_bucket ? s->j->in.hi : s->j->time->max_bucket;
        return lo + ((uint64_t)last - lo + 1u) * i / s->count;
    }
    const uint64_t want = s->points / s->count * i;
    for (; *k < s->n && *before + (s->iv[*k].b - s->iv[*k].a) <= want; ++*k)
        *before += s->iv[*k].b - s->iv[*k].a;
    return i == 0u ? 0u : i == s->count || *k == s->n ? UINT64_MAX : (s->iv[*k].a + (want - *before) + VALUES_BLOCK - 1u) / VALUES_BLOCK * VALUES_BLOCK;
}

/* Works on one share after the other, until all are taken or something goes wrong. */
static void lend_a_hand(void *ctx, size_t i)
{
    struct shares *const s = ctx;
    struct hand *const mine = &s->hand[i];
    struct tilefile_explain told;
    size_t k = 0u;
    uint64_t before = 0u;
    uint32_t at = atomic_fetch_add(&s->next, 1u);
    if (at >= s->count) /* the others were faster */
        return;
    struct job *const j = sys_malloc(sizeof *j);
    mine->st = AREA_NO_MEMORY;
    if (j != NULL && make_sums(&mine->sums, s->j->groups, s->j->add.sums.with != NULL) == 0) {
        memcpy(j, s->j, offsetof(struct job, run));
        j->add.sums = mine->sums;
        j->pairs = (struct pairs){0};
        if (j->seen != 0u && (j->add.seen = sys_calloc(j->seen, sizeof *j->add.seen)) == NULL)
            j->st = AREA_NO_MEMORY;
        tilefile_explain_get(&told); /* what the thread itself has counted so far stays out of it */
        tilefile_explain_reset();
        while (j->st == AREA_OK) {
            j->from = begin_of(s, at, &k, &before);
            const size_t first = k;
            j->to = begin_of(s, at + 1u, &k, &before);
            if (j->by_time)
                j->in = (struct wm_time_filter){.active = 1, .lo = (uint32_t)j->from, .hi = (uint32_t)j->to - 1u};
            if (j->from < j->to)
                walk(j, s, first, &mine->shape);
            const uint32_t then = j->st == AREA_OK ? atomic_fetch_add(&s->next, 1u) : s->count;
            if (then >= s->count)
                break;
            at = then;
        }
        tilefile_explain_get(&mine->told);
        tilefile_explain_reset();
        tilefile_explain_add(&told);
        mine->st = j->st;
        free(j->pairs.its);
        free(j->add.seen);
        const struct threadctx *const t = threadctx_peek();
        if (t != NULL) {
            memcpy(mine->error, t->last_error, sizeof mine->error);
            mine->error_no = t->last_errno;
        }
    }
    mine->at = at;
    if (mine->st != AREA_OK)
        atomic_store(&s->next, s->count); /* nobody needs the rest. All shares before this one are taken, so the first one that goes wrong is always found */
    free(j);
}

/* Has the shares worked on, and puts the answers together. */
static void share_out(struct job *j, struct shares *s)
{
    const uint32_t room = SUMS_AT_ONCE / j->groups + 1u, most = room < HANDS ? room : HANDS, hands = s->count < most ? s->count : most;
    uint32_t wrong = UINT32_MAX;
    for (uint32_t i = 1u; i < hands; i++)
        s->hand[i].shape = s->hand[0].shape;
    parallel_answer(hands, lend_a_hand, s);
    for (uint32_t i = 0u; i < hands; i++) {
        struct hand *const one = &s->hand[i];
        if (one->st != AREA_OK && one->at < wrong) { /* the first one that went wrong says how */
            wrong = one->at;
            j->st = one->st;
            tilefile_clear_error();
            if (one->error[0] != '\0')
                tilefile_record_error(NULL, one->error, 0u, 0, one->error_no);
        }
        if (j->st == AREA_OK && one->sums.points != NULL)
            join_sums(&j->add.sums, &one->sums, NULL, j->groups);
        one->told.by_time = i == 0u && j->by_time ? 1u : 0u; /* it is one question */
        tilefile_explain_add(&one->told);
        free(one->sums.points);
    }
}
#endif

/* ---- Name by name: a place and a window of time are conditions there, too, on columns that only the tracks have */

static void add_condition(struct conditions *c, const struct column *column, const struct number_range *range, uint32_t n)
{
    const uint32_t first = c->n != 0u ? c->at[c->n - 1u].first + c->at[c->n - 1u].ranges : 0u;
    c->at[c->n].column = column;
    c->at[c->n].first = first;
    c->at[c->n++].ranges = n;
    for (uint32_t i = 0u; i < n; i++)
        c->range[first + i] = range[i];
}

/* The numbers from lo to hi, unless these are all. No point has a second with the number 0. */
static void within(struct conditions *c, const struct column *column, uint64_t lo, uint64_t hi)
{
    if (lo > hi)
        lo = hi = 0u;
    if (lo != 0u || hi < column->most)
        add_condition(c, column, &(struct number_range){(uint32_t)lo, (uint32_t)hi}, 1u);
}

/* The question's conditions as the tracks have them, but for the one on the names themselves. `in`: as the file has them; window: 1 if that of time counts. Returns 0, or -1: no
 * memory. */
static SELDOM int as_tracked(const struct measure *ask, const struct conditions *in, int window, const struct column *of_tracks, const struct column *of_file,
                             const struct column *who, struct conditions *out)
{
    const struct area_box *const box = ask->box != NULL ? ask->box : ask->poly != NULL ? &ask->poly->bounds : NULL;
    const uint64_t side = UINT64_C(1) << (32u - ask->zoom), first = (uint64_t)of_tracks[TRACK_SECOND].lowest - 1u, last = of_tracks[TRACK_SECOND].most;
    size_t ranges = 3u;
    for (uint32_t i = 0u; in != NULL && i < in->n; i++)
        ranges += in->at[i].ranges;
    if ((out->range = sys_malloc(ranges * sizeof *out->range)) == NULL)
        return -1;
    for (uint32_t i = 0u; in != NULL && i < in->n; i++) {
        const struct column *const c = in->at[i].column;
        if (c != who)
            add_condition(out, of_tracks + TRACK_VALUES + (c - of_file) - (c > who), in->range + in->at[i].first, in->at[i].ranges);
    }
    if (window)
        within(out, of_tracks + TRACK_SECOND, (int64_t)first < ask->t0 ? (uint64_t)ask->t0 - first : 0u, (int64_t)first < ask->t1 ? (uint64_t)ask->t1 - first < last ? (uint64_t)ask->t1 - first : last : 0u);
    within(out, of_tracks + TRACK_X, box != NULL ? box->x0 : ask->x * side, box != NULL ? box->x1 : ask->x * side + side - 1u);
    within(out, of_tracks + TRACK_Y, box != NULL ? box->y0 : ask->y * side, box != NULL ? box->y1 : ask->y * side + side - 1u);
    return 0;
}

/* Which of the names are asked for: n ranges of their numbers. */
static const struct number_range *names_asked(const struct conditions *where, const struct column *who, struct number_range *all, uint32_t *n)
{
    *all = (struct number_range){0u, who->names};
    *n = 1u;
    for (uint32_t i = 0u; where != NULL && i < where->n; i++) {
        if (where->at[i].column == who) {
            *n = where->at[i].ranges;
            return where->range + where->at[i].first;
        }
    }
    return all;
}

/* So many names they are, and nobody's points count as one. */
static uint64_t how_many(const struct conditions *where, const struct column *who)
{
    struct number_range all;
    uint32_t n;
    uint64_t names = 0u;
    const struct number_range *const range = names_asked(where, who, &all, &n);
    for (uint32_t i = 0u; i < n; i++)
        names += (range[i].hi < who->names ? range[i].hi : who->names) + UINT64_C(1) - range[i].lo;
    return names;
}

/* The points of the names that count: an interval for each range of their numbers, or with `each` one for each name. Returns them (or NULL), *points: how many they are, and in *st
 * what is wrong. */
static SELDOM struct wm_interval *find_names(const struct tilefile *tf, const struct conditions *where, const struct column *who, int each, size_t *size,
                                             uint64_t *points, enum area_status *st)
{
    struct number_range all;
    uint64_t begin[TRACKS_BEGINS + 1u];
    uint32_t n, page = UINT32_MAX;
    const struct number_range *const range = names_asked(where, who, &all, &n);
    *size = each ? who->names + (size_t)1u : n;
    struct wm_interval *const iv = sys_calloc(*size + 1u, sizeof *iv);
    struct gpt2_cursor *const c = gpt2_cursor_acquire(tf->v2);
    if (iv == NULL || c == NULL)
        *st = AREA_NO_MEMORY;
    uint64_t last = *points = 0u; /* where the points of the one before end */
    for (uint32_t r = 0u; r < n; r++) {
        const uint32_t lo = range[r].lo, hi = range[r].hi < who->names ? range[r].hi : who->names;
        for (uint32_t k = lo; *st == AREA_OK && k <= hi; k = each || k == hi ? k + 1u : hi) {
            struct wm_interval *const one = iv + (each ? k : r);
            if (k / TRACKS_BEGINS != page && gpt2_track_begins(c, page = k / TRACKS_BEGINS, begin) != 0) {
                *st = area_gpt2_status(c);
                break;
            }
            if (each || k == lo)
                one->a = begin[k % TRACKS_BEGINS];
            if (!each && k != hi)
                continue;
            one->b = begin[k % TRACKS_BEGINS + 1u];
            if (one->a < last || one->b < one->a) { /* pages contradict each other */
                tilefile_record_error(NULL, "the tracks' names can't begin so", 0u, 0, 0);
                *st = AREA_DATA_ERROR;
                break;
            }
            *points += one->b - one->a;
            last = one->b;
        }
    }
    gpt2_cursor_release(c);
    return iv;
}

/* So many of the points in a place lie in the window, if it is the same part of them as of all. */
static uint64_t in_window(const struct job *j, uint64_t points)
{
    return j->in.active ? of_each(points, j->in.share) : points;
}

/* The piece in which the place's `want`-th point lies; `before` are the points before `at`. */
static const struct wm_interval *piece_with(const struct wm_interval *at, uint64_t want, uint64_t *before)
{
    for (; *before + (at->b - at->a) <= want; at++)
        *before += at->b - at->a;
    return at;
}

/* Of the place's points the window may have a much larger share than of the file's, or a much smaller one. So they are counted in up to `looks` of its pieces; the larger one is, the more
 * likely it's chosen. */
static SELDOM void look_at_times(struct job *j, const struct wm_interval *at, uint64_t points, uint64_t looks)
{
    struct wm_cursor *const w = wm_cursor_acquire(j->index);
    const struct wm_interval *last = NULL;
    uint64_t before = 0u, now = 0u;
    double sum = 0.0;
    int rc = w == NULL;
    for (uint64_t i = 0u; i < looks && rc == 0; i++) {
        at = piece_with(at, points / looks * i + points / looks / 2u, &before);
        if (at != last)
            rc = spend(j, TIMES_LOOK * VALUES_BLOCK / NUMBERS_NS) != 0 || wm_range_count(w, at->a, at->b, j->in.lo, j->in.hi, &now) != 0;
        last = at;
        sum += many(now) / many(at->b - at->a);
    }
    wm_cursor_release(w);
    if (rc == 0)
        j->in.share = sum / many(looks);
    else
        tilefile_clear_error(); /* whoever needs the index will find out */
}

/* So many groups of 64 hold a place's points in the order of time. By place its border runs through `cut` groups; but a step has only a part of the points, and then it runs through fewer:
 * about as the root of the number of points. */
static uint64_t frames_by_time(const struct job *j, uint64_t count, uint64_t now, uint64_t steps, uint64_t cut)
{
    const uint64_t all = in_window(j, count) / VALUES_FRAME + 1u, each = of_each(cut, sqrt(many(steps) * (j->in.active ? j->in.share : 1.0)));
    return least(now / VALUES_FRAME + least(each > steps ? each : steps, now), all);
}

/* About so many pairs of a name and a span of time there are among `now` points in the window, if a name has `each` at any time. */
static uint64_t names_and_spans(const struct job *j, uint64_t each, uint64_t now)
{
    const uint64_t spans = least(j->groups, j->steps * j->time->t_step / j->ask->every + 2u);
    return least((now / (in_window(j, each) + 1u) + 1u) * spans, now);
}

/* Of the names that points are added up by, or that are counted, those that there are more of; or NULL */
static const struct column *who_matters(const struct job *j)
{
    return j->seen != 0u && (j->add.by == NULL || j->add.of->names > j->add.by->names) ? j->add.of : j->add.by;
}

/* What it takes to add up the points that count: of `points` that meet the conditions those in the window. They lie in parts of so many blocks and in so many groups of 64, and to see
 * which ones count so many numbers are looked at for each of these. */
static uint64_t adding_cost(const struct job *j, int by_time, uint64_t count, uint64_t parts, uint64_t frames, uint64_t points, double looks)
{
    const struct conditions *const where = j->add.where;
    const struct column *const of = j->add.of, *const by = j->add.by, *const who = who_matters(j);
    const uint64_t now = in_window(j, points), each = who == NULL ? count : count / (who->names + UINT64_C(1)); /* of a name's points */
    const int spans = j->ask->every != 0u, alone = spans && !by_time; /* each point's own time says where it goes */
    const uint32_t adds = (of != NULL ? 1u : 0u) + (by != NULL ? 1u : 0u);
    uint64_t pieces = alone ? now : of_each(frames, j->mixed[by_time]), again = 0u, pairs = 0u, different = UINT64_MAX;
    if (j->seen != 0u && j->groups > 1u && spans) {
        pairs = names_and_spans(j, each, now);
        again = alone ? now : pairs;
    } else if (j->seen != 0u && by_time && by == NULL && j->groups > 1u) {
        /* A pixel and a name are kept as a pair if the name was somewhere else in between: that is about every second time. */
        again = pairs = least(pieces, now) / 2u;
        different = of_each(points / VALUES_FRAME + 1u, j->mixed[BY_PLACE]);
    }
    const uint64_t ns = (parts * CUT_NS + frames * COLUMN_NS) * ((where != NULL ? where->n : 0u) + adds) + of_each(frames, looks) / NUMBERS_NS + again * PAIR_NS;
    return ns + least(pieces, now) * PIECE_NS * adds + (pairs > PAIRS_AT_ONCE ? least(pairs, different) * MANY_NS : 0u);
}

/* What it takes to go through `points` points of some names, one name after the other, if a part of their blocks tells this; of those that meet the conditions so many lie in the
 * place. */
static SELDOM uint64_t tracks_cost(const struct job *j, const struct tilefile *tf, uint32_t columns, uint64_t names, uint64_t points, const struct part *part, uint64_t now)
{
    const struct measure *const ask = j->ask;
    const uint64_t read = of_each(points, part->some), sides = ask->poly != NULL ? ask->poly->n : 0u;
    const uint32_t adds = (j->add.of != NULL ? 1u : 0u) + (j->add.by != NULL ? 1u : 0u);
    return (points / VALUES_BLOCK + 1u) * (columns + adds) * PAGE_NS + of_each(points, part->looks * (gpt2_kept(tf->v2, GPT2_TRACKS) ? KEPT_NS : AFRESH_NS)) +
           read * ((ask->every != 0u ? ITS_SECOND_NS : 0u) + (ask->box == NULL ? ITS_PLACE_NS + 2u * sides : 0u)) + read / VALUES_FRAME * adds * 2u * COLUMN_NS +
           (ask->every != 0u && adds != 0u ? names_and_spans(j, points / (names + 1u), now) * STRETCH_NS : 0u);
}

/* What can be expected of tracks before anybody has looked into them, if so many of their `points` points lie in the place, at any time. Those of a name that are also in the window
 * follow each other. The blocks where they lie have to be looked at, and one of 16 others: their pages don't tell that there are none. */
static SELDOM struct part expect(const struct job *j, double looks, uint64_t names, uint64_t points, uint64_t place)
{
    const uint64_t now = in_window(j, place), stretches = place / (points / (names + 1u) + 1u) + now / STRETCH + 1u;
    const uint64_t read = now + stretches * VALUES_FRAME, blocks = now + stretches * VALUES_BLOCK;
    const double all = many(points + 1u);
    return (struct part){many(now) / all, many(read < place ? read : place) / all, looks * (many(blocks < points ? blocks : points) / all + 1.0 / 16.0), 0.0};
}

static APART SELDOM enum area_status one_file(struct job *j, const struct tilefile *tf, struct area_poly_limits *lim)
{
    const struct measure *const ask = j->ask;
    struct shares s = {.j = j, .tf = tf, .hand[0].shape.poly = ask->poly};
    const struct gpt2_box sides = area_sides(ask->box != NULL ? ask->box : ask->poly != NULL ? &ask->poly->bounds : &(struct area_box){0});
    s.where = (struct gpt2_where){.box = ask->box != NULL || ask->poly != NULL ? &sides : NULL, .shape = ask->poly != NULL ? area_shape_square : NULL, .ctx = &s.hand[0].shape,
                                  .ns = ask->poly != NULL ? SHAPE_NS + ask->poly->n : 0u, .zoom = ask->zoom, .x = ask->x, .y = ask->y};
    int spans = 0; /* 1 if the time index might do it alone, and in the end if it does */
    uint64_t points = 0u, ns = UINT64_MAX, find = 0u, takes = UINT64_MAX, most = UINT64_MAX; /* `most` shares */
    const int way = gpt2_way_for_test();
    j->timed = j->by_time = j->by_track = j->by_name = j->named = j->paid = 0;
    j->each = 0u;
    j->look.order = BY_PLACE; /* for a sample */
    const struct column *const mixed = who_matters(j);
    j->mixed[BY_PLACE] = j->mixed[BY_TIME] = 1.0 / 3.0; /* of 64, or of all names: a guess, until somebody has looked. The fewer points a name has, the fewer neighbors have the same one */
    if (mixed != NULL) {
        const uint64_t names = mixed->names + UINT64_C(1);
        const double part = (1.0 + FEW_POINTS / many(tf->header.count / names + 1u)) / 3.0;
        j->mixed[BY_PLACE] = j->mixed[BY_TIME] = many(least(names, VALUES_FRAME)) * (part < 1.0 ? part : 1.0);
    }
    j->steps = 0u;
    struct wm_interval group[GPT2_CHOSEN]; /* of 64 points whose names are looked at: first in the order of times, */
    uint64_t timely = 0u;                  /* if there are so many points in the window */
    j->in = (struct wm_time_filter){0};
    j->left = j->noted = j->pot->most - atomic_load(&j->pot->used);
    j->from = 0u;
    j->to = UINT64_MAX;
    if (ask->has_time || ask->every != 0u) {
        j->index = tilefile_wm(tf);
        j->time = wm_get_params(j->index);
        if (wm_make_filter(j->time, ask->has_time ? ask->t0 : INT64_MIN, ask->has_time ? ask->t1 : INT64_MAX, &j->in) != 0)
            return AREA_DATA_ERROR;
        if (j->in.empty)
            return AREA_OK;
        j->timed = j->in.active || ask->every != 0u;
        j->steps = j->in.hi - j->in.lo + UINT64_C(1);
    }

    struct wm_interval *iv = NULL, *track = NULL, all = {0u, tf->header.count}; /* or the tile's points */
    const struct column *who = NULL;
    const struct values *const tracks = (way == 0 || way == 3) && (!j->timed || j->time->seconds) ? gpt2_tracks(tf->v2, &who) : NULL;
    const struct conditions *const where = j->add.where;
    struct conditions tracked = {0};
    size_t names = 0u;    /* in so many pieces of the tracks they stand, and their points: */
    uint64_t theirs = 0u, each = 0u, begins = 0u; /* so many names they are, and what it takes to begin with each */
    if (tracks != NULL) {
        if (as_tracked(ask, where, j->in.active, tracks->columns.c, gpt2_values(tf->v2)->columns.c, who, &tracked) != 0)
            j->st = AREA_NO_MEMORY;
        else
            track = find_names(tf, where, who, 0, &names, &theirs, &j->st);
        each = how_many(where, who);
        begins = j->add.by == who || j->add.of == who ? each * NAME_NS : 0u;
        j->each = (ask->every != 0u ? SECOND_NS : 0u) + (ask->box == NULL ? XY_NS : 0u);
        takes = begins + tracks_cost(j, tf, tracked.n, each, theirs, &(struct part){1.0, 1.0, all_looks(&tracked), 0.0}, theirs); /* at most */
        j->by_track = way == 3;
    }
    if (j->st == AREA_OK && !j->by_track && (j->timed || tracks != NULL)) {
        ns = gpt2_time_order_cost(tf->v2, &j->in, &s.where, &points, &find); /* how many points the place has at most is told in any case */
        ns = j->timed && whole_steps(j) ? ns : UINT64_MAX;
        if (ns != UINT64_MAX && gpt2_kept(tf->v2, GPT2_TIME_ORDER))
            ns /= 2u; /* that was as if nobody had asked before */
        j->by_track = takes <= find; /* faster than only to look for the places */
        const uint64_t inside = j->timed ? gpt2_chosen_points(tf->v2, &j->in, group, &j->steps) : UINT64_MAX;
        timely = ns != UINT64_MAX ? inside : 0u;
        if (inside != UINT64_MAX)
            j->in.share = many(inside) / many(tf->header.count);
    }

    struct area_poly_limits left = *lim;
    if (j->st == AREA_OK && !j->by_track) {
        const uint64_t at_most = points, count = tf->header.count; /* in the place, or in a polygon's bounds, at any time; if nobody looks for them */
        const uint64_t few = in_window(j, points), guess = find / PLACE_NS_BLOCK + 1u; /* so many pieces there may be: about one where the place's edge cuts a block */
        const uint64_t steps = j->steps, parts = least(steps, few); /* in the order of times each step begins with a new block */
        const double its_looks = all_looks(where), track_looks = all_looks(&tracked);
        struct part part = {1.0, 1.0, its_looks, its_looks * VALUES_FRAME};
        uint64_t by_time = ns == UINT64_MAX ? ns : ns + ns / 8u + adding_cost(j, 1, count, parts, frames_by_time(j, count, few, steps, guess), points, part.of_64);
        int known = ns == UINT64_MAX || (way != 2 && (s.where.box == NULL || by_time > times_cost(j, points, 0u) + adding_cost(j, 0, count, 0u, points / VALUES_FRAME, points, 0.0))); /* where the place's points
         * are. Else by time is faster, unless only few of them count */
#ifndef GPSTILES_WASM
        spans = ask->every != 0u && where == NULL && ask->of == NULL && way == 0 && (known || ns > find);
#endif
        known |= spans || (way != 2 && by_time / 2u > find);
        const uint64_t intervals = ask->most == UINT64_MAX ? UINT32_MAX : (uint64_t)INTERVALS_MOST * (ask->effort > 1u ? ask->effort : 1u);
        s.n = 0u;
        if (known && ask->box != NULL) {
            j->st = (enum area_status)area_box_rows(tf, ask->box, intervals < UINT32_MAX ? (size_t)intervals : UINT32_MAX, &iv, &s.n);
        } else if (known && ask->poly != NULL) {
            uint32_t found = 0u;
            const char *text = NULL;
            j->st = area_poly_walk_budget(tf, ask->poly, &left, &iv, &found, &text);
            s.n = found;
        }
        if (j->st == AREA_LIMIT && (ns != UINT64_MAX || tracks != NULL)) { /* too many places, but not if the points are found by time or name by name */
            j->st = AREA_OK;
            known = 0;
        }
        const int tile = s.where.box == NULL;
        s.iv = iv;
        if (!known || tile) {
            s.iv = &all;
            s.n = 1u;
        }
        struct values_ask ask_tracks = {.order = BY_TRACK, .where = tracked.n != 0u ? &tracked : NULL, .left = &j->left};
        j->look.left = &j->left;
        const int choose = (known != 0) + (ns != UINT64_MAX) + (tracks != NULL) > 1; /* there is something to choose */
        if (j->st == AREA_OK && (tile || where != NULL || tracks != NULL || choose)) {
            if ((j->look.c = ask_tracks.c = gpt2_cursor_acquire(tf->v2)) == NULL)
                j->st = AREA_NO_MEMORY;
            else if (tile && gpt2_tile_range(j->look.c, ask->zoom, ask->x, ask->y, &all.a, &all.b) != 0)
                j->st = area_gpt2_status(j->look.c);
        }
        points = 0u;
        uint64_t cut = 0u, last = UINT64_MAX; /* so many groups of 64 hold the ends of its pieces */
        for (size_t i = 0u; i < s.n; i++) {
            const uint64_t from = s.iv[i].a / VALUES_FRAME, to = (s.iv[i].b - 1u) / VALUES_FRAME;
            cut += (from != last ? 1u : 0u) + (to != from ? 1u : 0u);
            last = to;
            points += s.iv[i].b - s.iv[i].a;
        }
        /* So much it takes at most in the fastest way, as far as is known without a look at the values. */
        const uint64_t at_most_ns = least(by_time, least(takes, known ? (j->timed ? times_cost(j, points, s.n) : 0u) + adding_cost(j, 0, count, 0u, points / VALUES_FRAME + 1u, points, part.of_64) : UINT64_MAX));
        if (j->st == AREA_OK && known && j->in.active && points > PIECES_AT_ONCE && (choose || !FAR_AWAY)) /* (it's also what reading the times is paid by) */
            look_at_times(j, s.iv, points, samples(points, TIMES_LOOK, at_most_ns, GPT2_CHOSEN));
        if (j->st == AREA_OK && where != NULL && points != 0u && choose)
            part = let_through(j, &j->look, s.iv, s.n, points, samples(points, its_looks, at_most_ns, SAMPLES), &part, VALUES_FRAME);
        values_done(&j->look);
        const uint64_t turns = mixed != NULL && choose ? samples(points, 8.0, at_most_ns, SAMPLES_OF_NAMES) : 0u;
        if (j->st == AREA_OK && timely != 0u && turns > 1u)
            look_at_names(j, tf, BY_TIME, group, turns);
        if (j->st == AREA_OK && known && turns > 1u) {
            uint64_t before = 0u;
            const struct wm_interval *at = s.iv;
            for (uint64_t i = 0u; i < turns; i++) { /* and then by place */
                const uint64_t want = points / turns * i + points / turns / 2u;
                at = piece_with(at, want, &before);
                group[i].a = (at->a + (want - before)) / VALUES_FRAME * VALUES_FRAME;
                group[i].b = least(group[i].a + VALUES_FRAME, count);
            }
            look_at_names(j, tf, BY_PLACE, group, turns);
        }
        points = known ? points : at_most;
        const uint64_t some = of_each(points, part.some), pass = of_each(points, part.pass);
        const uint64_t blocks = points / VALUES_BLOCK + 1u, ends = s.n * 2u < blocks ? s.n * 2u : blocks;
        const uint64_t times = known && j->timed ? times_cost(j, some, s.n) : 0u;
        const double looks = part.of_64;
        uint64_t alone = UINT64_MAX, by_track = UINT64_MAX;
        takes = known ? times + adding_cost(j, 0, count, ends, points / VALUES_FRAME + 1u, pass, j->timed ? 2.0 * looks : looks) : UINT64_MAX;
        if (ns != UINT64_MAX)
            by_time = ns + ns / 8u + adding_cost(j, 1, count, parts, frames_by_time(j, count, known ? in_window(j, points) : few, steps, known ? cut : guess), pass, looks);
#ifndef GPSTILES_WASM
        if (spans && known && j->st == AREA_OK)
            alone = wm_walk_ns(j->index, &j->in, j->begin, ask->every, points, s.n, points, wm_walks(iv, s.n, j->groups + (size_t)1u));
#endif
        const uint64_t other = takes < by_time ? takes : by_time, best = alone < other ? alone : other;
        if (tracks != NULL && j->st == AREA_OK) {
            const double inside = ask->poly != NULL && at_most != 0u ? many(points) / many(at_most) : 1.0; /* all points in a polygon's bounds are looked at, not only its own */
            part = expect(j, track_looks, each, theirs, of_each(ask->poly != NULL ? at_most : points, part.pass));
            by_track = begins + tracks_cost(j, tf, tracked.n, each, theirs, &part, of_each(theirs, part.pass * inside));
            if (by_track / UNSURE < best) { /* they might be faster */
                const double known_some = known && where == NULL ? many(in_window(j, points)) / many(theirs + 1u) : 0.0;
                part = let_through(j, &ask_tracks, track, names, theirs, samples(theirs, track_looks, least(best, by_track), SAMPLES_OF_TRACKS), &part, EXPECTED * VALUES_BLOCK);
                part.some = part.some > known_some ? part.some : known_some; /* these blocks may have missed a place where many points are known to be */
                by_track = begins + tracks_cost(j, tf, tracked.n, each, theirs, &part, of_each(theirs, part.pass * inside));
                values_done(&ask_tracks);
            }
        }
        gpt2_cursor_release(j->look.c);
        j->look.c = NULL;
        spans = alone != UINT64_MAX && alone == best && best <= by_track;
        j->by_track = by_track < best;
        j->by_time = !spans && !j->by_track && by_time != UINT64_MAX && by_time == best;
        takes = j->by_track ? by_track : best;
        if (spans && j->st == AREA_OK)
            (void)spend(j, alone);
        j->paid = !j->by_track && j->timed && !j->by_time && !spans && where == NULL && s.where.box != NULL; /* better refused now than after a second */
        const uint64_t lost = (j->by_time || j->by_track) && ask->poly != NULL ? (lim->max_geom_ops - left.max_geom_ops) * SIDE : 0u; /* the search for places */
        if (j->st == AREA_OK)
            (void)spend(j, lost / NUMBERS_NS + (j->paid ? times : 0u));
        if (times != 0u && !j->by_track && !j->by_time)
            most = some / TIMES_AT_ONCE; /* with fewer points at once each one would cost more */
    }
    if (j->st == AREA_OK && j->by_track) {
        const struct column *const of = gpt2_values(tf->v2)->columns.c, *const its = tracks->columns.c + TRACK_VALUES;
        tilefile_explain_inc_by_track();
        (void)spend(j, begins);
        j->timed = j->by_time = 0;
        j->by_name = j->add.by == who;
        j->named = j->add.of == who;
        j->seen = j->named ? j->groups : j->seen;
        free(iv);
        s.iv = iv = find_names(tf, where, who, j->by_name || j->named, &s.n, &points, &j->st);
        j->add.where = j->look.where = tracked.n != 0u ? &tracked : NULL;
        j->add.of = j->add.of != NULL && !j->named ? its + (j->add.of - of) - (j->add.of > who) : NULL;
        j->add.by = j->add.by != NULL && !j->by_name ? its + (j->add.by - of) - (j->add.by > who) : NULL;
    }
    j->direct = j->alone && (j->by_track ? j->named : s.where.box == NULL && !j->by_time);
#ifdef GPSTILES_WASM
    (void)takes; /* it has only one thread */
    (void)most;
#else
    uint64_t shares = takes / SHARE_NS;
    shares = shares < most ? shares : most;
    if (shares_for_test != 0u)
        shares = shares_for_test;
    if (j->st != AREA_OK) {
        /* that's it */
    } else if (spans) {
        count_spans(j, iv, s.n, takes);
    } else if (shares > 1u) {
        s.points = points;
        s.count = shares < SHARES ? (uint32_t)shares : SHARES;
        share_out(j, &s);
    } else
#endif
    if (j->st == AREA_OK) {
        if (j->seen != 0u && (j->add.seen = sys_calloc(j->seen, sizeof *j->add.seen)) == NULL)
            j->st = AREA_NO_MEMORY;
        else
            walk(j, &s, 0u, &s.hand[0].shape);
        free(j->add.seen);
        j->add.seen = NULL;
    }
    if (!j->by_time && !j->by_track)
        *lim = left;
    conditions_free(&tracked);
    free(track);
    free(iv);
    return j->st;
}

/* ---- One file or many */

const struct columns *measure_columns(const struct tilefile *tf, const struct manifest *m)
{
    if (m != NULL)
        return m->columns.n != 0u ? &m->columns : NULL;
    const struct values *const vs = tf->format == TILEFILE_FORMAT_V2 ? gpt2_values(tf->v2) : NULL;
    return vs != NULL ? &vs->columns : NULL;
}

SELDOM const struct column *measure_tracks(const struct tilefile *tf, const struct manifest *m, uint64_t *bytes)
{
    const struct columns *const all = measure_columns(tf, m);
    const struct column *by = NULL, *who;
    *bytes = 0u;
    for (uint32_t i = 0u; all != NULL && i < (m != NULL ? m->seg_count : 1u); i++) {
        const struct gpt2_file *const g = (m != NULL ? &m->segs[i].tf : tf)->v2;
        who = gpt2_tracks(g, &who) != NULL ? all->c + (who - gpt2_values(g)->columns.c) : NULL;
        by = i == 0u || by == who ? who : NULL;
        *bytes += gpt2_section_bytes(g, GPT2_TRACKS);
    }
    return by;
}

void measured_free(struct measured *a)
{
    free(a->sums.points);
    a->sums.points = NULL;
}

int measure_points(const struct tilefile *tf, const struct manifest *m, const struct measure *ask, uint64_t *points, char *why, size_t size)
{
    if (ask->where != NULL) {
        struct measured all;
        const int rc = measure(tf, m, ask, &all, why, size);
        if (rc == AREA_OK) {
            *points = all.sums.points[0];
            measured_free(&all);
        }
        return rc;
    }
    *points = 0u;
    if (ask->has_time && ask->t0 > ask->t1) /* no time at all, so no points (nor files, see files_to_ask()) */
        return AREA_OK;
    if (ask->box != NULL)
        return m != NULL       ? manifest_area_count(m, ask->box, ask->has_time, ask->t0, ask->t1, points)
               : ask->has_time ? area_count_checked_time(tf, ask->box, ask->t0, ask->t1, points, NULL)
                               : area_count_checked(tf, ask->box, points, NULL);
    const struct area_poly_request request = {.has_time = ask->has_time, .t0 = ask->t0, .t1 = ask->t1, .effort = ask->effort};
    struct area_poly_result result = {0};
    const char *reason = NULL;
    const enum area_status status =
        m != NULL ? manifest_poly_query_limits(m, ask->poly, &request, NULL, &result, &reason) : area_poly_query_limits(tf, ask->poly, &request, NULL, &result, &reason);
    *points = result.total;
    (void)say(why, size, "%s", reason != NULL ? reason : "invalid polygon");
    return status;
}

/* One file, or segment `seg` of the manifest, whose columns are `its`; all segments together have `all`. */
static enum area_status ask_one(struct job *j, const struct tilefile *tf, const struct manifest *m, uint32_t seg, const struct columns *all, struct measured *out, struct area_poly_limits *lim)
{
    const struct columns *const its = measure_columns(tf, NULL);
    const uint32_t *const to = m != NULL && out->by != NULL ? m->names[seg].to[out->by - all->c] : NULL;
    const size_t groups = out->by != NULL ? (size_t)its->c[out->by - all->c].names + 1u : 0u;
    struct conditions where = {0};
    struct values_sums mine = {0};
    const char *unknown;
    char why[8];
    enum area_status st = AREA_NO_MEMORY;
    j->add.where = j->look.where = j->ask->where != NULL ? &where : NULL;
    j->add.of = out->of != NULL ? &its->c[out->of - all->c] : NULL;
    j->add.by = out->by != NULL ? &its->c[out->by - all->c] : NULL;
    const int names = out->of != NULL && out->of->category;
    j->seen = names ? j->add.of->names + (size_t)1u : 0u;
    j->to_group = to;
    j->to_name = m != NULL && names ? m->names[seg].to[out->of - all->c] : NULL;
    if ((j->ask->where == NULL || conditions_read(its, j->ask->where, &where, &unknown, why, sizeof why) == 0) && (to == NULL || make_sums(&mine, j->groups, out->of != NULL) == 0)) {
        j->add.sums = to != NULL ? mine : out->sums;
        st = one_file(j, tf, lim);
        if (st == AREA_OK && to != NULL)
            join_sums(&out->sums, &mine, to, groups);
    }
    free(mine.points);
    conditions_free(&where);
    return st;
}

/* What the question's names mean here. With `needed` the points must have values, whatever is asked. */
static SELDOM int find_columns(const struct columns *cs, int needed, const struct measure *ask, struct measured *out, char *why, size_t size)
{
    struct conditions where = {0};
    const char *unknown = NULL;
    char shown[COLUMN_SHOWN];
    if (cs == NULL && (needed || ask->where != NULL || ask->of != NULL || ask->by != NULL))
        return say(why, size, MEASURE_NO_VALUES);
    if ((ask->by != NULL) + (ask->every != 0u) + (ask->box == NULL && ask->poly == NULL) > 1)
        return say(why, size, MEASURE_ONE_KIND);
    out->of = ask->of != NULL ? columns_named(cs, ask->of, strlen(ask->of)) : NULL;
    out->by = ask->by != NULL ? columns_named(cs, ask->by, strlen(ask->by)) : NULL;
    if (ask->of != NULL && out->of == NULL)
        return say(why, size, "of: the points have no column '%s'", column_shown(ask->of, strlen(ask->of), shown));
    if (ask->by != NULL && (out->by == NULL || !out->by->category))
        return say(why, size, "by: the points have no column of names '%s'", column_shown(ask->by, strlen(ask->by), shown));
    const int rc = ask->where != NULL ? conditions_read(cs, ask->where, &where, &unknown, why, size) : 0;
    conditions_free(&where);
    if (rc == 0 && unknown != NULL)
        return say(why, size, "where: no point has the name '%s'", column_shown(unknown, strcspn(unknown, ",;"), shown));
    return rc == 0 ? AREA_OK : rc == -2 ? AREA_NO_MEMORY : MEASURE_WRONG;
}

static void say_limit(int times, char *why, size_t size)
{
    (void)say(why, size, "that is too much work for one question: ask for a smaller area%s", times ? " or a shorter time, or build the file with --by-time" : "");
}

static int too_many_names(char *why, size_t size)
{
    (void)say(why, size, "that is too much work for one question: ask for fewer names");
    return AREA_LIMIT;
}

int measure_check(const struct tilefile *tf, const struct manifest *m, const struct measure *ask, char *why, size_t size)
{
    struct measured none;
    return find_columns(measure_columns(tf, m), 0, ask, &none, why, size);
}

/* The files that have points in the question's window: file 0 is a dataset's only one. */
static uint32_t files_to_ask(const struct manifest *m, const struct measure *ask, uint32_t files[MANIFEST_MAX_FILES])
{
    files[0] = 0u;
    if (ask->has_time && ask->t0 > ask->t1)
        return 0u;
    return m != NULL ? manifest_files_to_ask(m, 1, ask->has_time, ask->t0, ask->t1, files) : 1u;
}

/* What a question about a polygon may cost, for n files together. Returns AREA_OK or AREA_LIMIT. */
static int make_limits(const struct measure *ask, uint32_t n, struct area_poly_limits *lim)
{
    area_poly_default_limits(lim);
    area_poly_grow_limits(lim, n, ask->effort);
    return ask->poly != NULL && area_poly_charge_shape(ask->poly, &lim->max_geom_ops) != 0 ? AREA_LIMIT : AREA_OK;
}

struct all_files {
    struct listing_file f[MANIFEST_MAX_FILES];
    struct conditions where[MANIFEST_MAX_FILES];
};

/* Which points of this file are to be listed. `seg` is its number in the manifest. */
static APART int make_ready(const struct measure *ask, const struct tilefile *tf, const struct manifest *m, uint32_t seg, struct area_poly_limits *lim, struct listing_file *f, struct conditions *where)
{
    const char *unknown, *text;
    char why[8];
    int st = AREA_OK;
    f->tf = tf;
    f->in.hi = UINT32_MAX;
    if (ask->has_time && wm_make_filter(wm_get_params(tilefile_wm(tf)), ask->t0, ask->t1, &f->in) != 0)
        return AREA_DATA_ERROR;
    if (f->in.empty)
        return AREA_OK;
    if (ask->box == NULL) {
        st = area_poly_walk_budget(tf, ask->poly, lim, &f->iv, &f->n, &text);
        f->in.empty = f->n == 0u;
    }
    if (st == AREA_OK && f->n != 0u && f->in.active) { /* asked for all intervals together this takes a small part of the time */
        struct wm_cursor *const c = wm_cursor_acquire(tilefile_wm(tf));
        f->counts = sys_malloc((size_t)f->n * sizeof *f->counts);
        if (c == NULL || f->counts == NULL)
            st = AREA_NO_MEMORY;
        else if (wm_window_count_many(c, f->iv, f->n, &f->in, f->counts) != 0)
            st = area_wm_status(c);
        wm_cursor_release(c);
    }
    if (st == AREA_OK && ask->where != NULL) {
        f->where = where;
        if (conditions_read(&gpt2_values(tf->v2)->columns, ask->where, where, &unknown, why, sizeof why) != 0)
            st = AREA_NO_MEMORY;
    }
    f->map = m != NULL && m->names != NULL ? &m->names[seg] : NULL;
    return st;
}

/* So many numbers may be looked at for it. */
static uint64_t most_work(const struct measure *ask)
{
    const uint64_t once = ask->most != 0u ? ask->most : MEASURE_MOST, times = ask->effort > 1u ? ask->effort : 1u;
    return once > UINT64_MAX / times ? UINT64_MAX : once * times;
}

/* ---- Rows name by name: all segments' points of one name, then those of the next one */

#define NO_NAME UINT32_MAX
#define AHEAD 262144u /* among so many points of tracks the next ones are looked for whose numbers can meet the conditions */

struct track_file {
    const struct tilefile *tf;
    const struct values *tracks;
    const struct column *who, *its; /* the names that they are put in order by; the file's own columns */
    const struct columns_map *map;  /* and their numbers among those of all files, or NULL */
    struct conditions in, where;    /* the question's, for the file's own columns; and for those of the tracks */
    struct values_ask skip, pass, when, place, rest;
    uint32_t next, page; /* the next name that is asked for and has points, or NO_NAME; and the page from which begin[] is */
    uint64_t begin[TRACKS_BEGINS + 1u];
};

struct track_walk {
    const struct measure *ask;
    const struct measure_list *list;
    struct area_shape shape;
    uint64_t left, each;  /* so many numbers may still be looked at, and that is what it takes for each point that is read */
    uint64_t rows, span;  /* so many are given away; the last one of this name lies in this span of time, */
    int any, over, stop;  /* if there was one. over: there are no more; stop: row() wants no more now */
    uint32_t files, file, name;
    uint64_t at, to, end; /* where the name's points in this file go on, up to where they may meet the conditions, and where they end; at first 0 */
    size_t i, n;          /* the next one of those in the arrays, and how many these are */
    uint64_t second[EACH], place[EACH], values[EACH];
    unsigned char pass[EACH];
    struct track_file f[];
};

/* Looks for the next name with points, `from` or a later one. Returns 0, or -1. */
static int next_name(struct track_file *t, uint32_t from)
{
    struct number_range all;
    uint32_t n;
    for (const struct number_range *r = names_asked(&t->in, t->who, &all, &n); n > 0u; r++, n--) {
        for (uint32_t k = from > r->lo ? from : r->lo; k <= r->hi && k <= t->who->names; k++) {
            if (k / TRACKS_BEGINS != t->page && gpt2_track_begins(t->skip.c, t->page = k / TRACKS_BEGINS, t->begin) != 0)
                return -1;
            if (t->begin[k % TRACKS_BEGINS] != t->begin[k % TRACKS_BEGINS + 1u]) {
                t->next = k;
                return 0;
            }
        }
    }
    t->next = NO_NAME;
    return 0;
}

static uint32_t name_of_all(const struct track_file *t)
{
    return t->map != NULL && t->next != NO_NAME ? t->map->to[t->who - t->its][t->next] : t->next;
}

/* Gives away the rows among the points in the arrays. */
static enum area_status some_rows(struct track_walk *w, const struct track_file *t)
{
    const struct measure *const ask = w->ask;
    const int64_t before = t->tracks->columns.c[TRACK_SECOND].lowest - 1, begin = ask->has_time && ask->t0 != INT64_MIN ? ask->t0 : 0;
    while (w->i < w->n && !w->over && !w->stop) {
        const size_t i = w->i++;
        struct area_row row = {.x = (uint32_t)(w->place[i] >> 32), .y = (uint32_t)w->place[i], .time = before + (int64_t)w->second[i], .values = w->values[i] | (uint64_t)t->next << t->who->shift};
        const uint64_t since = (uint64_t)row.time - (uint64_t)begin;
        if (t->where.n != 0u && w->pass[i] == 0u)
            continue;
        if (ask->poly != NULL && !area_shape_has(&w->shape, row.x, row.y)) {
            if (w->shape.too_much)
                return AREA_LIMIT;
            continue;
        }
        if (t->map != NULL && columns_translate(&gpt2_values(t->tf->v2)->columns, t->map, &row.values) != 0) {
            tilefile_record_error(NULL, "a point of the tracks has a value that is not there", 0u, 0, 0);
            return AREA_DATA_ERROR;
        }
        if (w->list->every != 0u) { /* the first one in each span */
            const uint64_t span = row.time >= begin ? since / w->list->every : ~(~since / w->list->every);
            if (w->any && span == w->span)
                continue;
            w->span = span;
            w->any = 1;
        }
        if (w->list->row != NULL && w->list->row(&row, w->list->ctx) != 0)
            w->stop = 1;
        else
            w->over = ++w->rows == w->list->limit;
    }
    return AREA_OK;
}

/* Reads the name's next points into the arrays: at most EACH, or none if those that come next can't meet the conditions. */
static enum area_status more_points(struct track_walk *w, struct track_file *t)
{
    const uint32_t rest = (1u << t->tracks->columns.n) - (1u << TRACK_VALUES); /* columns */
    if (w->at == w->to) {
        w->to = w->end - w->at < AHEAD ? w->end : w->at + AHEAD;
        if (t->where.n != 0u && values_next(&t->skip, w->at, w->to, &w->at, &w->to) != 0)
            return area_gpt2_status(t->skip.c);
    }
    const size_t n = w->to - w->at < EACH ? (size_t)(w->to - w->at) : EACH;
    if (n * w->each > w->left)
        return AREA_LIMIT;
    w->left -= n * w->each;
    w->i = 0u;
    w->n = n;
    if (n != 0u && ((t->where.n != 0u && values_pass(&t->pass, w->at, n, w->pass) != 0) || values_read(&t->when, 1u << TRACK_SECOND, w->at, n, w->second) != 0 ||
                    ((w->list->row != NULL || w->ask->poly != NULL) && values_read(&t->place, 1u << TRACK_X | 1u << TRACK_Y, w->at, n, w->place) != 0) ||
                    (w->list->values && rest != 0u && values_read(&t->rest, rest, w->at, n, w->values) != 0)))
        return area_gpt2_status(t->skip.c);
    w->at += n;
    return AREA_OK;
}

/* The next file with points of the name (a segment's points are all later than those of the segments before), or else the next name. */
static enum area_status next_points(struct track_walk *w)
{
    struct track_file *t = &w->f[w->file];
    if (w->end != 0u && next_name(t, t->next + 1u) != 0)
        return area_gpt2_status(t->skip.c);
    for (uint32_t i = w->files; i-- > 0u;)
        if (name_of_all(&w->f[i]) <= name_of_all(t)) /* of those with the same name the first one */
            t = &w->f[i];
    w->any = w->any && name_of_all(t) == w->name;
    w->name = name_of_all(t);
    w->file = (uint32_t)(t - w->f);
    w->over = w->name == NO_NAME;
    if (!w->over) {
        w->at = w->to = t->begin[t->next % TRACKS_BEGINS];
        w->end = t->begin[t->next % TRACKS_BEGINS + 1u];
    }
    return AREA_OK;
}

enum area_status measure_tracks_next(struct track_walk *w, int *over)
{
    w->stop = 0;
    const enum area_status st = w->over ? AREA_OK : w->i < w->n ? some_rows(w, &w->f[w->file]) : w->at < w->end ? more_points(w, &w->f[w->file]) : next_points(w);
    *over = w->over;
    return st;
}

/* Makes ready to read a file's tracks. Adds to *all how many points these names have, and to *most how many numbers may have to be looked at to see which of them meet the conditions:
 * each is loaded and compared with all ranges, twice, and so are the others in a block that is cut. */
static APART SELDOM enum area_status open_tracks(struct track_file *t, const struct measure *ask, uint64_t *left, uint64_t *all, uint64_t *most)
{
    const char *unknown;
    char why[8];
    size_t n;
    uint64_t points = 0u;
    enum area_status st = AREA_OK;
    struct gpt2_cursor *const c = gpt2_cursor_acquire(t->tf->v2);
    t->tracks = gpt2_tracks(t->tf->v2, &t->who);
    t->its = gpt2_values(t->tf->v2)->columns.c;
    t->skip = t->pass = t->when = t->place = t->rest = (struct values_ask){.c = c, .order = BY_TRACK};
    t->skip.where = t->pass.where = &t->where;
    t->skip.left = t->pass.left = left;
    t->page = UINT32_MAX;
    if (c == NULL || (ask->where != NULL && conditions_read(&gpt2_values(t->tf->v2)->columns, ask->where, &t->in, &unknown, why, sizeof why) != 0) ||
        as_tracked(ask, &t->in, ask->has_time, t->tracks->columns.c, t->its, t->who, &t->where) != 0)
        return AREA_NO_MEMORY;
    free(find_names(t->tf, &t->in, t->who, 0, &n, &points, &st));
    *all += points;
    for (uint32_t i = 0u; i < t->where.n; i++)
        *most += (points + n * UINT64_C(2) * VALUES_BLOCK) * (4u + UINT64_C(2) * t->where.at[i].ranges);
    return st != AREA_OK ? st : next_name(t, 0u) != 0 ? area_gpt2_status(c) : AREA_OK;
}

SELDOM void measure_tracks_end(struct track_walk *w)
{
    for (uint32_t i = 0u; w != NULL && i < w->files; i++) {
        struct track_file *const t = &w->f[i];
        struct values_ask *const each[] = {&t->skip, &t->pass, &t->when, &t->place, &t->rest};
        for (unsigned k = 0u; k < sizeof each / sizeof *each; k++)
            values_done(each[k]);
        conditions_free(&t->in);
        conditions_free(&t->where);
        gpt2_cursor_release(t->skip.c);
    }
    free(w);
}

SELDOM int measure_tracks_begin(const struct tilefile *tf, const struct manifest *m, const struct measure *ask, const struct measure_list *list, struct track_walk **out, uint64_t *points, char *why,
                         size_t size)
{
    struct measured names;
    uint32_t files[MANIFEST_MAX_FILES];
    uint64_t bytes, numbers = 0u;
    const uint32_t n = files_to_ask(m, ask, files);
    *out = NULL;
    *points = 0u;
    int st = find_columns(measure_columns(tf, m), 1, ask, &names, why, size);
    if (st != AREA_OK)
        return st;
    if (measure_tracks(tf, m, &bytes) == NULL)
        return say(why, size, "order: the points have no tracks: build the file with --tracks CATEGORY");
    struct track_walk *const w = sys_calloc(1u, sizeof *w + n * sizeof w->f[0]);
    if (w == NULL)
        return AREA_NO_MEMORY;
    const uint64_t most = most_work(ask);
    w->ask = ask;
    w->list = list;
    w->left = list->row == NULL ? most : UINT64_MAX; /* who has got a row can't be refused any more */
    w->each = NUMBERS_NS * ((list->every != 0u ? SECOND_NS : 0u) + (ask->poly != NULL ? XY_NS : 0u));
    w->shape = (struct area_shape){.poly = ask->poly, .geom_left = w->left / SIDE};
    w->over = list->limit == 0u || n == 0u;
    tilefile_explain_inc_by_track();
    for (; st == AREA_OK && w->files < n; w->files++) {
        struct track_file *const t = &w->f[w->files];
        t->tf = m != NULL ? &m->segs[files[w->files]].tf : tf;
        t->map = m != NULL && m->names != NULL ? &m->names[files[w->files]] : NULL;
        st = (int)open_tracks(t, ask, &w->left, points, &numbers);
    }
    if (st == AREA_OK && list->row != NULL && numbers + *points * w->each > most)
        st = too_many_names(why, size);
    if (st != AREA_OK)
        measure_tracks_end(w);
    else
        *out = w;
    return st;
}

SELDOM int measure_rows(const struct tilefile *tf, const struct manifest *m, const struct measure *ask, const struct measure_list *list, uint64_t *rows, char *why, size_t size)
{
    struct measured names;
    struct area_poly_limits lim;
    uint32_t files[MANIFEST_MAX_FILES];
    const uint32_t n = files_to_ask(m, ask, files);
    int st;
    *rows = 0u;
    if (list->tracks) {
        struct track_walk *w;
        uint64_t points;
        int over = 0;
        st = measure_tracks_begin(tf, m, ask, list, &w, &points, why, size);
        while (st == AREA_OK && !over && !w->stop)
            st = (int)measure_tracks_next(w, &over);
        if (st == AREA_LIMIT)
            (void)too_many_names(why, size);
        *rows = w != NULL ? w->rows : 0u;
        measure_tracks_end(w);
        return st;
    }
    st = find_columns(measure_columns(tf, m), list->values, ask, &names, why, size);
    struct all_files *const all = st == AREA_OK ? sys_calloc(1u, sizeof *all) : NULL;
    if (all == NULL)
        return st != AREA_OK ? st : AREA_NO_MEMORY;
    st = make_limits(ask, n, &lim);
    for (uint32_t i = 0u; st == AREA_OK && i < n; i++)
        st = make_ready(ask, m != NULL ? &m->segs[files[i]].tf : tf, m, files[i], &lim, &all->f[i], &all->where[i]);
    if (st == AREA_OK) {
        const struct listing l = {.files = all->f, .n = n, .box = ask->box != NULL ? ask->box : &ask->poly->bounds, .times = list->times, .values = list->values, .limit = list->limit,
                                  .row = list->row, .ctx = list->ctx};
        st = list_points(&l, rows);
    }
    for (uint32_t i = 0u; i < n; i++) {
        free(all->f[i].iv);
        free(all->f[i].counts);
        conditions_free(&all->where[i]);
    }
    free(all);
    if (st == AREA_LIMIT)
        say_limit(0, why, size);
    return st;
}

/* 1 if there can be points with these numbers: only a file that is wrong under right checksums leads to others. */
static int possible(const struct measured *a)
{
    const struct values_sums *const s = &a->sums;
    int good = 1;
    for (uint32_t g = 0u; a->of != NULL && !a->of->category && g < a->groups; g++) {
        const uint64_t with = s->with[g];
        good &= with == 0u || (s->most[g] <= column_most(a->of) && values_add_up(with, s->least[g], s->most[g], s->sum[g]));
    }
    return good;
}

SELDOM int measure(const struct tilefile *tf, const struct manifest *m, const struct measure *ask, struct measured *out, char *why, size_t size)
{
    const struct columns *const cs = measure_columns(tf, m);
    *out = (struct measured){.groups = ask->box == NULL && ask->poly == NULL ? GPT2_TILE_PIXELS : 1u};
    int st = find_columns(cs, m == NULL && tf->format != TILEFILE_FORMAT_V2, ask, out, why, size);
    if (st != AREA_OK)
        return st;
    if (m == NULL && !tilefile_has_time(tf) && (ask->has_time || ask->every != 0u))
        return say(why, size, "the points have no times");
    if (out->by != NULL)
        out->groups = out->by->names + 1u;
    if (ask->every > EVERY_MOST)
        return say(why, size, "every: more than %" PRIu64 " seconds", EVERY_MOST);
    if (ask->every != 0u) {
        int64_t first, last;
        if (m != NULL)
            manifest_time_limits(m, &first, &last);
        else
            tilefile_time_limits(tf, &first, &last);
        const uint64_t every = ask->every, back = first >= 0 ? (uint64_t)first % every : (every - (0u - (uint64_t)first) % every) % every;
        out->begin = ask->has_time && ask->t0 != INT64_MIN ? ask->t0 : first - (int64_t)back;
        last = ask->has_time && ask->t1 < last ? ask->t1 : last;
        const uint64_t spans = last >= out->begin ? ((uint64_t)last - (uint64_t)out->begin) / every : 0u;
        if (spans >= MEASURE_GROUPS)
            return say(why, size, "every: more than %u spans of time", MEASURE_GROUPS);
        out->groups = (uint32_t)spans + 1u;
    }

    uint32_t files[MANIFEST_MAX_FILES];
    const uint32_t n = files_to_ask(m, ask, files);
    struct area_poly_limits lim;
    struct pot pot = {.most = most_work(ask), .most_pairs = ask->most == UINT64_MAX ? UINT64_MAX : PAIRS_MOST * (ask->effort > 1u ? ask->effort : 1u), .lock = PTHREAD_MUTEX_INITIALIZER};
    struct job *const j = sys_malloc(sizeof *j);
    if (j == NULL || make_sums(&out->sums, out->groups, out->of != NULL) != 0)
        st = AREA_NO_MEMORY;
    else
        st = make_limits(ask, n, &lim);
    if (j != NULL) {
        memset(j, 0, offsetof(struct job, run));
        j->ask = ask;
        j->pot = &pot;
        j->begin = out->begin;
        j->groups = out->groups;
        j->alone = n == 1u;
    }
    for (uint32_t i = 0u; st == AREA_OK && i < n; i++) {
        const struct tilefile *const file = m != NULL ? &m->segs[files[i]].tf : tf;
        if (file->header.count != 0u)
            st = ask_one(j, file, m, files[i], cs, out, &lim);
    }
    if (st == AREA_OK) {
        settle(&pot.all); /* of all shares and segments */
        st = pot.all.n > pot.most_pairs ? AREA_LIMIT : AREA_OK;
    }
    for (size_t i = 0u; st == AREA_OK && i < pot.all.n; i++)
        out->sums.sum[pot.all.its[i] >> 32]++;
    free(pot.all.its);
    if (j != NULL)
        free(j->pairs.its);
    free(j);
    out->work = atomic_load(&pot.used);
    if (st == AREA_OK && !possible(out)) {
        tilefile_record_error(NULL, "the values add up to what no points can have", 0u, 0, 0);
        st = AREA_DATA_ERROR;
    }
    if (st == AREA_LIMIT)
        say_limit(ask->has_time || ask->every != 0u, why, size);
    if (st != AREA_OK)
        measured_free(out);
    return st;
}

/* ---- As text */

/* One of a group's numbers: how many points, how many of them have a value; the values' sum (or how many different names there are), average, the least and the largest one.
 * Returns its size, or 0: there is none. */
static APART size_t number_of(const struct measured *a, uint32_t g, unsigned what, char text[AVERAGE_TEXT])
{
    const struct values_sums *const s = &a->sums;
    const uint64_t with = what != 0u ? s->with[g] : 0u;
    if (what < 2u || a->of->category)
        return (size_t)snprintf(text, AVERAGE_TEXT, "%" PRIu64, what == 0u ? s->points[g] : what == 1u ? with : s->sum[g]);
    const uint64_t base = (uint64_t)(a->of->lowest - 1); /* so much larger than its number in the file is a value */
    const int64_t sum = (int64_t)(s->sum[g] + base * with);
    if (what == 2u)
        return decimal_text(sum, a->of->decimals, text);
    if (with == 0u)
        return 0u;
    if (what == 3u)
        return average_text(sum, with, a->of->decimals, text);
    return decimal_text((int64_t)(base + (what == 4u ? s->least[g] : s->most[g])), a->of->decimals, text);
}

SELDOM int measure_tile(const struct tilefile *tf, const struct manifest *m, const struct measure *ask, uint64_t *counts, uint64_t *points, struct measured *numbers, char *why, size_t size)
{
    *numbers = (struct measured){0};
    *points = 0u;
    if (ask->where != NULL || ask->of != NULL) {
        const int st = measure(tf, m, ask, numbers, why, size);
        for (uint32_t i = 0u; st == AREA_OK && i < numbers->groups; i++) {
            counts[i] = numbers->sums.points[i];
            if (numbers->of != NULL) { /* a value is stored as one more than it is above the lowest */
                counts[i] = numbers->sums.with[i];
                numbers->sums.sum[i] -= numbers->of->category ? 0u : counts[i];
            }
            *points += counts[i];
        }
        return st;
    }
    int rc = 0;
    if (m != NULL)
        rc = ask->has_time ? manifest_tile_counts_time(m, ask->zoom, ask->x, ask->y, ask->t0, ask->t1, counts, points)
                           : manifest_tile_counts(m, ask->zoom, ask->x, ask->y, counts, points);
    else if (ask->has_time)
        rc = tilefile_tile_counts_time(tf, ask->zoom, ask->x, ask->y, ask->t0, ask->t1, counts, points);
    else if (tf->format == TILEFILE_FORMAT_V2)
        rc = tilefile_tile_counts_v2(tf, ask->zoom, ask->x, ask->y, counts, points);
    else
        area_v1_tile_counts(tf, ask->zoom, ask->x, ask->y, counts, points);
    return rc == 0 ? AREA_OK : rc == -2 ? AREA_NO_MEMORY : rc == -4 ? AREA_IO_ERROR : AREA_DATA_ERROR;
}

SELDOM int measure_answer(const struct tilefile *tf, const struct manifest *m, const char *id, const struct measure *ask, int csv, struct text *out, char *why, size_t size)
{
    static const char words[2][6][12] = {{"points", "with_value", "sum", "avg", "least", "most"}, {"points", "with_value", "different"}};
    struct measured a;
    char text[AVERAGE_TEXT];
    size_t n = 0u;
    const int rc = measure(tf, m, ask, &a, why, size);
    if (rc != AREA_OK)
        return rc;
    uint32_t there = 0u, shown = a.groups;
    uint64_t *order = NULL;
    for (uint32_t i = 0u; a.by != NULL && i < a.groups; i++)
        there += a.sums.points[i] != 0u;
    if (ask->largest != 0u) { /* so many points less than any group can have, and its turn */
        if ((order = sys_malloc(((size_t)there + 1u) * 2u * sizeof *order)) == NULL) {
            measured_free(&a);
            return AREA_NO_MEMORY;
        }
        shown = 0u;
        for (uint32_t i = 0u; i + 1u < a.groups; i++) {
            order[2u * shown] = ~(a.of != NULL ? a.sums.with : a.sums.points)[i + 1u];
            order[2u * shown + 1u] = i;
            shown += a.sums.points[i + 1u] != 0u;
        }
        radix_sort_records(order, shown, 2u, 1u);
        shown = shown < ask->largest ? shown : ask->largest;
        order[2u * shown++ + 1u] = a.groups - 1u; /* the points without a name take nobody's place */
    } else if (there > MEASURE_GROUPS && ask->most != UINT64_MAX) {
        measured_free(&a);
        (void)say(why, size, "by: more than %u names: pass limit=1000 for the 1000 with the most points", MEASURE_GROUPS);
        return AREA_LIMIT;
    }
    const unsigned names = a.of != NULL && a.of->category ? 1u : 0u, numbers = a.of == NULL ? 1u : a.of->category ? 3u : 6u;
    const char *const key = a.by != NULL ? "name" : ask->every != 0u ? "start" : NULL;
    if (csv) {
        for (unsigned k = key != NULL ? 0u : 1u; k <= numbers; k++) {
            text_cat(out, k == 0u ? key : words[names][k - 1u]);
            text_cat(out, k < numbers ? "," : "\n");
        }
    } else {
        text_cat(out, "{\"id\":");
        text_quoted(out, id, strlen(id), '\\');
        for (unsigned k = 0u; k < 2u; k++) {
            const struct column *const c = k == 0u ? a.of : a.by;
            if (c != NULL) {
                text_cat(out, k == 0u ? ",\"of\":" : ",\"by\":");
                text_quoted(out, c->name, strlen(c->name), '\\');
            }
        }
        if (ask->every != 0u) {
            text_cat(out, ",\"every\":");
            text_number(out, ask->every);
        }
        if (order != NULL) {
            text_cat(out, ",\"different\":");
            text_number(out, there - (a.sums.points[0] != 0u));
            text_cat(out, ",\"groups_in_all\":");
            text_number(out, there);
        }
        text_cat(out, key != NULL ? ",\"groups\":[" : "");
    }
    const char *before = "{\"";
    for (uint32_t i = 0u; i < shown; i++) {
        const uint32_t turn = order != NULL ? (uint32_t)order[2u * i + 1u] : i, g = a.by != NULL ? (turn + 1u) % a.groups : i; /* the points without a name come last */
        if (a.by != NULL && a.sums.points[g] == 0u)
            continue;
        if (key != NULL && !csv) {
            text_cat(out, before);
            text_cat(out, key);
            text_cat(out, "\":");
            before = ",{\"";
        }
        if (a.by != NULL && g != 0u) {
            const char *const name = column_text(a.by, g, &n);
            text_quoted(out, name, n, csv ? '"' : '\\');
        } else if (a.by != NULL) {
            text_cat(out, csv ? "" : "null");
        } else if (key != NULL) {
            const int64_t start = (int64_t)((uint64_t)a.begin + g * ask->every);
            if (csv)
                (void)text_utc(start, text, sizeof text);
            else
                (void)snprintf(text, sizeof text, "%" PRId64, start);
            text_cat(out, text);
        }
        for (unsigned k = 0u; k < numbers; k++) {
            text_cat(out, k > 0u || key != NULL || !csv ? "," : "");
            if (!csv) {
                text_quoted(out, words[names][k], strlen(words[names][k]), '\\');
                text_cat(out, ":");
            }
            n = number_of(&a, g, k, text);
            if (n != 0u)
                text_put(out, text, n);
            else
                text_cat(out, csv ? "" : "null");
        }
        text_cat(out, csv ? "\n" : key != NULL ? "}" : "");
    }
    if (!csv)
        text_cat(out, key != NULL ? "]}\n" : "}\n");
    free(order);
    measured_free(&a);
    return out->failed ? AREA_NO_MEMORY : AREA_OK;
}

void measure_columns_json(const struct columns *cs, struct text *out)
{
    char text[DECIMAL_TEXT];
    for (uint32_t i = 0u; cs != NULL && i < cs->n; i++) {
        const struct column *const c = &cs->c[i];
        text_cat(out, i == 0u ? ",\"columns\":[{\"name\":" : ",{\"name\":");
        text_quoted(out, c->name, strlen(c->name), '\\');
        text_cat(out, c->category ? ",\"names\":" : ",\"decimals\":");
        text_number(out, c->category ? c->names : c->decimals);
        if (!c->category) {
            text_cat(out, ",\"from\":");
            text_put(out, text, decimal_text(c->lowest, c->decimals, text));
            text_cat(out, ",\"to\":");
            text_put(out, text, decimal_text(c->lowest + (int64_t)c->most - 1, c->decimals, text));
        }
        text_cat(out, i + 1u < cs->n ? "}" : "}]");
    }
}
