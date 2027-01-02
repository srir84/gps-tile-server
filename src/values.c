/* values.c: numbers as bit slices, and questions about them (values.h). A frame of 64 numbers of w bits is w words of 64 bits: word b has bit b of
 * each number. So a set of points is a word, too, and nothing has to be unpacked: sums are counted bits, comparisons are a few logic operations. */
#include "values.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "bits.h"
#include "cache.h"
#include "gpt2.h"
#include "remote.h"
#include "sys.h"
#include "tracks.h"

#define MIXED 128u /* in a frame's byte: some of its points have no value, and theirs is 0 */
#define MANY 131072u /* bytes of blocks that are read at once */
#define FEW 4u     /* so many points of a group are added sooner one by one, once their frame's numbers are unpacked */
#define QUICK 32u  /* what each point costs in a frame whose points go to several groups, in numbers to look at */
#define LOAD 8192u /* what it costs to get a block, in numbers that could be looked at meanwhile: the same in or out of the cache, so that a question always costs the same */
#define NAME 64u   /* what it costs to find a frame's points that have the same name */
#define NO_SUCH_NAME "a value stands for a name that isn't there"
#define NO_SUCH_VALUE "a value that its column can't have"

static uint32_t load32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t load64(const unsigned char *p)
{
    return (uint64_t)load32(p) | (uint64_t)load32(p + 4) << 32;
}

static uint32_t bits_of(uint32_t v)
{
    uint32_t bits = 0u;
    for (; v != 0u; v >>= 1)
        bits++;
    return bits;
}

/* ---- Blocks */

/* The numbers of a frame are base + x, or if some points have no value: base + x - 1, and none for x = 0. */
struct frame {
    const unsigned char *w; /* x as `bits` words of 8 bytes */
    uint32_t bits, base, up;
    uint64_t all; /* a bit for each point */
};

/* Where a reader of a block's frames is. They are quickest in order. */
struct frames {
    const unsigned char *bytes; /* NULL: all numbers are e.least */
    struct values_entry e;
    uint32_t n;      /* points */
    uint32_t wide;   /* bits of a frame's base */
    uint32_t next;   /* the words of this frame begin at `at` */
    size_t at;
    uint32_t number; /* `f` is this frame, or UINT32_MAX */
    struct frame f;
    unsigned char last[256]; /* the words of a frame with fewer points, filled up */
};

static uint32_t frames_of(uint32_t n)
{
    return (n + VALUES_FRAME - 1u) / VALUES_FRAME;
}

static size_t bases_bytes(uint32_t frames, uint32_t wide)
{
    return (frames * wide + 7u) / 8u;
}

SELDOM void values_pack(const uint32_t *v, size_t n, int category, unsigned char *out, struct values_entry *e)
{
    *e = (struct values_entry){.least = UINT32_MAX};
    for (size_t i = 0u; i < n; i++) {
        if (v[i] == 0u) {
            e->none++;
            continue;
        }
        e->least = v[i] < e->least ? v[i] : e->least;
        e->most = v[i] > e->most ? v[i] : e->most;
        e->sum = category ? e->sum | UINT64_C(1) << (v[i] - 1u) % 64u : e->sum + v[i];
    }
    if (e->none == n)
        e->least = 0u;
    if (e->least == e->most && (e->none == 0u || e->none == n))
        return;
    const uint32_t frames = frames_of((uint32_t)n), wide = bits_of(e->most - e->least);
    size_t at = frames + bases_bytes(frames, wide);
    memset(out, 0, at);
    for (uint32_t f = 0u; f < frames; f++, v += VALUES_FRAME) {
        const uint32_t points = f + 1u < frames ? VALUES_FRAME : (uint32_t)n - f * VALUES_FRAME;
        uint32_t lo = UINT32_MAX, hi = 0u, up = 0u, x[VALUES_FRAME] = {0u};
        for (uint32_t k = 0u; k < points; k++) {
            up |= v[k] == 0u;
            lo = v[k] != 0u && v[k] < lo ? v[k] : lo;
            hi = v[k] > hi ? v[k] : hi;
        }
        const uint32_t bits = hi == 0u ? 0u : bits_of(hi - lo + up), bit = f * wide, size = (points + 7u) / 8u;
        for (uint32_t k = 0u; k < points; k++)
            x[k] = v[k] == 0u ? 0u : v[k] - lo + up;
        out[f] = (unsigned char)(up * MIXED | bits);
        for (uint64_t base = hi == 0u ? 0u : (uint64_t)(lo - e->least) << bit % 8u, i = frames + bit / 8u; base != 0u; base >>= 8, i++)
            out[i] |= (unsigned char)base;
        for (uint32_t low = 0u; low < bits; low += 8u) {
            for (uint32_t j = 0u; j < size; j++) {
                uint64_t eight = 0u;
                for (uint32_t k = 0u; k < 8u; k++)
                    eight |= (uint64_t)(x[8u * j + k] >> low & 255u) << 8u * k;
                eight = flip8(eight);
                for (uint32_t b = low; b < bits && b < low + 8u; b++, eight >>= 8)
                    out[at + b * size + j] = (unsigned char)eight;
            }
        }
        at += bits * size;
    }
    e->size = (uint32_t)at;
    e->crc = (uint32_t)crc32(0u, out, (uInt)at);
}

