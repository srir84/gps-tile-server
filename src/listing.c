/* listing.c: lists points (listing.h). A file has its points in the right order already: they are read a piece at a time, and those that don't belong to the answer are left
 * out. The rows of several files are merged. */
#include "listing.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "geo.h"
#include "gpt2.h"
#include "sys.h"
#include "values.h"

enum {
    PIECE = 4096,     /* so many points of one file are read together, */
    PIECE_MANY = 256, /* or of each one of several */
    SKIP = 262144,    /* and in so many ahead those are looked for whose values can meet the conditions */
    SOME = 512,       /* with fewer than one of so many points in the window, it is quicker to count where they are than to read all of their times */
    FEW = 64,         /* a square with so few points is looked at point by point if the box's edge cuts it. And counting how many of so many points are in the window
                       * takes no longer than reading their times */
};
#define UNKNOWN UINT64_MAX

/* A square of the map, and its points. */
struct square {
    uint64_t start;      /* its lowest code */
    uint64_t first, end; /* its points; those of the quarters that are still to come begin at */
    uint64_t next;
    uint32_t x, y;
    uint8_t level, quarter; /* the quarter that comes next */
    uint8_t known;          /* `next` is the first point of this quarter */
};

struct source {
    const struct listing_file *f;
    struct gpt2_cursor *cur; /* NULL: a file of version 1 */
    struct wm_cursor *w;     /* NULL: the times don't matter */
    struct values_ask skip, pass, read;
    struct square stack[34];
    int depth;
    uint32_t at;       /* the interval that comes next */
    uint64_t pos, end; /* points next to each other, all of them in the place if `inside`, */
    uint64_t met;      /* in each 64 up to here there is one whose values meet the conditions, */
    int inside;
    uint64_t there;    /* and at most so many of them in the window, or UNKNOWN */
    uint64_t ahead;    /* so many points are asked at once whether any is in the window */
    uint32_t step;     /* so many are read next: at first no more than rows are wanted */
    uint32_t head, n;  /* rows[head..n) come next */
    struct area_row *rows;
};

struct lister {
    const struct listing *q;
    enum area_status st;
    uint32_t piece;
    uint64_t rows; /* so many have been given away */
    struct source *s;
    uint32_t *heap; /* the files that still have rows, the one with the next row first */
    uint32_t n;
    uint64_t code[PIECE], value[PIECE];
    int64_t time[PIECE];
    unsigned char pass[PIECE];
};

static int bad_gpt2(struct lister *l, const struct source *s)
{
    l->st = area_gpt2_status(s->cur);
    return -1;
}

static int bad_wm(struct lister *l, const struct source *s)
{
    l->st = area_wm_status(s->w);
    return -1;
}

static int find(struct lister *l, const struct source *s, uint64_t first, uint64_t end, uint64_t code, uint64_t *at)
{
    if (s->cur == NULL)
        *at = tilefile_lower_bound(s->f->tf, first, end, code);
    else if (gpt2_lower_bound(s->cur, first, end, code, at, NULL) != 0)
        return bad_gpt2(l, s);
    return 0;
}

static int beside(const struct area_box *b, uint32_t x, uint32_t y, uint32_t side)
{
    return x > b->x1 || y > b->y1 || x + side < b->x0 || y + side < b->y0;
}

/* Finds the next points that may belong to the answer. Returns 1; 0: there are no more; or -1. */
static int next_points(struct lister *l, struct source *s)
{
    const struct listing_file *const f = s->f;
    const struct area_box *const b = l->q->box;
    if (f->iv != NULL) {
        while (s->at < f->n && f->counts != NULL && f->counts[s->at] == 0u)
            s->at++;
        if (s->at == f->n)
            return 0;
        s->there = f->counts != NULL ? f->counts[s->at] : UNKNOWN;
        s->pos = f->iv[s->at].a;
        s->end = f->iv[s->at++].b;
        s->inside = 1;
        return 1;
    }
    while (s->depth > 0) {
        struct square *const q = &s->stack[s->depth - 1];
        if (q->quarter == 0u) {
            const uint32_t side = (uint32_t)((UINT64_C(1) << (32u - q->level)) - 1u);
            const uint64_t n = q->end - q->first;
            s->inside = q->x >= b->x0 && q->y >= b->y0 && q->x + side <= b->x1 && q->y + side <= b->y1;
            s->there = UNKNOWN;
            if (n >= PIECE && f->in.active && wm_window_count(s->w, q->first, q->end, &f->in, &s->there) != 0)
                return bad_wm(l, s);
            if (s->there == 0u) {
                s->depth--;
                continue;
            }
            if (s->inside || n <= FEW) {
                if (!s->inside)
                    tilefile_explain_inc_edges(1u);
                s->pos = q->first;
                s->end = q->end;
                s->depth--;
                return 1;
            }
        }
        if (q->quarter == 4u || q->next == q->end) {
            s->depth--;
            continue;
        }
        const uint32_t k = q->quarter++, half = UINT32_C(1) << (31u - q->level); /* a square of one unit is inside or beside the box */
        const uint64_t part = UINT64_C(1) << (2u * (31u - q->level));
        struct square one = {.start = q->start + k * part, .first = q->next, .end = q->end, .x = q->x + (k & 1u) * half, .y = q->y + (k >> 1) * half, .level = (uint8_t)(q->level + 1u)};
        if (beside(b, one.x, one.y, half - 1u))
            continue;
        if ((q->known != k && find(l, s, one.first, one.end, one.start, &one.first) != 0) || (k < 3u && one.first < one.end && find(l, s, one.first, one.end, one.start + part, &one.end) != 0))
            return -1;
        q->next = one.end;
        q->known = (uint8_t)(k + 1u);
        one.next = one.first;
        if (one.first < one.end)
            s->stack[s->depth++] = one;
    }
    return 0;
}

