/* mapstats.c: the numbers declared in mapstats.h, by reading all points in the order of their codes. */
#include "mapstats.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "for64.h"
#include "gpt2.h"
#include "parallel.h"
#include "radix.h"
#include "sys.h"

_Static_assert(sizeof(struct mapstats_notes) == MAPSTATS_NOTES_SIZE, "notes without padding");

/* ---- From notes to statistics ---- */

/* The view box leaves out 5% of the points on each side. */
static uint64_t edge_rank(unsigned edge, uint64_t count)
{
    return edge < 2u ? count / 20u : count - 1u - count / 20u;
}

/* The most points a pixel can have, by the notes about its zoom: exactly its points if it is listed. */
static uint64_t at_most(const struct mapstats_zoom *n, uint64_t pixel)
{
    for (unsigned k = 0u; k < MAPSTATS_PEAKS; k++) {
        if (n->pixel[k] == pixel && n->count[k] > 0u)
            return n->count[k];
    }
    return n->rest;
}

/* 1 if two edges of one axis count the same points where their buckets meet. */
static int edges_agree(const struct mapstats_edge *a, const struct mapstats_edge *b)
{
    const struct mapstats_edge *low = a->first <= b->first ? a : b, *high = low == a ? b : a;
    uint64_t seen = low->before;
    for (uint32_t i = 0u; i <= MAPSTATS_NEAR; i++) {
        const uint64_t at = low->first + i;
        if (at == high->first && seen != high->before)
            return 0;
        if (i < MAPSTATS_NEAR && at >= high->first && low->near[i] != high->near[at - high->first])
            return 0;
        seen += i < MAPSTATS_NEAR ? low->near[i] : 0u;
    }
    return low->first + MAPSTATS_NEAR >= high->first || seen <= high->before;
}

int mapstats_from_notes(const struct mapstats_notes *notes, struct build_header *h)
{
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++) {
        const struct mapstats_zoom *n = &notes->zoom[z];
        uint64_t most = 0u, left = h->count, together = 0u; /* the listed pixels inside one pixel of the zoom before */
        for (unsigned k = 0u; k < MAPSTATS_PEAKS; k++) {
            if (n->count[k] > left || (n->count[k] == 0u && n->pixel[k] != 0u) || (z < GEO_MAX_ZOOM && n->pixel[k] >> (16u + 2u * z) != 0u) ||
                (k > 0u && n->count[k] > 0u && (n->count[k - 1u] == 0u || n->pixel[k - 1u] >= n->pixel[k])))
                return 1;
            together = (k > 0u && n->pixel[k] >> 2 == n->pixel[k - 1u] >> 2 ? together : 0u) + n->count[k];
            if (z > 0u && n->count[k] > 0u && together > at_most(&notes->zoom[z - 1u], n->pixel[k] >> 2))
                return 1;
            left -= n->count[k];
            most = n->count[k] > most ? n->count[k] : most;
        }
        if (most < n->rest || most == 0u || n->rest > left || (n->rest == 0u) != (left == 0u))
            return 1;
        h->max_pixel_count[z] = most;
    }
    uint32_t view[4];
    for (unsigned e = 0u; e < 4u; e++) {
        const struct mapstats_edge *n = &notes->edge[e];
        const uint64_t rank = edge_rank(e, h->count);
        uint64_t seen = n->before;
        if (n->first > MAPSTATS_BUCKETS - MAPSTATS_NEAR || seen > rank)
            return 1;
        view[e] = MAPSTATS_BUCKETS;
        for (uint32_t b = 0u; b < MAPSTATS_NEAR; b++) {
            if (n->near[b] > h->count - seen)
                return 1;
            seen += n->near[b];
            if (seen > rank && view[e] == MAPSTATS_BUCKETS)
                view[e] = (uint32_t)n->first + b;
        }
        if (view[e] == MAPSTATS_BUCKETS)
            return 1;
    }
    if (!edges_agree(&notes->edge[0], &notes->edge[2]) || !edges_agree(&notes->edge[1], &notes->edge[3]))
        return 1;
    h->view_min_x = view[0] << 16;
    h->view_min_y = view[1] << 16;
    h->view_max_x = (view[2] << 16) | 0xFFFFu;
    h->view_max_y = (view[3] << 16) | 0xFFFFu;
    return 0;
}

#ifndef GPSTILES_WASM
/* ---- Reading points ---- */