/* How far above the block's least number a frame begins. */
static uint32_t base_of(const unsigned char *bytes, uint32_t frames, uint32_t f, uint32_t wide)
{
    const uint32_t bit = f * wide;
    return (uint32_t)(load64(bytes + frames + bit / 8u) >> bit % 8u & ((UINT64_C(1) << wide) - 1u));
}

int values_block_ok(const unsigned char *bytes, const struct values_entry *e, size_t n)
{
    const uint32_t frames = frames_of((uint32_t)n), apart = e->most - e->least, wide = bits_of(apart);
    size_t at = frames + bases_bytes(frames, wide);
    for (uint32_t f = 0u; f < frames && at <= e->size; f++) {
        const uint32_t bits = bytes[f] & 127u;
        const size_t points = f + 1u < frames ? VALUES_FRAME : n - f * (size_t)VALUES_FRAME;
        if (bits > bits_of(apart + bytes[f] / MIXED) || (bytes[f] >= MIXED && e->none == 0u) || base_of(bytes, frames, f, wide) > apart)
            return 0;
        at += bits * ((points + 7u) / 8u);
    }
    return at == e->size;
}

static void open_block(struct frames *b, const unsigned char *bytes, uint32_t n)
{
    b->bytes = bytes;
    b->n = n;
    b->wide = bits_of(b->e.most - b->e.least);
    b->next = b->number = UINT32_MAX;
}

static const struct frame *open_frame(struct frames *b, uint32_t number)
{
    if (b->number == number)
        return &b->f;
    b->number = number;
    const uint32_t frames = frames_of(b->n), points = number + 1u < frames ? VALUES_FRAME : b->n - number * VALUES_FRAME;
    b->f = (struct frame){.base = b->e.least, .up = b->e.least == 0u, .all = UINT64_MAX >> (VALUES_FRAME - points)};
    if (b->bytes == NULL)
        return &b->f;
    if (number < b->next) {
        b->next = 0u;
        b->at = frames + bases_bytes(frames, b->wide);
    }
    for (; b->next < number; b->next++)
        b->at += (b->bytes[b->next] & 127u) * 8u;
    b->f.up = b->bytes[number] / MIXED;
    b->f.bits = b->bytes[number] & 127u;
    b->f.base += base_of(b->bytes, frames, number, b->wide);
    b->f.w = b->bytes + b->at;
    if (points <= VALUES_FRAME - 8u) { /* its words are shorter */
        const uint32_t size = (points + 7u) / 8u;
        memset(b->last, 0, sizeof b->last);
        for (uint32_t w = 0u; w < b->f.bits; w++)
            memcpy(b->last + 8u * w, b->f.w + size * w, size);
        b->f.w = b->last;
    }
    return &b->f;
}

/* All 64 numbers of a frame. Returns 0, or 1 if one of them is larger than numbers can be: only wrong blocks have such. */
static int unpack_frame(const struct frame *f, uint32_t *out)
{
    memset(out, 0, VALUES_FRAME * sizeof *out);
    for (uint32_t low = 0u; low < f->bits; low += 8u) {
        const uint32_t slices = f->bits - low < 8u ? f->bits - low : 8u;
        for (uint32_t j = 0u; j < 8u; j++) {
            uint64_t eight = 0u;
            for (uint32_t b = 0u; b < slices; b++)
                eight |= (uint64_t)f->w[8u * (low + b) + j] << 8u * b;
            eight = flip8(eight);
            for (uint32_t k = 0u; k < 8u; k++)
                out[8u * j + k] |= (uint32_t)(eight >> 8u * k & 255u) << low;
        }
    }
    uint32_t over = 0u;
    for (uint32_t k = 0u; k < VALUES_FRAME; k++) {
        const uint32_t x = out[k], some = f->up == 0u || x != 0u;
        out[k] = some ? f->base + x - f->up : 0u;
        over |= some & (out[k] < f->base);
    }
    return (int)over;
}

void values_unpack(const unsigned char *bytes, const struct values_entry *e, size_t n, uint32_t *out)
{
    struct frames b = {.e = *e};
    uint32_t v[VALUES_FRAME];
    open_block(&b, e->size != 0u ? bytes : NULL, (uint32_t)n);
    for (size_t i = 0u; i < n; i += VALUES_FRAME) {
        (void)unpack_frame(open_frame(&b, (uint32_t)(i / VALUES_FRAME)), v); /* packed again, it isn't the same block */
        memcpy(out + i, v, (n - i < VALUES_FRAME ? n - i : VALUES_FRAME) * sizeof *v);
    }
}

/* ---- A frame's points */

static uint64_t slice(const struct frame *f, uint32_t b)
{
    return load64(f->w + 8u * b);
}

/* Those with a value. */
static uint64_t with_value(const struct frame *f)
{
    uint64_t any = 0u;
    if (f->up == 0u)
        return f->all;
    for (uint32_t b = 0u; b < f->bits; b++)
        any |= slice(f, b);
    return any;
}

/* Those with a number from lo to hi (1 or more). */
static uint64_t within(const struct frame *f, uint32_t lo, uint32_t hi)
{
    const uint32_t top = f->bits == 0u ? 0u : UINT32_MAX >> (32u - f->bits);
    if (top < f->up || hi < f->base || (uint64_t)lo + f->up > (uint64_t)f->base + top)
        return 0u;
    /* as x: from..to */
    const uint32_t from = lo > f->base ? lo - f->base + f->up : f->up;
    const uint32_t to = (uint64_t)hi + f->up < (uint64_t)f->base + top ? hi - f->base + f->up : top;
    if (from == 0u && to == top)
        return f->all;
    uint64_t less = 0u, more = 0u, low = f->all, high = f->all; /* low, high: equal to from, to in all bits so far */
    for (uint32_t b = f->bits; b-- > 0u;) {
        const uint64_t x = slice(f, b), l = (uint64_t)0u - (from >> b & 1u), h = (uint64_t)0u - (to >> b & 1u);
        less |= low & ~x & l;
        more |= high & x & ~h;
        low &= ~(x ^ l);
        high &= ~(x ^ h);
    }
    return f->all & ~(less | more);
}

