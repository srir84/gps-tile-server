/* rows.c: finds and reads the rows that answer a question of the library (rows.h). */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "gpt2.h"
#include "rows.h"
#include "sys.h"
#include "wm.h"

/* A big scan has pieces of ROWS_PIECE rows, because reading times costs least with many rows at once. A smaller one has shorter
 * pieces, so that there are enough for many threads. */
#define PIECES 128u
#define PIECE_LEAST (7u * FOR64_SUPER)
#define PIECE_CHUNKS 4096u
#define COUNT_BATCH 65536u /* chunks whose hits are counted in one walk down the time index */
_Static_assert(ROWS_PIECE <= WM_EXTRACT_LIMIT, "the times of a piece are read at once");

static enum area_status from_wm(const struct wm_cursor *c)
{
    switch (wm_cursor_error(c)) {
    case WM_E_NOMEM:
        return AREA_NO_MEMORY;
    case WM_E_IO:
        return AREA_IO_ERROR;
    case WM_E_LIMIT:
        return AREA_LIMIT;
    default:
        return AREA_DATA_ERROR;
    }
}

/* `left`: the intervals that a box may still have. */
static enum area_status find_in_file(const struct rows_where *w, struct area_poly_limits *lim, size_t *left,
                                     struct rows_file *f, const char **why)
{
    if (f->tf->header.count == 0u)
        return AREA_OK;
    if (w->place == ROWS_POLYGON) {
        uint32_t n = 0u;
        const char *text = NULL;
        const enum area_status st = area_poly_walk_budget(f->tf, &w->poly, lim, &f->iv, &n, &text);
        f->n = n;
        return st;
    }
    if (w->place == ROWS_BOX) {
        const enum area_status st = (enum area_status)area_box_rows(f->tf, &w->box, *left, &f->iv, &f->n);
        if (st == AREA_LIMIT)
            *why = "the edges of the box cut the points into more than 4,194,304 runs: ask for its parts";
        *left -= f->n;
        return st;
    }
    f->iv = sys_malloc(sizeof *f->iv);
    if (f->iv == NULL)
        return AREA_NO_MEMORY;
    *f->iv = (struct wm_interval){0u, f->tf->header.count};
    f->n = 1u;
    return AREA_OK;
}

enum area_status rows_limits(const struct rows_where *w, uint32_t files, struct area_poly_limits *out)
{
    area_poly_default_limits(out);
    area_poly_grow_limits(out, files, w->effort);
    return w->place == ROWS_POLYGON && area_poly_charge_shape(&w->poly, &out->max_geom_ops) != 0 ? AREA_LIMIT : AREA_OK;
}

enum area_status rows_find(const struct tilefile *tf, const struct manifest *m, const struct rows_where *w,
                           struct rows_set *out, const char **why)
{
    out->n = 0u;
    out->limited = 0;
    *why = NULL;
    if (w->has_time && w->t0 > w->t1)
        return AREA_OK;
    size_t left = w->most != 0u ? w->most : ROWS_MAX_INTERVALS;
    uint32_t files[MANIFEST_MAX_FILES];
    const uint32_t n = m != NULL ? manifest_files_to_ask(m, 1, w->has_time, w->t0, w->t1, files) : 1u;
    struct area_poly_limits lim;
    if (rows_limits(w, n, &lim) != AREA_OK)
        return AREA_LIMIT;
    if (lim.max_intervals > left)
        lim.max_intervals = (uint32_t)left;

    uint64_t before = 0u;
    uint32_t seg = 0u; /* the segments before this one have `before` points */
    for (uint32_t i = 0u; i < n; i++) {
        struct rows_file *f = &out->file[out->n];
        for (; m != NULL && seg < files[i]; seg++)
            before += m->segs[seg].count;
        *f = (struct rows_file){.tf = m != NULL ? &m->segs[seg].tf : tf, .before = before};
        if (w->has_time) {
            struct wm_time_filter flt;
            if (wm_make_filter(wm_get_params(tilefile_wm(f->tf)), w->t0, w->t1, &flt) != 0 || flt.empty)
                continue;
            f->by_time = flt.active;
            f->lo = flt.lo;
            f->end = flt.hi + 1u;
        }
        enum area_status st = find_in_file(w, &lim, &left, f, why);
        if (st != AREA_OK) {
            free(f->iv);
            rows_free(out);
            return st;
        }
        for (size_t k = 0u; k < f->n; k++)
            f->rows += f->iv[k].b - f->iv[k].a;
        if (f->rows > 0u)
            out->n++;
        else
            free(f->iv);
    }
    out->limited = w->place == ROWS_POLYGON;
    out->left = (struct wm_work_budget){.wm_positions_left = lim.max_wm_positions, .payload_bytes_left = lim.max_payload_bytes};
    return AREA_OK;
}