unsigned mapstats_parts = 0u;

struct peak {
    uint64_t count, pixel;
};

/* What points show that are read in the order of their codes. */
struct tally {
    uint64_t count;
    uint64_t along[2][MAPSTATS_BUCKETS];                    /* points per bucket of x and of y */
    struct peak top[GEO_MAX_ZOOM + 1][MAPSTATS_PEAKS + 1u]; /* the densest pixels, the densest first */
};

struct reading {
    const struct tilefile *const *files;
    uint32_t n;
    const struct tilefile *rollup;
    uint64_t covers;
};

/* The points of all files on one piece of the curve: one job. */
struct share {
    const struct reading *r;
    uint64_t from, to; /* codes from `from` on, below `to` */
    int last;          /* no `to`: up to the end */
    int rc;
    struct tally t; /* without the first and the last pixel of each zoom, which can go on in the shares beside this one */
    uint64_t first_code, last_code;
    uint64_t first[GEO_MAX_ZOOM + 1]; /* points in the first pixel; 0: it goes on to the end */
    uint64_t since[GEO_MAX_ZOOM + 1]; /* points before the last pixel */
};

/* One file, a block at a time. */
struct source {
    const struct tilefile *tf;
    uint64_t at, end; /* points not read yet */
    uint64_t *codes;
    size_t pos, have;
};

static void note_peak(struct peak top[MAPSTATS_PEAKS + 1u], uint64_t count, uint64_t pixel)
{
    unsigned k = MAPSTATS_PEAKS + 1u; /* of two pixels alike, the first on the curve: the same choice however many threads */
    while (k > 0u && (count > top[k - 1u].count || (count == top[k - 1u].count && pixel < top[k - 1u].pixel)))
        k--;
    if (k > MAPSTATS_PEAKS)
        return;
    memmove(top + k + 1u, top + k, (MAPSTATS_PEAKS - k) * sizeof *top);
    top[k] = (struct peak){count, pixel};
}

/* All points of a pixel have been seen. */
static void end_pixel(struct tally *t, unsigned z, uint64_t count, uint64_t pixel)
{
    if (z == 8u) { /* as wide and as high as a bucket */
        uint32_t x = 0u, y = 0u;
        geo_split(pixel << 32, &x, &y);
        t->along[0][x >> 16] += count;
        t->along[1][y >> 16] += count;
    }
    if (count >= t->top[z][MAPSTATS_PEAKS].count)
        note_peak(t->top[z], count, pixel);
}

static void take_codes(struct share *s, const uint64_t *codes, size_t n)
{
    if (s->t.count == 0u && n > 0u)
        s->first_code = s->last_code = codes[0];
    uint64_t last = s->last_code;
    for (size_t i = 0u; i < n; i++) {
        const uint64_t changed = codes[i] ^ last;
        if (changed == 0u)
            continue;
        const unsigned bit = 63u - (unsigned)__builtin_clzll(changed);
        const uint64_t at = s->t.count + i;
        for (unsigned z = GEO_MAX_ZOOM + 1u; z-- > 0u && bit + 2u * z >= 48u;) { /* the zooms at which it is another pixel */
            if (s->first[z] == 0u)
                s->first[z] = at;
            else
                end_pixel(&s->t, z, at - s->since[z], last >> (48u - 2u * z));
            s->since[z] = at;
        }
        last = codes[i];
    }
    s->last_code = last;
    s->t.count += n;
}

/* Why a cursor couldn't read: -2 (no memory), -1 (damaged), or MAPSTATS_UNREADABLE minus the errno. */
static int unread(const struct gpt2_cursor *c)
{
    const struct gpt2_error *e = gpt2_cursor_error(c);
    return e->code == GPT2_E_NOMEM ? -2 : e->code == GPT2_E_IO ? MAPSTATS_UNREADABLE - e->sys_errno : -1;
}

/* The place of the first point whose code isn't below `code`. */
static int place_of(const struct tilefile *tf, uint64_t code, uint64_t *place)
{
    struct gpt2_cursor *c = gpt2_cursor_acquire(tf->v2);
    int rc = c == NULL ? -2 : gpt2_lower_bound(c, 0u, tf->header.count, code, place, NULL) != 0 ? unread(c) : 0;
    gpt2_cursor_release(c);
    return rc;
}