/* The number of point k, and in *same all points that have it. */
static uint32_t number_at(const struct frame *f, uint32_t k, uint64_t *same)
{
    uint32_t x = 0u;
    *same = f->all;
    for (uint32_t b = 0u; b < f->bits; b++) {
        const uint64_t w = slice(f, b), bit = w >> k & 1u;
        x |= (uint32_t)bit << b;
        *same &= ~(w ^ ((uint64_t)0u - bit));
    }
    return f->up == 0u ? f->base + x : x == 0u ? 0u : f->base + x - 1u;
}

/* The least (turn = all bits) or largest (0) number of some points that have one. */
static uint32_t extreme(const struct frame *f, uint64_t points, uint64_t turn)
{
    uint32_t x = 0u;
    for (uint32_t b = f->bits; b-- > 0u;) {
        const uint64_t these = points & (slice(f, b) ^ turn);
        points = these != 0u ? these : points;
        x |= (uint32_t)((these != 0u) ^ (turn != 0u)) << b;
    }
    return f->base + x - f->up;
}

ALWAYS_INLINE uint32_t add_up(const struct frame *f, uint64_t points, uint64_t *with, uint64_t *sum, int hw)
{
    points &= with_value(f);
    const uint32_t n = COUNT_BITS(points, hw);
    uint64_t s = n * ((uint64_t)f->base - f->up);
    for (uint32_t b = 0u; b < f->bits; b++)
        s += (uint64_t)COUNT_BITS(points & slice(f, b), hw) << b;
    *with += n;
    *sum += s;
    return n;
}

#if ASKS_FOR_POPCNT
WITH_POPCNT static HOT uint32_t add_up_hw(const struct frame *f, uint64_t points, uint64_t *with, uint64_t *sum)
{
    return add_up(f, points, with, sum, 1);
}

static NOINLINE SELDOM uint32_t add_up_sw(const struct frame *f, uint64_t points, uint64_t *with, uint64_t *sum)
{
    return add_up(f, points, with, sum, 0);
}
#define ADD_UP(f, points, with, sum) (wm_has_hw_popcnt() ? add_up_hw(f, points, with, sum) : add_up_sw(f, points, with, sum))
#else
#define ADD_UP(f, points, with, sum) add_up(f, points, with, sum, HAS_POPCNT)
#endif

/* ---- Conditions */

enum says { NO, ALL, LOOK }; /* of some points: none of them, all of them, or each has to be looked at */

/* A column that the question needs, and where it stands in it. */
struct lane {
    const struct column *column;
    int asked;                        /* it has a condition: */
    const struct number_range *range; /* its number must lie in one of these */
    uint32_t ranges;
    uint64_t set; /* of a category's names in these ranges: as in values_entry.sum */
    enum says says;
    uint64_t page;                 /* the number of the page that is held, or UINT64_MAX */
    struct blkcache_entry *paged, *held;
    uint32_t at;                   /* entry `at` of the page begins at `off` */
    uint64_t off;
    int here, missed;              /* the block's bytes are here; the last one's weren't in the cache */
    struct blkcache_entry *many;   /* several blocks, or NULL: the file's bytes from many_at to before many_end */
    uint64_t many_at, many_end;
    struct frames b;
    uint64_t unpacked; /* values_read() has this frame's numbers here, counted from the file's first one; or UINT64_MAX */
    uint32_t number[VALUES_FRAME];
};

struct values_state {
    const struct values *vs;
    uint64_t block; /* the lanes stand at this one, or UINT64_MAX */
    uint32_t n;
    uint64_t follow; /* so many blocks after it are asked for, too */
    enum says says;
    uint32_t masked; /* `mask` has the points of this frame that all conditions let through, or UINT32_MAX */
    uint64_t mask;
    uint64_t first;        /* the group of this frame's first points, */
    uint32_t groups, small; /* how many groups there were so far (0, 1, or 2: several), and how often one had only a few points */
    uint64_t quick;        /* the frame, counted from the file's first one, whose numbers stand here; or UINT64_MAX */
    uint32_t number[VALUES_FRAME];
    uint32_t lanes;
    struct lane lane[COLUMNS_ROOM], *of, *by;
};

/* The first range that ends at `number` or later. */
static uint32_t first_range(const struct lane *l, uint32_t number)
{
    uint32_t lo = 0u, hi = l->ranges;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (l->range[mid].hi < number)
            lo = mid + 1u;
        else
            hi = mid;
    }
    return lo;
}