static struct wm_cursor *time_cursor(struct rows_set *s, const struct rows_file *f)
{
    struct wm_cursor *c = wm_cursor_acquire(tilefile_wm(f->tf));
    if (c != NULL && s->limited)
        wm_cursor_set_budget(c, &s->left);
    return c;
}

void rows_free(struct rows_set *s)
{
    for (uint32_t i = 0u; i < s->n; i++)
        free(s->file[i].iv);
    s->n = 0u;
}

/* ---- Along time ---- */

/* Questions about a file's rows in the order of their times (wm_order_many). */
static enum area_status ask_order(struct rows_set *s, const struct rows_file *f, struct wm_order *ask, size_t m, int by_rank)
{
    struct wm_cursor *c = time_cursor(s, f);
    if (c == NULL)
        return AREA_NO_MEMORY;
    const enum area_status st = wm_order_many(c, f->iv, f->n, ask, m, by_rank) == 0 ? AREA_OK : from_wm(c);
    wm_cursor_release(c);
    return st;
}

/* The file's first and last time bucket that count, the last one plus 1. */
static void bucket_range(const struct rows_file *f, const struct wm_params *p, uint32_t *lo, uint32_t *end)
{
    *lo = f->by_time ? f->lo : 0u;
    *end = f->by_time ? f->end : p->max_bucket + 1u;
}

enum area_status rows_histogram(struct rows_set *s, const int64_t *edges, uint32_t edge_count, uint64_t *counts)
{
    memset(counts, 0, (edge_count - 1u) * sizeof *counts);
    struct wm_order *ask = sys_malloc(edge_count * sizeof *ask);
    enum area_status st = ask != NULL ? AREA_OK : AREA_NO_MEMORY;
    for (uint32_t i = 0u; st == AREA_OK && i < s->n; i++) {
        const struct rows_file *f = &s->file[i];
        const struct wm_params *p = wm_get_params(tilefile_wm(f->tf));
        uint32_t lo, end;
        bucket_range(f, p, &lo, &end);
        for (uint32_t k = 0u; k < edge_count; k++) { /* the first bucket at or after the edge */
            const uint64_t d = edges[k] > p->t_epoch ? (uint64_t)edges[k] - (uint64_t)p->t_epoch : 0u;
            const uint64_t b = d / p->t_step + (d % p->t_step != 0u);
            ask[k].bucket = b < lo ? lo : b > end ? end : (uint32_t)b;
        }
        st = ask_order(s, f, ask, edge_count, 0);
        for (uint32_t k = 0u; st == AREA_OK && k + 1u < edge_count; k++)
            counts[k] += ask[k + 1u].rank - ask[k].rank;
    }
    free(ask);
    return st;
}

uint64_t rows_rank(uint64_t n, double q)
{
    const double k = ceil((double)n * (q - 0x1p-50));
    return k > 1.0 ? (uint64_t)k : 1u;
}

enum area_status rows_quantiles(struct rows_set *s, const double *q, uint32_t q_count, int64_t *times, uint64_t *count)
{
    uint64_t skip[MANIFEST_MAX_FILES], have[MANIFEST_MAX_FILES], n = 0u; /* rows before the window, and in it */
    enum area_status st = AREA_OK;
    for (uint32_t i = 0u; st == AREA_OK && i < s->n; i++) {
        const struct rows_file *f = &s->file[i];
        struct wm_order at[2] = {{.rank = 0u, .bucket = f->lo}, {.rank = f->rows, .bucket = f->end}};
        if (f->by_time)
            st = ask_order(s, f, at, 2u, 0);
        skip[i] = at[0].rank;
        have[i] = at[1].rank - at[0].rank;
        n += have[i];
    }
    if (st != AREA_OK || q_count > ROWS_MAX_SHARES)
        return st != AREA_OK ? st : AREA_LIMIT;
    *count = n;
    if (n == 0u)
        return AREA_OK;

    uint64_t rank[ROWS_MAX_SHARES]; /* ascending, and whose they are */
    uint16_t whose[ROWS_MAX_SHARES];
    for (uint32_t i = 0u; i < q_count; i++) {
        const uint64_t k = rows_rank(n, q[i]);
        uint32_t at = i;
        for (; at > 0u && rank[at - 1u] > k - 1u; at--) {
            rank[at] = rank[at - 1u];
            whose[at] = whose[at - 1u];
        }
        rank[at] = k - 1u;
        whose[at] = (uint16_t)i;
    }
    /* The files come one after the other in time, so each has a run of the ranks. */
    uint64_t before = 0u;
    uint32_t done = 0u;
    for (uint32_t i = 0u; st == AREA_OK && i < s->n; before += have[i++]) {
        const struct wm_params *p = wm_get_params(tilefile_wm(s->file[i].tf));
        struct wm_order ask[ROWS_MAX_SHARES];
        uint32_t m = 0u;
        for (; done + m < q_count && rank[done + m] - before < have[i]; m++)
            ask[m].rank = skip[i] + (rank[done + m] - before);
        if (m > 0u)
            st = ask_order(s, &s->file[i], ask, m, 1);
        for (uint32_t k = 0u; st == AREA_OK && k < m; k++)
            times[whose[done + k]] = (int64_t)((uint64_t)p->t_epoch + (uint64_t)ask[k].bucket * p->t_step);
        done += m;
    }
    return st;
}