static int refill(struct source *f)
{
    f->pos = f->have = 0u;
    if (f->at == f->end)
        return 0;
    struct gpt2_cursor *c = gpt2_cursor_acquire(f->tf->v2);
    int rc = c == NULL ? -2 : gpt2_read_block_keys(c, f->at / FOR64_SUPER, f->codes, &f->have) != 0 ? unread(c) : 0;
    gpt2_cursor_release(c);
    if (rc != 0)
        return rc;
    f->pos = (size_t)(f->at % FOR64_SUPER);
    if (f->have - f->pos > f->end - f->at)
        f->have = f->pos + (size_t)(f->end - f->at);
    f->at += f->have - f->pos;
    return 0;
}

/* Merges sorted pieces that follow each other in a; end[i] is where piece i ends. b is as long. Returns the one of the two
 * that holds the result. */
static uint64_t *merge_pieces(uint64_t *a, uint64_t *b, size_t *end, size_t pieces)
{
    while (pieces > 1u) {
        size_t from = 0u, made = 0u;
        for (size_t p = 0u; p < pieces; p += 2u) {
            const size_t mid = end[p], stop = p + 1u < pieces ? end[p + 1u] : mid;
            size_t i = from, j = mid, o = from;
            while (i < mid && j < stop) {
                const int second = a[j] < a[i];
                b[o++] = second ? a[j] : a[i];
                j += (size_t)second;
                i += (size_t)!second;
            }
            memcpy(b + o, a + i, (mid - i) * sizeof *a);
            memcpy(b + o + (mid - i), a + j, (stop - j) * sizeof *a);
            end[made++] = from = stop;
        }
        pieces = made;
        uint64_t *t = a;
        a = b;
        b = t;
    }
    return a;
}

/* 0 if the next n codes of the rollup are these, -3 if not, or as unread(). */
static int compare_rollup(struct source *f, const uint64_t *codes, size_t n)
{
    while (n > 0u) {
        const int rc = f->pos == f->have ? refill(f) : 0;
        if (rc != 0)
            return rc;
        size_t m = f->have - f->pos < n ? f->have - f->pos : n;
        if (m == 0u || memcmp(f->codes + f->pos, codes, m * sizeof *codes) != 0)
            return -3;
        f->pos += m;
        codes += m;
        n -= m;
    }
    return 0;
}

static int read_share(struct share *s)
{
    const struct reading *r = s->r;
    const uint32_t sources = r->n + (r->rollup != NULL ? 1u : 0u);
    const size_t room = (size_t)r->n * FOR64_SUPER;
    struct source src[MAPSTATS_MAX_FILES + 1u];
    uint64_t *codes = sys_malloc(((size_t)sources * FOR64_SUPER + 2u * room) * sizeof *codes);
    if (codes == NULL)
        return -2;
    uint64_t *batch = codes + (size_t)sources * FOR64_SUPER, *spare = batch + room;
    int rc = 0;
    for (uint32_t i = 0u; i < sources && rc == 0; i++) {
        struct source *f = &src[i];
        *f = (struct source){.tf = i < r->n ? r->files[i] : r->rollup, .codes = codes + (size_t)i * FOR64_SUPER};
        f->end = f->tf->header.count;
        if (s->from != 0u)
            rc = place_of(f->tf, s->from, &f->at);
        if (!s->last && rc == 0)
            rc = place_of(f->tf, s->to, &f->end);
    }
    while (rc == 0) {
        /* The codes up to the smallest last one of the blocks at hand are all at hand. */
        uint64_t upto = UINT64_MAX;
        int more = 0;
        for (uint32_t i = 0u; i < r->n && rc == 0; i++) {
            if (src[i].pos == src[i].have)
                rc = refill(&src[i]);
            if (rc == 0 && src[i].have > 0u) {
                more = 1;
                upto = src[i].codes[src[i].have - 1u] < upto ? src[i].codes[src[i].have - 1u] : upto;
            }
        }
        if (rc != 0 || !more)
            break;
        size_t len = 0u, pieces = 0u, end[MAPSTATS_MAX_FILES + 1u];
        for (unsigned part = 0u; part < 2u; part++) { /* first the files the rollup stands for */
            for (uint32_t i = 0u; i < r->n; i++) {
                struct source *f = &src[i];
                if (((r->covers >> i) & 1u) == part || f->pos == f->have)
                    continue;
                size_t lo = f->pos, hi = f->have;
                if (f->codes[hi - 1u] <= upto)
                    lo = hi;
                while (lo < hi) {
                    const size_t mid = lo + (hi - lo) / 2u;
                    if (f->codes[mid] <= upto)
                        lo = mid + 1u;
                    else
                        hi = mid;
                }
                if (lo == f->pos)
                    continue;
                memcpy(batch + len, f->codes + f->pos, (lo - f->pos) * sizeof *batch);
                end[pieces++] = len += lo - f->pos;
                f->pos = lo;
            }
            uint64_t *merged = merge_pieces(batch, spare, end, pieces);
            if (merged != batch) {
                spare = batch;
                batch = merged;
            }
            pieces = len > 0u ? 1u : 0u;
            end[0] = len;
            if (part == 0u && r->rollup != NULL)
                rc = compare_rollup(&src[r->n], batch, len);
        }
        take_codes(s, batch, len);
    }
    if (rc == 0 && r->rollup != NULL && (src[r->n].pos != src[r->n].have || src[r->n].at != src[r->n].end))
        rc = -3;
    free(codes);
    return rc;
}