struct copy {
    uint64_t *to;
    size_t n;
};

static int copy_codes(const uint64_t *keys, size_t n, void *ctx)
{
    struct copy *const c = ctx;
    memcpy(c->to + c->n, keys, n * sizeof *keys);
    c->n += n;
    return 0;
}

/* Reads n points from s->pos on, and keeps those that belong to the answer. Returns 0, or -1. */
static int read_points(struct lister *l, struct source *s, uint32_t n)
{
    const struct listing *const q = l->q;
    const struct listing_file *const f = s->f;
    const uint64_t pos = s->pos;
    uint32_t from = 0u, to = n;
    s->pos += n;
    if (f->where != NULL) { /* only between the first and the last point whose values meet the conditions is there more to read */
        if (values_pass(&s->pass, pos, n, l->pass) != 0)
            return bad_gpt2(l, s);
        while (from < to && l->pass[from] == 0u)
            from++;
        while (from < to && l->pass[to - 1u] == 0u)
            to--;
        if (from == to)
            return 0;
    }
    if (s->w != NULL && wm_times(s->w, pos + from, pos + to, &f->in, q->times, l->time + from) != 0)
        return bad_wm(l, s);
    if (q->values && values_read(&s->read, UINT32_MAX, pos + from, to - from, l->value + from) != 0)
        return bad_gpt2(l, s);
    if (s->cur == NULL) {
        for (uint32_t i = from; i < to; i++)
            l->code[i] = tilefile_code(f->tf, pos + i);
    } else {
        struct copy c = {l->code + from, 0u};
        if (gpt2_scan(s->cur, pos + from, pos + to, copy_codes, &c) < 0)
            return bad_gpt2(l, s);
        if (c.n != to - from) {
            tilefile_record_error("area", "points are missing", pos, 1, 0);
            l->st = AREA_DATA_ERROR;
            return -1;
        }
    }
    for (uint32_t i = from; i < to; i++) {
        struct area_row r = {.time = q->times ? l->time[i] : 0, .values = q->values ? l->value[i] : 0u};
        if (s->w != NULL && l->time[i] == WM_NEVER)
            continue;
        s->there -= s->there != UNKNOWN;
        geo_split(l->code[i], &r.x, &r.y);
        if ((f->where != NULL && l->pass[i] == 0u) || (!s->inside && beside(q->box, r.x, r.y, 0u)))
            continue;
        if (q->values && f->map != NULL && columns_translate(&gpt2_values(f->tf->v2)->columns, f->map, &r.values) != 0) {
            l->st = AREA_DATA_ERROR;
            return -1;
        }
        s->rows[s->n++] = r;
    }
    return 0;
}

/* Reads one file's next points, until there are rows. Returns 1; 0: there are no more; or -1. */
static int fill(struct lister *l, struct source *s)
{
    const struct listing *const q = l->q;
    const struct listing_file *const f = s->f;
    s->head = s->n = 0u;
    while (s->n == 0u) {
        if (s->pos == s->end || s->there == 0u) {
            const int rc = next_points(l, s);
            if (rc <= 0)
                return rc;
        }
        uint64_t end = s->end;
        if (f->where != NULL) { /* points whose values can't meet the conditions */
            if (s->pos >= s->met && values_next(&s->skip, s->pos, end - s->pos < SKIP ? end : s->pos + SKIP, &s->pos, &s->met) != 0)
                return bad_gpt2(l, s);
            if (s->pos == s->met)
                continue;
            end = s->met < end ? s->met : end;
        }
        uint64_t n = end - s->pos < s->step ? end - s->pos : s->step;
        if (f->in.active && end - s->pos > FEW && (n < s->end - s->pos || s->there == UNKNOWN)) { /* points at other times: the more there were, the more are asked next */
            const uint64_t most = end - s->pos;
            uint64_t ahead = s->ahead < SOME ? SOME : s->ahead, there = 0u;
            ahead = ahead < most ? ahead : most;
            if (wm_window_count(s->w, s->pos, s->pos + ahead, &f->in, &there) != 0)
                return bad_wm(l, s);
            s->pos += there == 0u ? ahead : 0u;
            s->ahead = there == 0u ? ahead * 4u : there * SOME < ahead ? ahead / 8u : ahead;
            if (there == 0u || s->ahead < ahead)
                continue;
            n = n < ahead ? n : ahead;
        }
        if (!f->in.active && f->where == NULL && s->inside && n > q->limit - l->rows)
            n = q->limit - l->rows; /* each of them is a row */
        if (q->considered != NULL) {
            if (*q->considered == 0u) {
                l->st = AREA_LIMIT;
                return -1;
            }
            n = n < *q->considered ? n : *q->considered;
            *q->considered -= n;
        }
        s->step = s->step > l->piece / 2u ? l->piece : s->step * 2u;
        if (read_points(l, s, (uint32_t)n) != 0)
            return -1;
    }
    return 1;
}