/* ---- Scans ---- */

/* Counts how many rows of each chunk of one file are in the time window, and keeps the chunks that have any. */
static enum area_status keep_hits(struct rows_set *s, const struct rows_file *f, struct rows_chunk *c, size_t *n)
{
    struct wm_interval *iv = sys_malloc(COUNT_BATCH * sizeof *iv);
    uint64_t *hits = sys_malloc(COUNT_BATCH * sizeof *hits);
    struct wm_cursor *cur = time_cursor(s, f);
    enum area_status st = iv != NULL && hits != NULL && cur != NULL ? AREA_OK : AREA_NO_MEMORY;
    size_t kept = 0u;
    for (size_t at = 0u; st == AREA_OK && at < *n; at += COUNT_BATCH) {
        const size_t m = *n - at < COUNT_BATCH ? *n - at : COUNT_BATCH;
        for (size_t i = 0u; i < m; i++)
            iv[i] = (struct wm_interval){c[at + i].at, c[at + i].at + c[at + i].n};
        if (wm_range_count_many(cur, iv, m, f->lo, f->end - 1u, hits) != 0)
            st = from_wm(cur);
        for (size_t i = 0u; st == AREA_OK && i < m; i++) {
            if (hits[i] == 0u)
                continue;
            c[kept] = c[at + i];
            c[kept++].hits = (uint16_t)hits[i];
        }
    }
    wm_cursor_release(cur);
    free(hits);
    free(iv);
    *n = kept;
    return st;
}

enum area_status rows_make_plan(struct rows_plan *p)
{
    p->chunk = NULL;
    p->piece = NULL;
    p->chunks = p->pieces = 0u;
    p->rows = 0u;
    size_t most = 0u;
    for (uint32_t i = 0u; i < p->set.n; i++) {
        const struct rows_file *f = &p->set.file[i];
        for (size_t k = 0u; k < f->n; k++)
            most += (size_t)((f->iv[k].b - 1u) / FOR64_SUPER - f->iv[k].a / FOR64_SUPER) + 1u;
    }
    if (most == 0u)
        return AREA_OK;
    p->chunk = sys_malloc(most * sizeof *p->chunk);
    if (p->chunk == NULL)
        return AREA_NO_MEMORY;
    for (uint32_t i = 0u; i < p->set.n; i++) {
        struct rows_file *f = &p->set.file[i];
        struct rows_chunk *c = p->chunk + p->chunks;
        size_t n = 0u;
        for (size_t k = 0u; k < f->n; k++) {
            for (uint64_t at = f->iv[k].a; at < f->iv[k].b; at += c[n++].n) {
                const uint64_t left = f->iv[k].b - at, in_block = FOR64_SUPER - at % FOR64_SUPER;
                const uint16_t take = (uint16_t)(left < in_block ? left : in_block);
                c[n] = (struct rows_chunk){.at = at, .n = take, .hits = take, .file = i};
            }
        }
        free(f->iv); /* the chunks say it all */
        f->iv = NULL;
        f->n = 0u;
        enum area_status st = f->by_time ? keep_hits(&p->set, f, c, &n) : AREA_OK;
        if (st != AREA_OK)
            return st;
        for (size_t k = 0u; k < n; k++)
            p->rows += c[k].hits;
        p->chunks += n;
    }

    p->piece = sys_malloc((p->chunks + 1u) * sizeof *p->piece);
    if (p->piece == NULL)
        return AREA_NO_MEMORY;
    const uint64_t share = p->rows / PIECES;
    const uint32_t enough = share < PIECE_LEAST ? PIECE_LEAST : share < ROWS_PIECE ? (uint32_t)share : ROWS_PIECE;
    uint32_t hits = 0u, read = 0u;
    for (size_t i = 0u; i < p->chunks; i++) {
        const struct rows_chunk *c = &p->chunk[i];
        const size_t first = p->pieces > 0u ? p->piece[p->pieces - 1u] : 0u;
        if (i == 0u || c->file != c[-1].file || hits + c->hits > enough || read + c->n > ROWS_PIECE ||
            i - first == PIECE_CHUNKS) {
            p->piece[p->pieces++] = i;
            hits = read = 0u;
        }
        hits += c->hits;
        read += c->n;
    }
    p->piece[p->pieces] = p->chunks;
    return AREA_OK;
}