static void share_job(void *ctx, size_t i)
{
    struct share *s = ((struct share **)ctx)[i];
    s->rc = read_share(s);
}

static int by_code(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

/* Adds what the shares saw, in the order of the curve. */
static void join_shares(struct share *const *share, unsigned n, struct tally *t)
{
    struct peak open[GEO_MAX_ZOOM + 1]; /* the pixel in which the points so far end */
    memset(open, 0, sizeof open);
    for (unsigned k = 0u; k < n; k++) {
        const struct share *s = share[k];
        if (s->t.count == 0u)
            continue;
        t->count += s->t.count;
        for (unsigned b = 0u; b < MAPSTATS_BUCKETS; b++) {
            t->along[0][b] += s->t.along[0][b];
            t->along[1][b] += s->t.along[1][b];
        }
        for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++) {
            const unsigned shift = 48u - 2u * z;
            for (unsigned i = 0u; i <= MAPSTATS_PEAKS && s->t.top[z][i].count > 0u; i++)
                note_peak(t->top[z], s->t.top[z][i].count, s->t.top[z][i].pixel);
            if (open[z].count > 0u && open[z].pixel != s->first_code >> shift) {
                end_pixel(t, z, open[z].count, open[z].pixel);
                open[z].count = 0u;
            }
            open[z].pixel = s->first_code >> shift;
            if (s->first[z] != 0u) {
                end_pixel(t, z, open[z].count + s->first[z], open[z].pixel);
                open[z] = (struct peak){s->t.count - s->since[z], s->last_code >> shift};
            } else {
                open[z].count += s->t.count;
            }
        }
    }
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM && t->count > 0u; z++)
        end_pixel(t, z, open[z].count, open[z].pixel);
}

/* Reads every point of the files into *t, which is all zeros. Returns 0, -3 (the rollup has other points), or as unread(). */
static int read_points(const struct reading *r, struct tally *t)
{
    enum { PER_SHARE = 64 };
    uint64_t blocks = 0u, sample[RADIX_MAX_THREADS * PER_SHARE + MAPSTATS_MAX_FILES];
    for (uint32_t i = 0u; i < r->n; i++)
        blocks += gpt2_block_count(r->files[i]->v2);
    unsigned shares = mapstats_parts != 0u ? mapstats_parts : radix_default_threads();
    if (mapstats_parts == 0u && shares > blocks / 64u + 1u) /* some milliseconds of work for each */
        shares = (unsigned)(blocks / 64u) + 1u;
    /* Every so many blocks one block's first code: between two of these lie about as many points as between two others. */
    const uint64_t step = blocks / (shares * PER_SHARE) + 1u;
    size_t samples = 0u;
    for (uint32_t i = 0u; i < r->n; i++) {
        for (uint64_t b = step / 2u; b < gpt2_block_count(r->files[i]->v2); b += step)
            sample[samples++] = gpt2_block_first_key(r->files[i]->v2, b);
    }
    qsort(sample, samples, sizeof *sample, by_code);

    struct share *share[RADIX_MAX_THREADS] = {NULL};
    int rc = 0;
    for (unsigned k = 0u; k < shares && rc == 0; k++) {
        share[k] = sys_calloc(1u, sizeof *share[k]);
        if (share[k] == NULL) {
            rc = -2;
            break;
        }
        share[k]->r = r;
        share[k]->last = k + 1u == shares;
        if (k > 0u)
            share[k]->from = share[k - 1u]->to = samples > 0u ? sample[k * samples / shares] : 0u;
    }
    if (rc == 0)
        parallel_run(shares, share_job, share);
    for (unsigned k = 0u; k < shares && rc == 0; k++)
        rc = share[k]->rc;
    if (rc == 0)
        join_shares(share, shares, t);
    for (unsigned k = 0u; k < shares; k++)
        free(share[k]);
    return rc;
}