static SMALL enum says of_block(const struct lane *l, uint32_t n)
{
    const struct values_entry *const e = &l->b.e;
    const int none_ok = l->ranges != 0u && l->range[0].lo == 0u;
    int some = none_ok && e->none != 0u, all = none_ok || e->none == 0u;
    if (e->none != n) {
        const uint32_t i = first_range(l, e->least);
        const int touches = i < l->ranges && l->range[i].lo <= e->most;
        int covers = touches && l->range[i].lo <= e->least && l->range[i].hi >= e->most, meets = touches;
        if (l->column->category) {
            meets = meets && (e->sum & l->set) != 0u;
            covers = covers || (l->column->names <= 64u && (e->sum & ~l->set) == 0u);
        }
        some = some || meets;
        all = all && covers;
    }
    return !some ? NO : all ? ALL : LOOK;
}

/* The points of a frame that a condition lets through. *cost: one for each comparison of the whole frame. */
static uint64_t of_frame(const struct lane *l, const struct frame *f, uint64_t *cost)
{
    const uint64_t most = (uint64_t)f->base + (f->bits == 0u ? 0u : UINT32_MAX >> (32u - f->bits));
    uint64_t m = f->up != 0u && l->ranges != 0u && l->range[0].lo == 0u ? f->all & ~with_value(f) : 0u;
    for (uint32_t i = first_range(l, f->base != 0u ? f->base : 1u); i < l->ranges && l->range[i].lo <= most; i++, ++*cost)
        m |= within(f, l->range[i].lo != 0u ? l->range[i].lo : 1u, l->range[i].hi);
    return m;
}

/* ---- Reading */

static SMALL int damaged(struct gpt2_cursor *c, const char *what, uint64_t where)
{
    return gpt2_cursor_fail(c, GPT2_E_CORRUPT, 0, what, where);
}

static void let_go(struct blkcache_entry **e)
{
    blkcache_release(*e);
    *e = NULL;
}

/* A category's numbers from lo to hi, as in values_entry.sum */
static uint64_t set_of(uint32_t lo, uint32_t hi)
{
    const uint64_t set = hi - lo >= 63u ? UINT64_MAX : (UINT64_C(2) << (hi - lo)) - 1u;
    const uint32_t turn = (lo - 1u) % 64u;
    return set << turn | set >> (64u - turn) % 64u;
}

/* Whether a block of n points can be as its page says. */
static SMALL int entry_ok(const struct values_entry *e, const struct column *c, uint32_t n)
{
    const uint32_t with = n - e->none;
    if (e->none > n || e->most > column_most(c) || e->size > VALUES_BLOCK_BYTES || (e->size == 0u && e->crc != 0u))
        return 0;
    if (with == 0u)
        return e->size == 0u && e->least == 0u && e->most == 0u && e->sum == 0u;
    if (e->least == 0u || e->least > e->most || (e->size == 0u) != (e->none == 0u && e->least == e->most))
        return 0;
    if (c->category) {
        const uint64_t ends = set_of(e->least, e->least) | set_of(e->most, e->most);
        return (with > 1u || e->least == e->most) && wm_popcount64(e->sum) <= with && (e->sum & ends) == ends && (e->sum & ~set_of(e->least, e->most)) == 0u;
    }
    return values_add_up(with, e->least, e->most, e->sum);
}

/* What the pages say about block b in the lane's column. */
static APART SMALL int find_entry(struct values_ask *q, struct lane *l, uint64_t b)
{
    const struct values *const vs = q->state->vs;
    const uint32_t i = (uint32_t)(b % VALUES_PAGE_BLOCKS);
    const uint64_t page = (q->order == BY_TIME ? values_pages(vs->blocks[0], vs->columns.n) : vs->own) + b / VALUES_PAGE_BLOCKS * vs->columns.n + (uint64_t)(l->column - vs->columns.c);
    let_go(&l->held);
    l->here = 0;
    if (page != l->page) {
        const struct gpt2_piece piece = {BLKCACHE_VALUES_PAGE, page * 2u + (q->order == BY_TRACK), vs->pages + (page - vs->own) * VALUES_PAGE, VALUES_PAGE};
        let_go(&l->paged);
        l->page = UINT64_MAX;
        if (gpt2_absent(q->c, &piece)) { /* no values, so that nothing more is asked for as long as nobody knows where it is */
            l->b.e = (struct values_entry){.none = q->state->n};
            open_block(&l->b, NULL, q->state->n);
            return 0;
        }
        int fresh = 0;
        struct blkcache_entry *const got = gpt2_fetch(q->c, &piece, &fresh);
        if (got == NULL)
            return -1;
        const unsigned char *const p = blkcache_data(got);
        if (fresh && wm_seconds_crc((uint32_t)crc32(0u, p, VALUES_PAGE - 4u), vs->crc, page + 1u) != load32(p + VALUES_PAGE - 4u))
            return gpt2_wrong(q->c, &piece, got, 1, "a page of the values: CRC-32 mismatch");
        if (fresh && (load32(p + VALUES_PAGE - 8u) != 0u || load64(p) - vs->data > vs->end - vs->data)) /* its first block begins outside of the section */
            return gpt2_wrong(q->c, &piece, got, 0, "a page of the values can't be as it is");
        l->paged = fresh ? gpt2_keep(q->c, &piece, got) : got;
        l->page = page;
        l->at = 0u;
        l->off = load64(blkcache_data(l->paged));
    }
    const unsigned char *const p = blkcache_data(l->paged), *const r = p + 8u + i * VALUES_ENTRY;
    if (i < l->at) {
        l->at = 0u;
        l->off = load64(p);
    }
    for (; l->at < i; l->at++)
        l->off += load32(p + 8u + l->at * VALUES_ENTRY) & 0xFFFFu;
    const uint32_t head = load32(r);
    l->b.e = (struct values_entry){head & 0xFFFFu, head >> 16, load32(r + 4), load32(r + 8), load32(r + 12), load64(r + 16)};
    if (!entry_ok(&l->b.e, l->column, q->state->n) || (l->b.e.none != 0u && q->order == BY_TRACK && l->column == vs->columns.c + TRACK_SECOND) || l->off + l->b.e.size > vs->end)
        return damaged(q->c, "a block of values can't be as its page says", b);
    if (l->b.e.size == 0u)
        open_block(&l->b, NULL, q->state->n);
    return 0;
}