/* Of two points in one place the one in the earlier file comes first. */
static int earlier(const struct lister *l, uint32_t a, uint32_t b)
{
    const struct source *const p = &l->s[a], *const q = &l->s[b];
    const uint64_t code = geo_code(p->rows[p->head].x, p->rows[p->head].y), other = geo_code(q->rows[q->head].x, q->rows[q->head].y);
    return code < other || (code == other && a < b);
}

static void sift(struct lister *l, uint32_t i)
{
    for (;;) {
        uint32_t first = i;
        for (uint32_t k = 2u * i + 1u; k < 2u * i + 3u && k < l->n; k++)
            first = earlier(l, l->heap[k], l->heap[first]) ? k : first;
        if (first == i)
            return;
        const uint32_t t = l->heap[i];
        l->heap[i] = l->heap[first];
        l->heap[first] = t;
        i = first;
    }
}

/* Makes ready to read a file's points. Returns 0, or -1. */
static int begin(struct lister *l, struct source *s)
{
    const struct listing *const q = l->q;
    const struct tilefile *const tf = s->f->tf;
    s->step = q->limit < PIECE_MANY ? (uint32_t)q->limit : PIECE_MANY;
    s->stack[0] = (struct square){.end = tf->header.count};
    s->depth = tf->header.count != 0u;
    if (tf->format == TILEFILE_FORMAT_V2)
        s->cur = gpt2_cursor_acquire(tf->v2);
    if (s->f->in.active || q->times)
        s->w = wm_cursor_acquire(tilefile_wm(tf));
    if ((tf->format == TILEFILE_FORMAT_V2 && s->cur == NULL) || ((s->f->in.active || q->times) && s->w == NULL)) {
        l->st = AREA_NO_MEMORY;
        return -1;
    }
    gpt2_cursor_set_budget(s->cur, q->budget);
    wm_cursor_set_budget(s->w, q->budget);
    s->skip = s->pass = (struct values_ask){.c = s->cur, .where = s->f->where};
    s->read = (struct values_ask){.c = s->cur};
    return 0;
}

SELDOM enum area_status list_points(const struct listing *q, uint64_t *rows)
{
    const uint32_t piece = q->n == 1u ? PIECE : PIECE_MANY;
    *rows = 0u;
    if (q->n == 0u || q->limit == 0u)
        return AREA_OK;
    struct lister *const l = sys_malloc(sizeof *l);
    struct source *const s = sys_calloc(q->n, sizeof *s);
    struct area_row *const room = sys_malloc((size_t)q->n * (piece * sizeof *room + sizeof *l->heap));
    if (l == NULL || s == NULL || room == NULL) {
        free(l);
        free(s);
        free(room);
        tilefile_record_error("area", "out of memory", 0, 0, ENOMEM);
        return AREA_NO_MEMORY;
    }
    l->q = q;
    l->st = AREA_OK;
    l->piece = piece;
    l->rows = 0u;
    l->n = 0u;
    l->s = s;
    l->heap = (uint32_t *)(void *)(room + (size_t)q->n * piece);
    int rc = 0;
    for (uint32_t i = 0u; rc >= 0 && i < q->n; i++) {
        s[i].f = &q->files[i];
        s[i].rows = room + (size_t)i * piece;
        if (!s[i].f->in.empty && (rc = begin(l, &s[i])) == 0 && (rc = fill(l, &s[i])) > 0)
            l->heap[l->n++] = i;
    }
    for (uint32_t i = l->n / 2u; i-- > 0u;)
        sift(l, i);
    while (rc >= 0 && l->n > 0u && l->rows < q->limit) {
        struct source *const first = &s[l->heap[0]];
        if (q->row(&first->rows[first->head], q->ctx) != 0)
            break;
        l->rows++;
        if (++first->head == first->n && l->rows < q->limit && (rc = fill(l, first)) == 0)
            l->heap[0] = l->heap[--l->n];
        if (rc >= 0 && l->rows < q->limit)
            sift(l, 0u);
    }
    *rows = l->rows;
    const enum area_status st = l->st;
    for (uint32_t i = 0u; i < q->n; i++) {
        values_done(&s[i].skip);
        values_done(&s[i].pass);
        values_done(&s[i].read);
        wm_cursor_release(s[i].w);
        gpt2_cursor_release(s[i].cur);
    }
    free(room);
    free(s);
    free(l);
    return st;
}