/* ---- Notes ---- */

static uint32_t bucket_of_rank(const uint64_t *hist, uint64_t rank)
{
    uint64_t seen = 0u;
    uint32_t b = 0u;
    for (; b < MAPSTATS_BUCKETS - 1u; b++) {
        seen += hist[b];
        if (seen > rank)
            break;
    }
    return b;
}

int mapstats_count_start(struct mapstats_count *c)
{
    *c = (struct mapstats_count){.hist = sys_calloc(2u * MAPSTATS_BUCKETS, sizeof *c->hist)};
    return c->hist == NULL ? -1 : 0;
}

/* The pixels that end between the last code and one that differs from it in the bits `changed`. */
static void count_pixels(struct mapstats_count *c, struct build_header *h, uint64_t changed)
{
    const unsigned bit = 63u - (unsigned)__builtin_clzll(changed);
    uint32_t x = 0u, y = 0u;
    geo_split(c->last, &x, &y);
    if (c->since[GEO_MAX_ZOOM] == 0u) { /* the first ones */
        h->min_x = h->max_x = x;
        h->min_y = h->max_y = y;
    }
    h->min_x = x < h->min_x ? x : h->min_x;
    h->max_x = x > h->max_x ? x : h->max_x;
    h->min_y = y < h->min_y ? y : h->min_y;
    h->max_y = y > h->max_y ? y : h->max_y;
    for (unsigned z = GEO_MAX_ZOOM + 1u; z-- > 0u && bit + 2u * z >= 48u;) { /* a pixel is the first 2 (z + 8) bits */
        const uint64_t points = h->count - c->since[z];
        c->since[z] = h->count;
        h->max_pixel_count[z] = points > h->max_pixel_count[z] ? points : h->max_pixel_count[z];
        if (z == 8u) { /* as wide and as high as a bucket */
            c->hist[x >> 16] += points;
            c->hist[MAPSTATS_BUCKETS + (y >> 16)] += points;
        }
    }
}

void mapstats_count_point(struct mapstats_count *c, struct build_header *h, uint64_t code)
{
    if (h->count > 0u && code != c->last)
        count_pixels(c, h, code ^ c->last);
    c->last = code;
    h->count++;
}

/* The view box is the middle 90% of the points on each axis (DESIGN §9.3: 98% let GeoLife's travels set the view). */
void mapstats_count_end(struct mapstats_count *c, struct build_header *h)
{
    if (h->count > 0u) {
        const uint64_t cut = h->count / 20u, *hist_y = c->hist + MAPSTATS_BUCKETS;
        count_pixels(c, h, UINT64_MAX);
        h->view_min_x = bucket_of_rank(c->hist, cut) << 16;
        h->view_min_y = bucket_of_rank(hist_y, cut) << 16;
        h->view_max_x = bucket_of_rank(c->hist, h->count - 1u - cut) << 16 | 0xFFFFu;
        h->view_max_y = bucket_of_rank(hist_y, h->count - 1u - cut) << 16 | 0xFFFFu;
    }
    free(c->hist);
    c->hist = NULL;
}

static void write_notes(const struct tally *t, struct mapstats_notes *notes)
{
    memset(notes, 0, sizeof *notes);
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++) {
        struct mapstats_zoom *n = &notes->zoom[z];
        n->rest = t->top[z][MAPSTATS_PEAKS].count;
        for (unsigned i = 0u; i < MAPSTATS_PEAKS && t->top[z][i].count > 0u; i++) {
            unsigned k = i;
            for (; k > 0u && n->pixel[k - 1u] > t->top[z][i].pixel; k--) {
                n->pixel[k] = n->pixel[k - 1u];
                n->count[k] = n->count[k - 1u];
            }
            n->pixel[k] = t->top[z][i].pixel;
            n->count[k] = t->top[z][i].count;
        }
    }
    for (unsigned e = 0u; e < 4u; e++) {
        struct mapstats_edge *n = &notes->edge[e];
        const uint64_t *hist = t->along[e & 1u];
        const uint32_t b = bucket_of_rank(hist, edge_rank(e, t->count)), half = MAPSTATS_NEAR / 2u;
        n->first = b < half ? 0u : b - half > MAPSTATS_BUCKETS - MAPSTATS_NEAR ? MAPSTATS_BUCKETS - MAPSTATS_NEAR : b - half;
        for (uint32_t i = 0u; i < n->first; i++)
            n->before += hist[i];
        memcpy(n->near, hist + n->first, sizeof n->near);
    }
}