void rows_plan_free(struct rows_plan *p)
{
    rows_free(&p->set);
    free(p->chunk);
    free(p->piece);
    p->chunk = NULL;
    p->piece = NULL;
}

enum area_status rows_times(const struct rows_plan *p, size_t first, size_t end, int exact, uint16_t *out)
{
    const struct rows_file *f = &p->set.file[p->chunk[first].file];
    struct wm_interval *iv = sys_malloc((end - first) * sizeof *iv);
    struct wm_cursor *c = wm_cursor_acquire(tilefile_wm(f->tf));
    enum area_status st = iv != NULL && c != NULL ? AREA_OK : AREA_NO_MEMORY;
    for (size_t i = first; st == AREA_OK && i < end; i++)
        iv[i - first] = (struct wm_interval){p->chunk[i].at, p->chunk[i].at + p->chunk[i].n};
    if (st == AREA_OK &&
        wm_extract_many(c, iv, end - first, f->by_time ? f->lo : 0u, f->by_time ? f->end - 1u : UINT32_MAX, exact, out) != 0)
        st = from_wm(c);
    wm_cursor_release(c);
    free(iv);
    return st;
}

static int in_window(const struct rows_file *f, uint16_t bucket)
{
    return !f->by_time || (uint32_t)bucket - f->lo < f->end - f->lo;
}

static int copy_keys(const uint64_t *keys, size_t n, void *ctx)
{
    struct rows_block *b = ctx;
    if (n > FOR64_SUPER - b->n)
        return 1;
    memcpy(b->key + b->n, keys, n * sizeof *keys); /* and their places in read_part() */
    b->n += (uint32_t)n;
    return 0;
}

/* Reads rows from..end - 1 of a chunk, and adds those in the window to *out. */
static enum area_status read_part(struct gpt2_cursor *cur, const struct rows_file *f, const struct rows_chunk *c, uint32_t from,
                                  uint32_t end, const uint16_t *when, struct rows_block *out)
{
    const uint32_t before = out->n;
    if (from == end)
        return AREA_OK;
    if (gpt2_scan(cur, c->at + from, c->at + end, copy_keys, out) != 0) {
        const enum gpt2_err_code e = gpt2_cursor_error(cur)->code;
        return e == GPT2_E_NOMEM ? AREA_NO_MEMORY : e == GPT2_E_IO ? AREA_IO_ERROR : AREA_DATA_ERROR;
    }
    if (out->n - before != end - from)
        return AREA_DATA_ERROR;
    for (uint32_t i = from; i < end; i++)
        out->place[before + i - from] = (uint16_t)i;
    if (when == NULL)
        return AREA_OK;
    uint32_t n = before;
    for (uint32_t i = from; i < end; i++) {
        out->key[n] = out->key[before + i - from];
        out->place[n] = (uint16_t)i;
        out->bucket[n] = when[i];
        n += (uint32_t)in_window(f, when[i]);
    }
    out->n = n;
    return AREA_OK;
}

enum area_status rows_read(const struct rows_plan *p, size_t chunk, const uint16_t *when, int keys, struct rows_block *out)
{
    const struct rows_chunk *c = &p->chunk[chunk];
    const struct rows_file *f = &p->set.file[c->file];
    out->n = 0u;
    out->keys = keys;
    if (!keys) {
        for (uint32_t i = 0u; i < c->n; i++) {
            out->place[out->n] = (uint16_t)i;
            out->bucket[out->n] = when != NULL ? when[i] : 0u;
            out->n += (uint32_t)(when == NULL || in_window(f, when[i]));
        }
        return out->n != c->hits ? AREA_DATA_ERROR : AREA_OK;
    }
    struct gpt2_cursor *cur = gpt2_cursor_acquire(f->tf->v2);
    if (cur == NULL)
        return AREA_NO_MEMORY;
    enum area_status st = AREA_OK;
    uint32_t from = 0u, end = 0u; /* what is read next: blocks of FOR64_BLOCK keys that have rows in the window, in a row */
    for (uint32_t at = 0u, next; st == AREA_OK && at < c->n; at = next) {
        next = at + FOR64_BLOCK - (uint32_t)((c->at + at) % FOR64_BLOCK);
        next = next < c->n ? next : c->n;
        int any = when == NULL || !f->by_time;
        for (uint32_t i = at; !any && i < next; i++)
            any = in_window(f, when[i]);
        if (any && end != at) {
            st = read_part(cur, f, c, from, end, when, out);
            from = at;
        }
        end = any ? next : end;
    }
    if (st == AREA_OK)
        st = read_part(cur, f, c, from, end, when, out);
    gpt2_cursor_release(cur);
    return st == AREA_OK && out->n != c->hits ? AREA_DATA_ERROR : st;
}