static int spend(struct values_ask *q, uint64_t numbers)
{
    if (q->left == NULL)
        return 0;
    if (numbers > *q->left)
        return gpt2_cursor_fail(q->c, GPT2_E_LIMIT, 0, "too many values to look at", q->state->block);
    *q->left -= numbers;
    return 0;
}

/* The block's bytes if they came with others. In a long run whose blocks aren't in the cache those after it are read now as well; they don't go into the cache, which would soon
 * have nothing else. NULL: it has to be read alone, or the cursor has an error. */
static SMALL const unsigned char *among_many(struct values_ask *q, struct lane *l)
{
    const struct values_state *const s = q->state;
    if (l->off < l->many_at || l->off + l->b.e.size > l->many_end) {
        const unsigned char *const page = blkcache_data(l->paged);
        uint64_t size = 0u;
        for (uint32_t i = l->at; l->missed && i < VALUES_PAGE_BLOCKS && i - l->at <= s->follow; i++) {
            const uint32_t next = load32(page + 8u + (size_t)i * VALUES_ENTRY) & 0xFFFFu;
            if (size + next > MANY)
                break;
            size += next;
        }
        const struct gpt2_piece piece = {BLKCACHE_VALUES, UINT64_MAX, l->off, (size_t)size};
        int fresh;
        if (size <= l->b.e.size || size > s->vs->end - l->off || remote_index_of(gpt2_fd(gpt2_cursor_file(q->c))) != NULL)
            return NULL; /* on a server each block is asked for by itself: conditions may leave out the next ones */
        let_go(&l->many);
        l->many_end = 0u;
        if ((l->many = gpt2_fetch(q->c, &piece, &fresh)) == NULL)
            return NULL;
        l->many_at = l->off;
        l->many_end = l->off + size;
    }
    const unsigned char *const bytes = blkcache_data(l->many);
    return bytes + (l->off - l->many_at);
}

/* load(), begin() and enter() are called for each frame or run of points, and have something to do for each block or question: they look here whether they do. If
 * they called something SMALL each time, GCC would take all that comes after them for rarely used as well. */
static SMALL int load_block(struct values_ask *q, struct lane *l)
{
    const struct values_entry *const e = &l->b.e;
    const struct values_state *const s = q->state;
    const uint32_t column = (uint32_t)(l->column - s->vs->columns.c);
    const struct gpt2_piece piece = {BLKCACHE_VALUES, (s->block * COLUMNS_ROOM + column) * 3u + q->order, l->off, e->size};
    if (gpt2_absent(q->c, &piece)) { /* all the same number */
        l->b.e.size = 0u;
        open_block(&l->b, NULL, s->n);
        return 0;
    }
    if (spend(q, LOAD) != 0)
        return -1;
    int fresh = 1;
    const unsigned char *bytes = among_many(q, l);
    struct blkcache_entry *const got = bytes == NULL && gpt2_cursor_error(q->c)->code == GPT2_OK ? gpt2_fetch(q->c, &piece, &fresh) : NULL;
    if (bytes == NULL && got == NULL)
        return -1;
    bytes = got != NULL ? blkcache_data(got) : bytes;
    if (fresh && crc32(0u, bytes, (uInt)e->size) != e->crc)
        return gpt2_wrong(q->c, &piece, got, 1, "a block of values: CRC-32 mismatch");
    if (fresh && !values_block_ok(bytes, e, s->n))
        return gpt2_wrong(q->c, &piece, got, 0, "a block of values can't have such frames");
    l->held = got != NULL && fresh ? gpt2_keep(q->c, &piece, got) : got;
    l->here = 1;
    l->missed = fresh;
    open_block(&l->b, l->held != NULL ? blkcache_data(l->held) : bytes, s->n);
    return 0;
}

/* The block's bytes, if they are needed and not here yet. */
ALWAYS_INLINE int load(struct values_ask *q, struct lane *l)
{
    return l->b.e.size == 0u || l->here ? 0 : load_block(q, l);
}

static SMALL struct lane *lane_for(struct values_state *s, const struct column *c)
{
    for (uint32_t i = 0u; i < s->lanes; i++) {
        if (s->lane[i].column == c)
            return &s->lane[i];
    }
    struct lane *const l = &s->lane[s->lanes++];
    l->column = c;
    l->page = l->unpacked = UINT64_MAX;
    return l;
}