/* How many points of the files, whose tally is t, are in a pixel. The tally knows it if the pixel is among their densest;
 * else it is looked up in each file. */
static int points_in(const struct tally *t, unsigned z, uint64_t pixel, const struct tilefile *const *files, uint32_t n,
                     uint64_t *count)
{
    *count = 0u;
    for (unsigned i = 0u; i <= MAPSTATS_PEAKS; i++) {
        *count = t->top[z][i].count;
        if (*count == 0u || t->top[z][i].pixel == pixel) /* 0: that were all pixels they have */
            return 0;
    }
    *count = 0u;
    const unsigned shift = 48u - 2u * z;
    const uint64_t next = (pixel + 1u) << shift;
    for (uint32_t i = 0u; i < n; i++) {
        uint64_t from = 0u, to = files[i]->header.count;
        int rc = place_of(files[i], pixel << shift, &from);
        if (rc == 0 && next != 0u)
            rc = place_of(files[i], next, &to);
        if (rc != 0 || to < from)
            return rc != 0 ? rc : -1;
        *count += to - from;
    }
    return 0;
}

/* Takes the points of some files, whose tally is t, to those the notes are about, or away from them. Returns 0, 1 if those
 * points can't have been among them, or as unread(). */
static int change_notes(struct mapstats_notes *notes, const struct tally *t, const struct tilefile *const *files, uint32_t n,
                        int away)
{
    int wrong = 0;
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++) {
        struct mapstats_zoom *zn = &notes->zoom[z];
        for (unsigned i = 0u; i <= MAPSTATS_PEAKS; i++) { /* the densest pixel that isn't noted: one of these */
            unsigned k = 0u;
            while (k < MAPSTATS_PEAKS && (zn->count[k] == 0u || zn->pixel[k] != t->top[z][i].pixel))
                k++;
            if (k == MAPSTATS_PEAKS) {
                wrong |= away && t->top[z][i].count > zn->rest;
                zn->rest += away ? 0u : t->top[z][i].count;
                break;
            }
        }
        unsigned kept = 0u;
        for (unsigned k = 0u; k < MAPSTATS_PEAKS && zn->count[k] > 0u; k++) {
            const uint64_t pixel = zn->pixel[k];
            uint64_t count = zn->count[k], theirs = 0u;
            const int rc = points_in(t, z, pixel, files, n, &theirs);
            if (rc != 0)
                return rc;
            if (away && theirs > count)
                return 1;
            count = away ? count - theirs : count + theirs;
            zn->pixel[k] = zn->count[k] = 0u;
            if (count > 0u) {
                zn->pixel[kept] = pixel;
                zn->count[kept++] = count;
            }
        }
    }
    for (unsigned e = 0u; e < 4u; e++) {
        struct mapstats_edge *en = &notes->edge[e];
        const uint64_t *hist = t->along[e & 1u];
        for (uint32_t b = 0u; b < en->first + MAPSTATS_NEAR; b++) {
            uint64_t *to = b < en->first ? &en->before : &en->near[b - en->first];
            wrong |= away && hist[b] > *to;
            *to = away ? *to - hist[b] : *to + hist[b];
        }
    }
    return wrong;
}

/* ---- Statistics ---- */

static void set_err(char *err, size_t cap, const char *text)
{
    if (err != NULL && cap > 0u)
        snprintf(err, cap, "%s", text);
}

