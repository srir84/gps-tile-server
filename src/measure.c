/* measure.c: questions about points and their values (measure.h). Which points count is found out by place, or for a short window in the order of their times. Either way they
 * come as runs: points that lie next to each other in the file and belong to one group. values.c looks at the numbers of 64 points at a time. */
#include "measure.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpt2.h"
#include "listing.h"
#include "parallel.h"
#include "sys.h"
#include "threadctx.h"
#include "wm.h"
#include "ztable.h"

/* The work for a question is counted in numbers to look at, about 8 in a nanosecond. */
#define NUMBERS_NS 8u
/* To find out by place in which span of time points lie, the more of them are asked for together, the less each one costs (wm_walk_ns). */
#ifndef TIMES_AT_ONCE
#define TIMES_AT_ONCE WM_EXTRACT_LIMIT
#endif
#define PIECES 65536u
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
#ifndef SHARE_NS
#define SHARE_NS UINT64_C(8000000)
#endif
#define CUT_NS 2000u /* for a block that an interval's end cuts */

/* What all threads that work on a question together may use, and what they have used so far, in numbers to look at. */
struct pot {
    uint64_t most;
    _Atomic uint64_t used;
};

/* One file's part of the answer, or what one thread does of it. */
struct job {
    const struct measure *ask;
    struct pot *pot;
    uint64_t left, noted; /* of the pot, if nobody else takes any more; and when the others were told the last time */
    struct area_shape *shape; /* by time: it counts the looks at the polygon's sides. So many more were */
    uint64_t looks;           /* allowed when the last ones were paid for */
    uint64_t from, to;    /* by place: only points at these positions belong to the share */
    int timed, by_time;   /* the points' times matter; they are found in that order */
    int64_t begin; /* of the first span */
    uint32_t groups;
    struct values_ask add;  /* adds up the numbers of the points in run[0..runs) */
    struct values_ask look; /* has only the conditions: if they let none of 64 points through, their times needn't be known */
    struct wm_cursor *w;    /* NULL: all points in the place count, and their times don't matter */
    const struct wm_index *index;
    const struct wm_params *time;
    struct wm_time_filter in;
    enum area_status st;
    int paid; /* for reading the times of all points in the place */
    size_t runs, pieces, points;
    struct wm_run run[GPT2_RUNS];
    struct wm_interval piece[PIECES]; /* `points` points, whose times are to be read, */
    uint32_t group[PIECES];           /* and which pixels they are in */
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

static int add_up(struct job *j, const struct wm_run *run, size_t n)
{
    const int count = j->add.where == NULL && j->add.of == NULL && j->add.by == NULL; /* and the file needn't have values */
    for (size_t i = 0u; i < n && count; i++)
        j->add.sums.points[run[i].prefix] += run[i].n;
    if (count || values_add(&j->add, run, n) == 0)
        return note(j);
    j->st = area_gpt2_status(j->add.c);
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
static uint32_t span_of(const struct job *j, uint32_t bucket, uint32_t second)
{
    const int64_t time = (int64_t)((uint64_t)j->time->t_epoch + (uint64_t)bucket * j->time->t_step + second);
    const uint64_t span = time > j->begin ? ((uint64_t)time - (uint64_t)j->begin) / j->ask->every : 0u;
    return span < j->groups ? (uint32_t)span : j->groups - 1u;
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

/* The points from a to before b lie in the place, and in this pixel. */
static int take(void *ctx, uint64_t a, uint64_t b, uint32_t group)
{
    struct job *const j = ctx;
    a = a > j->from ? a : j->from;
    b = b < j->to ? b : j->to;
    while (a < b) {
        uint64_t end = b;
        if (j->w == NULL) {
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
        while (a < end) {
            const size_t room = TIMES_AT_ONCE - j->points, n = end - a < room ? (size_t)(end - a) : room;
            j->piece[j->pieces] = (struct wm_interval){a, a + n};
            j->group[j->pieces++] = group;
            j->points += n;
            a += n;
            if ((n == room || j->pieces == PIECES) && read_times(j) != 0)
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
    j->left -= (j->looks - j->shape->geom_left) * SIDE;
    const int rc = spend(j, ns) != 0 ? -1 : add_up(j, run, n);
    j->looks = j->shape->geom_left = j->left / SIDE;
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
static int count_spans(struct job *j, const struct wm_interval *iv, size_t n)
{
    int64_t *const edges = sys_malloc((j->groups + (size_t)1u) * sizeof *edges);
    j->st = edges != NULL ? AREA_OK : AREA_NO_MEMORY;
    if (edges == NULL)
        return -1;
    for (uint32_t i = 0u; i < j->groups; i++)
        edges[i] = (int64_t)((uint64_t)j->begin + i * j->ask->every);
    edges[j->groups] = INT64_MAX;
    if (wm_count_spans(j->w, iv, n, &j->in, edges, j->groups + (size_t)1u, j->add.sums.points) != 0)
        j->st = area_wm_status(j->w);
    free(edges);
    return j->st == AREA_OK ? 0 : -1;
}
#endif

#ifndef GPSTILES_WASM
#define SAMPLES 16u

/* About how many of the place's points the conditions let through, so that their times have to be read: what a few of its blocks tell */
static uint64_t let_through(struct job *j, const struct wm_interval *iv, size_t n, uint64_t points)
{
    uint64_t before = 0u, seen = 0u, some = 0u;
    size_t i = 0u;
    for (unsigned turn = 0u; turn < SAMPLES && i < n;) {
        const uint64_t want = points / SAMPLES * turn + points / SAMPLES / 2u, size = iv[i].b - iv[i].a;
        if (before + size <= want) {
            before += size;
            i++;
            continue;
        }
        const uint64_t pos = iv[i].a + (want - before), block = pos - pos % FOR64_SUPER;
        const uint64_t end = block + FOR64_SUPER < iv[i].b ? block + FOR64_SUPER : iv[i].b;
        uint64_t a = block > iv[i].a ? block : iv[i].a, b;
        for (seen += end - a; a < end; a = b) {
            if (values_next(&j->look, a, end, &a, &b) != 0) {
                j->st = area_gpt2_status(j->look.c);
                return 0u;
            }
            some += b - a;
        }
        turn++;
    }
    return (uint64_t)((double)points * (double)(some + 1u) / (double)(seen + 1u));
}
#endif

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
static void join_sums(struct values_sums *all, const struct values_sums *its, const uint16_t *to, size_t groups)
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
    const struct wm_interval *iv; /* its place */
    size_t n;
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
    j->looks = shape->geom_left = j->left / SIDE;
    j->add.left = j->look.left = &j->left;
    j->add.order = (unsigned)j->by_time;
    j->add.c = j->look.c = gpt2_cursor_acquire(s->tf->v2);
    if (j->add.c == NULL || (j->timed && !j->by_time && (j->w = wm_cursor_acquire(j->index)) == NULL))
        j->st = AREA_NO_MEMORY;
    else if (j->by_time)
        rc = gpt2_time_order_runs(j->add.c, &j->in, &where, j->run, take_runs, j);
    else if (where.box == NULL)
        rc = gpt2_tile_pixels(j->add.c, j->ask->zoom, j->ask->x, j->ask->y, take, j);
    else
        for (rc = 0; rc == 0 && i < s->n && s->iv[i].a < j->to; i++)
            rc = take(j, s->iv[i].a, s->iv[i].b, 0u);
    if (rc == 0 && j->points > 0u)
        rc = read_times(j);
    if (rc == 0 && !j->by_time)
        rc = add_up(j, j->run, j->runs);
    if (j->st == AREA_OK)
        j->st = rc != 0 ? area_gpt2_status(j->add.c) : shape->too_much ? AREA_LIMIT : AREA_OK;
    values_done(&j->add);
    values_done(&j->look);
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
    if (j != NULL && make_sums(&mine->sums, s->j->groups, s->j->add.of != NULL) == 0) {
        memcpy(j, s->j, offsetof(struct job, run));
        j->add.sums = mine->sums;
        tilefile_explain_get(&told); /* what the thread itself has counted so far stays out of it */
        tilefile_explain_reset();
        for (;;) {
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
    const uint32_t hands = s->count < HANDS ? s->count : HANDS;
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

static enum area_status one_file(struct job *j, const struct tilefile *tf, struct area_poly_limits *lim)
{
    const struct measure *const ask = j->ask;
    struct shares s = {.j = j, .tf = tf, .hand[0].shape.poly = ask->poly};
    const struct gpt2_box sides = area_sides(ask->box != NULL ? ask->box : ask->poly != NULL ? &ask->poly->bounds : &(struct area_box){0});
    s.where = (struct gpt2_where){.box = ask->box != NULL || ask->poly != NULL ? &sides : NULL, .shape = ask->poly != NULL ? area_shape_square : NULL, .ctx = &s.hand[0].shape,
                                  .ns = ask->poly != NULL ? ask->poly->n * SIDE / NUMBERS_NS : 0u, .zoom = ask->zoom, .x = ask->x, .y = ask->y};
    int spans = 0; /* 1 if the time index might do it alone, and in the end if it does */
    uint64_t points = 0u, ns = UINT64_MAX, find = 0u;
    j->timed = j->by_time = j->paid = 0;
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
        if (j->timed && whole_steps(j))
            ns = gpt2_time_order_cost(tf->v2, &j->in, &s.where, &points, &find);
        j->by_time = ns != UINT64_MAX && ns <= times_cost(j, points, 0u);
#ifndef GPSTILES_WASM
        spans = ask->every != 0u && ask->where == NULL && ask->of == NULL && gpt2_way_for_test() == 0 && (!j->by_time || ns > find);
#endif
    }

#ifndef GPSTILES_WASM
    const int unsure = j->by_time && ask->where != NULL && ns / 2u > find; /* if only few points meet the conditions it's faster by place */
#else
    const int unsure = 0; /* a sample is one more round trip */
#endif
    struct wm_interval *iv = NULL;
    struct area_poly_limits left = *lim;
    const uint64_t intervals = ask->most == UINT64_MAX ? UINT32_MAX : (uint64_t)INTERVALS_MOST * (ask->effort > 1u ? ask->effort : 1u);
    if ((!j->by_time || spans || unsure) && ask->box != NULL) {
        j->st = (enum area_status)area_box_rows(tf, ask->box, intervals < UINT32_MAX ? (size_t)intervals : UINT32_MAX, &iv, &s.n);
    } else if ((!j->by_time || spans || unsure) && ask->poly != NULL) {
        uint32_t found = 0u;
        const char *text = NULL;
        j->st = area_poly_walk_budget(tf, ask->poly, &left, &iv, &found, &text);
        s.n = found;
    }
    s.iv = iv;
    points = 0u;
    for (size_t i = 0u; i < s.n; i++)
        points += iv[i].b - iv[i].a;
    if (j->st == AREA_LIMIT && ns != UINT64_MAX) { /* too many places, but not if the points are found by time */
        j->st = AREA_OK;
        j->by_time = 1;
        spans = 0;
    }
#ifndef GPSTILES_WASM
    const uint64_t cost = spans && j->st == AREA_OK ? wm_walk_ns(j->index, &j->in, j->begin, ask->every, points, s.n, points, wm_walks(iv, s.n, j->groups + (size_t)1u)) : UINT64_MAX;
    spans = cost != UINT64_MAX && cost <= (j->by_time ? ns : times_cost(j, points, s.n));
    if (spans && spend(j, cost) == 0)
        j->by_time = 0;
    struct wm_interval tile = {0u, 0u};
    uint64_t some = points; /* whose times will have to be read */
    if (j->st == AREA_OK && (unsure || (s.where.box == NULL && !j->by_time))) {
        j->look.left = &j->left;
        if ((j->look.c = gpt2_cursor_acquire(tf->v2)) == NULL)
            j->st = AREA_NO_MEMORY;
        else if (s.where.box == NULL && gpt2_tile_range(j->look.c, ask->zoom, ask->x, ask->y, &tile.a, &tile.b) != 0)
            j->st = area_gpt2_status(j->look.c);
        if (s.where.box == NULL) {
            s.iv = &tile;
            s.n = 1u;
            some = points = tile.b - tile.a;
        }
        if (unsure) {
            some = j->st == AREA_OK && points > 0u ? let_through(j, s.iv, s.n, points) : 0u;
            j->by_time = points == 0u || ns <= points / NUMBERS_NS + times_cost(j, some, s.n);
        }
        values_done(&j->look);
        gpt2_cursor_release(j->look.c);
        j->look.c = NULL;
    }
#else
    const uint64_t some = points;
#endif
    if (j->by_time && ask->poly != NULL) { /* what it took to find the places is lost */
        const uint64_t looks = (lim->max_geom_ops - left.max_geom_ops) * SIDE;
        j->left -= looks < j->left ? looks : j->left;
    }
    j->paid = j->timed && !j->by_time && !spans && ask->where == NULL && s.where.box != NULL; /* better refused now than after a second */
    const uint64_t times = j->timed && !j->by_time && !spans ? times_cost(j, some, s.n) : 0u;
    if (j->st == AREA_OK)
        (void)(j->paid ? spend(j, times) : note(j));
#ifndef GPSTILES_WASM
    const uint64_t blocks = points / VALUES_BLOCK + 1u, ends = s.n * 2u < blocks ? s.n * 2u : blocks;
    const uint64_t takes = j->by_time ? ns : times + ends * CUT_NS + (ask->by != NULL ? points : ask->where != NULL ? points / NUMBERS_NS : 0u);
    uint64_t shares = takes / SHARE_NS;
    if (times != 0u && shares > some / TIMES_AT_ONCE)
        shares = some / TIMES_AT_ONCE; /* with fewer points at once each one would cost more */
    if (shares_for_test != 0u)
        shares = shares_for_test;
    if (j->st != AREA_OK) {
        /* that's it */
    } else if (spans) {
        if ((j->w = wm_cursor_acquire(j->index)) == NULL)
            j->st = AREA_NO_MEMORY;
        else
            (void)count_spans(j, iv, s.n);
        wm_cursor_release(j->w);
        j->w = NULL;
    } else if (shares > 1u) {
        s.points = points;
        s.count = shares < SHARES ? (uint32_t)shares : SHARES;
        share_out(j, &s);
    } else
#endif
    if (j->st == AREA_OK)
        walk(j, &s, 0u, &s.hand[0].shape);
    if (!j->by_time)
        *lim = left;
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
    const uint16_t *const to = m != NULL && out->by != NULL ? m->names[seg].to[out->by - all->c] : NULL;
    const size_t groups = out->by != NULL ? (size_t)its->c[out->by - all->c].names + 1u : 0u;
    struct conditions where = {0};
    struct values_sums mine = {0};
    const char *unknown;
    char why[8];
    enum area_status st = AREA_NO_MEMORY;
    j->add.where = j->look.where = j->ask->where != NULL ? &where : NULL;
    j->add.of = out->of != NULL ? &its->c[out->of - all->c] : NULL;
    j->add.by = out->by != NULL ? &its->c[out->by - all->c] : NULL;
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
static int find_columns(const struct columns *cs, int needed, const struct measure *ask, struct measured *out, char *why, size_t size)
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
    if (ask->of != NULL && (out->of == NULL || out->of->category))
        return say(why, size, "of: the points have no column of numbers '%s'", column_shown(ask->of, strlen(ask->of), shown));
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
static int make_ready(const struct measure *ask, const struct tilefile *tf, const struct manifest *m, uint32_t seg, struct area_poly_limits *lim, struct listing_file *f, struct conditions *where)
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

int measure_rows(const struct tilefile *tf, const struct manifest *m, const struct measure *ask, const struct measure_list *list, uint64_t *rows, char *why, size_t size)
{
    struct measured names;
    struct area_poly_limits lim;
    uint32_t files[MANIFEST_MAX_FILES];
    const uint32_t n = files_to_ask(m, ask, files);
    *rows = 0u;
    int st = find_columns(measure_columns(tf, m), list->values, ask, &names, why, size);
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
    for (uint32_t g = 0u; a->of != NULL && g < a->groups; g++) {
        const uint64_t with = s->with[g];
        good &= with == 0u || (s->most[g] <= column_most(a->of) && values_add_up(with, s->least[g], s->most[g], s->sum[g]));
    }
    return good;
}

int measure(const struct tilefile *tf, const struct manifest *m, const struct measure *ask, struct measured *out, char *why, size_t size)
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
    const uint64_t once = ask->most != 0u ? ask->most : MEASURE_MOST, times = ask->effort > 1u ? ask->effort : 1u;
    struct pot pot = {.most = once > UINT64_MAX / times ? UINT64_MAX : once * times};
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
    }
    for (uint32_t i = 0u; st == AREA_OK && i < n; i++) {
        const struct tilefile *const file = m != NULL ? &m->segs[files[i]].tf : tf;
        if (file->header.count != 0u)
            st = ask_one(j, file, m, files[i], cs, out, &lim);
    }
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

/* One of a group's numbers: how many points, how many of them have a value; the values' sum, average, the least and the largest one. Returns its size, or 0: there is none. */
static size_t number_of(const struct measured *a, uint32_t g, unsigned what, char text[AVERAGE_TEXT])
{
    const struct values_sums *const s = &a->sums;
    const uint64_t with = what != 0u ? s->with[g] : 0u;
    if (what < 2u)
        return (size_t)snprintf(text, AVERAGE_TEXT, "%" PRIu64, what == 0u ? s->points[g] : with);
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

int measure_tile(const struct tilefile *tf, const struct manifest *m, const struct measure *ask, uint64_t *counts, uint64_t *points, struct measured *numbers, char *why, size_t size)
{
    *numbers = (struct measured){0};
    *points = 0u;
    if (ask->where != NULL || ask->of != NULL) {
        const int st = measure(tf, m, ask, numbers, why, size);
        for (uint32_t i = 0u; st == AREA_OK && i < numbers->groups; i++) {
            counts[i] = numbers->sums.points[i];
            if (numbers->of != NULL) { /* a value is stored as one more than it is above the lowest */
                counts[i] = numbers->sums.with[i];
                numbers->sums.sum[i] -= counts[i];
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

int measure_answer(const struct tilefile *tf, const struct manifest *m, const char *id, const struct measure *ask, int csv, struct text *out, char *why, size_t size)
{
    static const char *const words[] = {"points", "with_value", "sum", "avg", "least", "most"};
    struct measured a;
    char text[AVERAGE_TEXT];
    size_t n = 0u;
    const int rc = measure(tf, m, ask, &a, why, size);
    if (rc != AREA_OK)
        return rc;
    const unsigned numbers = a.of != NULL ? sizeof words / sizeof *words : 1u;
    const char *const key = a.by != NULL ? "name" : ask->every != 0u ? "start" : NULL;
    if (csv) {
        for (unsigned k = key != NULL ? 0u : 1u; k <= numbers; k++) {
            text_cat(out, k == 0u ? key : words[k - 1u]);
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
        text_cat(out, key != NULL ? ",\"groups\":[" : "");
    }
    const char *before = "{\"";
    for (uint32_t i = 0u; i < a.groups; i++) {
        const uint32_t g = a.by != NULL ? (i + 1u) % a.groups : i; /* the points without a name come last */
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
                text_quoted(out, words[k], strlen(words[k]), '\\');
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