static SMALL int make_lanes(struct values_ask *q, uint32_t read)
{
    struct values_state *const s = sys_calloc(1u, sizeof *s);
    if (s == NULL)
        return gpt2_cursor_fail(q->c, GPT2_E_NOMEM, ENOMEM, "out of memory for a question about values", 0u);
    q->state = s;
    s->vs = q->order == BY_TRACK ? gpt2_tracks(gpt2_cursor_file(q->c), NULL) : gpt2_values(gpt2_cursor_file(q->c));
    s->block = s->quick = UINT64_MAX;
    for (uint32_t i = 0u; read != 0u && i < s->vs->columns.n; i++) {
        if ((read >> i & 1u) != 0u)
            lane_for(s, &s->vs->columns.c[i]);
    }
    if (read != 0u)
        return 0;
    for (uint32_t i = 0u; q->where != NULL && i < q->where->n; i++) {
        struct lane *const l = lane_for(s, q->where->at[i].column);
        l->asked = 1;
        l->range = q->where->range + q->where->at[i].first;
        l->ranges = q->where->at[i].ranges;
        for (uint32_t r = 0u; l->column->category && r < l->ranges; r++) {
            if (l->range[r].hi != 0u)
                l->set |= set_of(l->range[r].lo != 0u ? l->range[r].lo : 1u, l->range[r].hi);
        }
    }
    s->of = q->of != NULL ? lane_for(s, q->of) : NULL;
    s->by = q->by != NULL ? lane_for(s, q->by) : NULL;
    return 0;
}

/* The question's lanes: those with a condition first, or for values_read() the columns to read. */
ALWAYS_INLINE int begin(struct values_ask *q, uint32_t read)
{
    return q->state != NULL ? 0 : make_lanes(q, read);
}

static SMALL int enter_block(struct values_ask *q, uint64_t b)
{
    struct values_state *const s = q->state;
    s->block = b;
    s->n = b < s->vs->blocks[q->order == BY_TIME] ? gpt2_block_points(gpt2_cursor_file(q->c), q->order == BY_TIME, b) : 0u;
    s->says = ALL;
    s->masked = UINT32_MAX;
    if (s->n == 0u) {
        s->block = UINT64_MAX;
        return gpt2_cursor_fail(q->c, GPT2_E_ARG, 0, "no such block of values", b);
    }
    for (uint32_t i = 0u; i < s->lanes && s->says != NO; i++) {
        struct lane *const l = &s->lane[i];
        if (find_entry(q, l, b) != 0) {
            s->block = UINT64_MAX;
            return -1;
        }
        l->says = l->asked ? of_block(l, s->n) : ALL;
        s->says = l->says == NO ? NO : l->says == LOOK ? LOOK : s->says;
    }
    return 0;
}

/* Goes to block b. */
ALWAYS_INLINE int enter(struct values_ask *q, uint64_t b)
{
    return b == q->state->block ? 0 : enter_block(q, b);
}

/* Finds out which points of a frame all conditions let through: `mask`. */
static HOT int look(struct values_ask *q, uint32_t frame)
{
    struct values_state *const s = q->state;
    uint64_t cost = (q->of != NULL ? 1u : 0u) + (q->by != NULL ? 1u : 0u);
    if (s->masked == frame)
        return 0;
    s->mask = s->quick = UINT64_MAX;
    s->groups = s->small = 0u;
    for (uint32_t i = 0u; i < s->lanes && s->mask != 0u; i++) {
        struct lane *const l = &s->lane[i];
        if (l->says != LOOK)
            continue;
        if (load(q, l) != 0)
            return -1;
        s->mask &= of_frame(l, open_frame(&l->b, frame), &cost);
    }
    s->masked = frame;
    return spend(q, cost * VALUES_FRAME);
}

/* ---- Adding up */

static void note(struct values_ask *q, uint64_t group, uint32_t least, uint32_t most)
{
    if (least < q->sums.least[group])
        q->sums.least[group] = least;
    if (most > q->sums.most[group])
        q->sums.most[group] = most;
}

/* So many points in this group have this name (0: none). */
static int add_name(struct values_ask *q, uint32_t name, uint64_t points, uint64_t group)
{
    uint32_t *const seen = q->seen + (q->of != NULL ? name : group);
    const uint32_t now = q->of != NULL ? (uint32_t)group + 1u : name; /* which was the last group with this name, or by tracks the last name in this group */
    if (name == 0u)
        return 0;
    q->sums.with[group] += points;
    if (*seen == now)
        return 0;
    *seen = now;
    return q->pair(q->ctx, group, name);
}

static HOT int add_names(struct values_ask *q, uint32_t frame, uint64_t points, uint64_t group)
{
    while (points != 0u) {
        uint64_t same = points;
        uint32_t name = q->name;
        if (q->of != NULL) {
            name = number_at(open_frame(&q->state->of->b, frame), (uint32_t)__builtin_ctzll(points), &same);
            if (name > q->of->names)
                return damaged(q->c, NO_SUCH_NAME, q->state->block);
            if (spend(q, NAME) != 0)
                return -1;
        }
        if (add_name(q, name, wm_popcount64(points & same), group) != 0)
            return -1;
        points &= ~same;
    }
    return 0;
}

/* Some points of a frame, all in one group. */
static HOT int add_frame(struct values_ask *q, uint32_t frame, uint64_t points, uint64_t group)
{
    if (q->sums.points != NULL)
        q->sums.points[group] += wm_popcount64(points);
    if (q->seen != NULL)
        return add_names(q, frame, points, group);
    if (q->of == NULL)
        return 0;
    const struct frame *const f = open_frame(&q->state->of->b, frame);
    uint64_t with = 0u, sum = 0u;
    if (ADD_UP(f, points, &with, &sum) == 0u)
        return 0;
    q->sums.with[group] += with;
    q->sums.sum[group] += sum;
    if (q->sums.least != NULL) {
        const uint64_t these = points & with_value(f);
        const uint32_t top = f->bits == 0u ? 0u : UINT32_MAX >> (32u - f->bits);
        const int lower = f->base < q->sums.least[group], higher = (uint64_t)f->base + top - f->up > q->sums.most[group];
        const uint32_t least = lower ? extreme(f, these, UINT64_MAX) : UINT32_MAX, most = higher ? extreme(f, these, 0u) : 0u;
        if (higher && most < f->base) /* larger than numbers can be */
            return damaged(q->c, NO_SUCH_VALUE, q->state->block);
        if (lower || higher)
            note(q, group, least, most);
    }
    return 0;
}