/* The count and the bounds of all files, from their headers. */
static void add_headers(const struct tilefile *const *files, uint32_t n, struct build_header *h)
{
    memset(h, 0, sizeof *h);
    for (uint32_t i = 0u; i < n; i++) {
        const struct build_header *f = &files[i]->header;
        if (f->count > 0u && h->count == 0u) {
            h->min_x = f->min_x;
            h->min_y = f->min_y;
        }
        if (f->count == 0u)
            continue;
        h->count += f->count;
        h->min_x = f->min_x < h->min_x ? f->min_x : h->min_x;
        h->min_y = f->min_y < h->min_y ? f->min_y : h->min_y;
        h->max_x = f->max_x > h->max_x ? f->max_x : h->max_x;
        h->max_y = f->max_y > h->max_y ? f->max_y : h->max_y;
    }
}

int mapstats_read_all(const struct tilefile *const *files, uint32_t n, const struct tilefile *rollup, uint64_t covers,
                      const struct mapstats_notes *check, struct mapstats_notes *notes, struct build_header *h, char *err,
                      size_t err_cap)
{
    const struct reading r = {.files = files, .n = n, .rollup = rollup, .covers = rollup != NULL ? covers : 0u};
    struct tally *t = n > MAPSTATS_MAX_FILES ? NULL : sys_calloc(1u, sizeof *t);
    int rc = t == NULL ? -2 : read_points(&r, t);
    if (rc == 0) {
        add_headers(files, n, h);
        write_notes(t, notes);
        if (h->count != t->count || mapstats_from_notes(notes, h) != 0)
            rc = -1;
    }
    if (rc == 0 && check != NULL) { /* take all points away: nothing is left of true notes */
        struct mapstats_notes left = *check;
        struct build_header same = *h;
        const int got = mapstats_from_notes(check, &same) != 0 ? 1 : change_notes(&left, t, files, n, 1);
        for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++)
            left.zoom[z].rest = 0u;
        for (unsigned e = 0u; e < 4u; e++)
            left.edge[e].first = 0u;
        unsigned char remains = 0u; /* of all numbers: nothing, if they are true */
        for (size_t i = 0u; i < sizeof left; i++)
            remains |= ((const unsigned char *)&left)[i];
        rc = got < 0 ? got : got > 0 || remains != 0u ? -4 : 0;
    }
    free(t);
    if (rc <= MAPSTATS_UNREADABLE && err != NULL && err_cap > 0u) {
        snprintf(err, err_cap, "a segment or the rollup can't be read: %s", strerror(MAPSTATS_UNREADABLE - rc));
        return rc;
    }
    set_err(err, err_cap,
            rc == -1   ? "a segment or the rollup is damaged"
            : rc == -2 ? "out of memory while reading all points"
            : rc == -3 ? "the rollup's points aren't those of its segments"
            : rc == -4 ? "the manifest's notes about its densest pixels or view box are wrong"
                       : "");
    return rc == -4 ? -3 : rc;
}

int mapstats_change(const struct tilefile *const *files, const unsigned char *fresh, uint32_t n,
                    const struct tilefile *const *gone, uint32_t gone_n, const struct mapstats_notes *known,
                    uint64_t known_count, struct mapstats_notes *notes, struct build_header *h)
{
    const struct tilefile *part[2][MAPSTATS_MAX_FILES]; /* those that came, those that went */
    uint32_t parts[2] = {0u, 0u};
    if (known == NULL || n > MAPSTATS_MAX_FILES || gone_n > MAPSTATS_MAX_FILES)
        return 1;
    add_headers(files, n, h);
    *notes = *known;
    for (uint32_t i = 0u; i < n; i++) {
        if (fresh[i]) {
            part[0][parts[0]++] = files[i];
            known_count += files[i]->header.count;
        }
    }
    for (uint32_t i = 0u; i < gone_n; i++) {
        part[1][parts[1]++] = gone[i];
        known_count -= gone[i]->header.count;
    }
    int rc = known_count != h->count;
    for (int away = 0; away < 2 && rc == 0; away++) {
        if (parts[away] == 0u)
            continue;
        const struct reading r = {.files = part[away], .n = parts[away]};
        struct tally *t = sys_calloc(1u, sizeof *t);
        rc = t == NULL || read_points(&r, t) != 0 || change_notes(notes, t, part[away], parts[away], away) != 0;
        free(t);
    }
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++) { /* a pixel that isn't listed has no more than all points that aren't */
        uint64_t left = h->count;
        for (unsigned k = 0u; k < MAPSTATS_PEAKS; k++)
            left -= notes->zoom[z].count[k];
        if (notes->zoom[z].rest > left)
            notes->zoom[z].rest = left;
    }
    return rc != 0 ? 1 : mapstats_from_notes(notes, h);
}
#endif