/* One point, whose number is known. */
ALWAYS_INLINE void add_number(struct values_ask *q, uint32_t number, uint64_t group)
{
    if (q->sums.points != NULL)
        q->sums.points[group]++;
    if (number == 0u)
        return;
    q->sums.with[group]++;
    q->sums.sum[group] += number;
    if (q->sums.least != NULL)
        note(q, group, number, number);
}

/* Some points of the block that the lanes stand at. */
static HOT int add_points(struct values_ask *q, uint32_t frame, uint64_t points, uint64_t group)
{
    struct values_state *const s = q->state;
    if (look(q, frame) != 0)
        return -1;
    points &= s->mask;
    if (points == 0u)
        return 0;
    if ((s->of != NULL && load(q, s->of) != 0) || (s->by != NULL && load(q, s->by) != 0))
        return -1;
    if (s->by == NULL) {
        const uint32_t n = wm_popcount64(points);
        s->first = s->groups == 0u ? group : s->first;
        s->groups = s->groups < 2u && group == s->first ? 1u : 2u;
        if (s->groups == 2u && n <= FEW && q->seen == NULL && s->small++ == 1u) {
            if (s->of != NULL && unpack_frame(open_frame(&s->of->b, frame), s->number) != 0)
                return damaged(q->c, NO_SUCH_VALUE, s->block);
            s->quick = s->block * (VALUES_BLOCK / VALUES_FRAME) + frame;
        }
        if (s->quick == UINT64_MAX || n > FEW) {
            if (add_frame(q, frame, points, group) != 0)
                return -1;
        } else
            for (; points != 0u; points &= points - 1u)
                add_number(q, s->number[__builtin_ctzll(points)], group);
        return s->groups == 2u ? spend(q, n * (uint64_t)QUICK) : 0;
    }
    const struct frame *const f = open_frame(&s->by->b, frame);
    const uint64_t price = VALUES_FRAME + (s->of != NULL && q->seen == NULL ? 8u * open_frame(&s->of->b, frame)->bits : 0u); /* of each name: a nanosecond for each bit to add up */
    while (points != 0u) {
        uint64_t same = 0u;
        const uint32_t number = number_at(f, (uint32_t)__builtin_ctzll(points), &same);
        if (number > q->by->names)
            return damaged(q->c, NO_SUCH_NAME, s->block);
        if (spend(q, price) != 0 || add_frame(q, frame, points & same, group + number) != 0)
            return -1;
        points &= ~same;
    }
    return 0;
}

/* A whole block whose points are all let through, from what its pages say. */
static APART int add_block(struct values_ask *q, uint64_t group)
{
    const struct values_state *const s = q->state;
    group += s->by != NULL ? s->by->b.e.least : 0u;
    if (q->sums.points != NULL)
        q->sums.points[group] += s->n;
    if (q->seen != NULL)
        return add_name(q, s->of != NULL ? s->of->b.e.least : q->name, s->n, group);
    if (s->of == NULL || s->of->b.e.none == s->n)
        return 0;
    const struct values_entry *const e = &s->of->b.e;
    q->sums.with[group] += s->n - e->none;
    q->sums.sum[group] += e->sum;
    if (q->sums.least != NULL)
        note(q, group, e->least, e->most);
    return 0;
}

HOT int values_add(struct values_ask *q, const struct wm_run *run, size_t n)
{
    if (begin(q, 0u) != 0)
        return -1;
    struct values_state *const s = q->state;
    uint64_t points = 0u, group = 0u; /* that wait for more of the same frame and group */
    uint64_t quick = 0u;
    uint32_t frame = 0u;
    for (size_t i = 0u; i < n; i++) {
        uint64_t pos = run[i].pos;
        if (run[i].n == 1u && pos / VALUES_FRAME == s->quick) {
            if ((s->mask >> pos % VALUES_FRAME & 1u) != 0u) {
                add_number(q, s->number[pos % VALUES_FRAME], run[i].prefix);
                quick++;
            }
            continue;
        }
        for (uint32_t left = run[i].n; left > 0u;) {
            const uint32_t in = (uint32_t)(pos % VALUES_BLOCK), f = in / VALUES_FRAME;
            if (points != 0u && (pos / VALUES_BLOCK != s->block || f != frame || run[i].prefix != group)) {
                if (add_points(q, frame, points, group) != 0)
                    return -1;
                points = 0u;
            }
            if (enter(q, pos / VALUES_BLOCK) != 0)
                return -1;
            const uint32_t rest = s->n > in ? s->n - in : 0u;
            uint32_t take = left < rest ? left : rest;
            if (take == 0u)
                return gpt2_cursor_fail(q->c, GPT2_E_ARG, 0, "no such point in a block of values", pos);
            s->follow = (left - take) / VALUES_BLOCK;
            group = run[i].prefix;
            if (s->says == NO) {
                /* on to the next block */
            } else if (take == s->n && s->says == ALL && (s->by == NULL || s->by->b.e.size == 0u) && (q->seen == NULL || s->of == NULL || s->of->b.e.size == 0u)) {
                if (add_block(q, group) != 0)
                    return -1;
            } else {
                const uint32_t bit = in % VALUES_FRAME;
                take = take < VALUES_FRAME - bit ? take : VALUES_FRAME - bit;
                points |= UINT64_MAX >> (VALUES_FRAME - take) << bit;
                frame = f;
            }
            pos += take;
            left -= take;
        }
    }
    return points != 0u && add_points(q, frame, points, group) != 0 ? -1 : spend(q, quick * QUICK);
}

/* Goes to position pos. Returns how many points follow there in the same frame, `most` at the most, or 0 and the cursor's error. */
static uint32_t go_to(struct values_ask *q, uint64_t pos, size_t most)
{
    const uint32_t in = (uint32_t)(pos % VALUES_BLOCK);
    if (enter(q, pos / VALUES_BLOCK) != 0)
        return 0u;
    uint32_t take = q->state->n > in ? q->state->n - in : 0u;
    take = take < VALUES_FRAME - in % VALUES_FRAME ? take : VALUES_FRAME - in % VALUES_FRAME;
    if (take == 0u)
        (void)gpt2_cursor_fail(q->c, GPT2_E_ARG, 0, "no such point in a block of values", pos);
    return take < most ? take : (uint32_t)most;
}

HOT int values_next(struct values_ask *q, uint64_t from, uint64_t to, uint64_t *a, uint64_t *b)
{
    if (begin(q, 0u) != 0)
        return -1;
    *a = *b = to;
    for (uint64_t pos = from; pos < to;) {
        const uint32_t bit = (uint32_t)(pos % VALUES_FRAME), take = go_to(q, pos, to - pos < VALUES_BLOCK ? (size_t)(to - pos) : VALUES_BLOCK);
        struct values_state *const s = q->state;
        s->follow = (to - pos) / VALUES_BLOCK;
        if (take == 0u || (s->says == LOOK && look(q, (uint32_t)(pos % VALUES_BLOCK / VALUES_FRAME)) != 0))
            return -1;
        const int some = s->says == LOOK ? (s->mask >> bit & UINT64_MAX >> (VALUES_FRAME - take)) != 0u : s->says == ALL;
        if (some && *a == to)
            *a = pos;
        if (!some && *a < to) {
            *b = pos;
            return 0;
        }
        const uint64_t rest = s->n - pos % VALUES_BLOCK; /* what holds for the whole block needs no look at its frames */
        pos += s->says == LOOK || rest > to - pos ? take : rest;
    }
    return 0;
}

HOT int values_pass(struct values_ask *q, uint64_t from, size_t n, unsigned char *pass)
{
    if (begin(q, 0u) != 0)
        return -1;
    for (size_t done = 0u; done < n;) {
        const uint32_t bit = (uint32_t)((from + done) % VALUES_FRAME), take = go_to(q, from + done, n - done);
        if (take == 0u || (q->state->says == LOOK && look(q, (uint32_t)((from + done) % VALUES_BLOCK / VALUES_FRAME)) != 0))
            return -1;
        const uint64_t mask = q->state->says == LOOK ? q->state->mask >> bit : q->state->says == ALL ? UINT64_MAX : 0u;
        for (uint32_t k = 0u; k < take; k++)
            pass[done + k] = mask >> k & 1u;
        done += take;
    }
    return 0;
}

HOT int values_read(struct values_ask *q, uint32_t columns, uint64_t from, size_t n, uint64_t *out)
{
    memset(out, 0, n * sizeof *out);
    if (begin(q, columns) != 0)
        return -1;
    struct values_state *const s = q->state;
    for (size_t done = 0u; done < n;) {
        const uint64_t pos = from + done;
        const uint32_t frame = (uint32_t)(pos % VALUES_BLOCK / VALUES_FRAME), bit = (uint32_t)(pos % VALUES_FRAME), take = go_to(q, pos, n - done);
        if (take == 0u || spend(q, (uint64_t)s->lanes * VALUES_FRAME) != 0)
            return -1;
        for (uint32_t i = 0u; i < s->lanes; i++) {
            struct lane *const l = &s->lane[i];
            const uint64_t its = s->block * (VALUES_BLOCK / VALUES_FRAME) + frame;
            if (l->unpacked != its) { /* else the points asked for last lie in the same one: short tracks, or a condition that only some points meet */
                l->unpacked = UINT64_MAX;
                if (load(q, l) != 0)
                    return -1;
                if (unpack_frame(open_frame(&l->b, frame), l->number) != 0)
                    return damaged(q->c, NO_SUCH_VALUE, s->block);
                l->unpacked = its;
            }
            for (uint32_t k = 0u; k < take; k++) {
                if (l->number[bit + k] > column_most(l->column))
                    return damaged(q->c, NO_SUCH_VALUE, s->block);
                out[done + k] |= (uint64_t)l->number[bit + k] << l->column->shift;
            }
        }
        done += take;
    }
    return 0;
}

SMALL void values_done(struct values_ask *q)
{
    if (q->state == NULL)
        return;
    for (uint32_t i = 0u; i < q->state->lanes; i++) {
        let_go(&q->state->lane[i].paged);
        let_go(&q->state->lane[i].held);
        let_go(&q->state->lane[i].many);
    }
    free(q->state);
    q->state = NULL;
}
