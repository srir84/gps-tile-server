/* build.c: external merge sort and .gpt header, declared in build.h (DESIGN §5.3, §9.3). */
#define _POSIX_C_SOURCE 200809L /* fseeko and off_t with -std=c11: run files can pass 2 GB */

#include "build.h"

#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include "gpt2.h"
#include "import.h"
#include "radix.h"
#include "wm.h"
#include "sys.h"

#define HISTOGRAM_BUCKETS 65536 /* top 16 bits of x or y: ~600 m at the equator */
#define OUT_CODES 8192

struct build {
    FILE *runs;
    void *buf;              /* chunk_bytes storage: uint64_t[] when untimed, radix_pair[] when timed */
    size_t chunk_bytes;
    size_t chunk_codes;     /* max uint64_t codes per chunk */
    size_t chunk_pairs;     /* max radix_pair records per chunk */
    size_t filled;
    int input_kind;         /* 0 = undecided, 1 = untimed 8B, 2 = timed 16B */
    int has_time_bounds;
    int64_t t_min;
    int64_t t_max;
    uint64_t run_start[BUILD_MAX_RUNS], run_length[BUILD_MAX_RUNS]; /* in records */
    size_t run_count;
    uint64_t total;         /* records written to the run file so far */
};

static uint64_t load_le64(const unsigned char *p)
{
    uint64_t value = 0;
    for (int i = 7; i >= 0; i--)
        value = (value << 8) | p[i];
    return value;
}

static void store_le64(unsigned char *p, uint64_t value)
{
    for (int i = 0; i < 8; i++)
        p[i] = (unsigned char)(value >> (8 * i));
}

static void store_le32(unsigned char *p, uint32_t value)
{
    for (int i = 0; i < 4; i++)
        p[i] = (unsigned char)(value >> (8 * i));
}

struct build *build_start(size_t chunk_codes, FILE *runs)
{
    if (chunk_codes == 0 || chunk_codes > SIZE_MAX / sizeof(uint64_t))
        return NULL;
    struct build *b = sys_calloc(1, sizeof *b);
    if (b == NULL)
        return NULL;
    size_t chunk_bytes = chunk_codes * sizeof(uint64_t);
    size_t alloc_bytes = chunk_bytes < sizeof(struct radix_pair) ? sizeof(struct radix_pair) : chunk_bytes;
    /* cmd_build asks for no more than the input when its size is known (a large --mem, a small file). */
    b->buf = sys_malloc(alloc_bytes);
    if (b->buf == NULL) {
        free(b);
        return NULL;
    }
    b->runs = runs;
    b->chunk_bytes = chunk_bytes;
    b->chunk_codes = chunk_codes;
    b->chunk_pairs = alloc_bytes / sizeof(struct radix_pair);
    return b;
}

void build_free(struct build *b)
{
    if (b == NULL)
        return;
    free(b->buf);
    free(b);
}

int build_is_timed(const struct build *b)
{
    return b != NULL && b->input_kind == 2;
}

/* Sorts the records in the chunk with parallel in-place radix sort and appends them as one run. */
static enum build_status flush_run(struct build *b)
{
    if (b->filled == 0)
        return BUILD_OK;
    if (b->run_count == BUILD_MAX_RUNS)
        return BUILD_TOO_MANY_RUNS;
    if (b->input_kind == 2) {
        struct radix_pair *pairs = b->buf;
        radix_sort_pairs(pairs, b->filled, 0);
        if (sys_fwrite(pairs, sizeof *pairs, b->filled, b->runs) != b->filled)
            return BUILD_TEMP_ERROR;
    } else {
        uint64_t *codes = b->buf;
        radix_sort_u64(codes, b->filled, 0);
        if (sys_fwrite(codes, sizeof *codes, b->filled, b->runs) != b->filled)
            return BUILD_TEMP_ERROR;
    }
    b->run_start[b->run_count] = b->total;
    b->run_length[b->run_count] = b->filled;
    b->run_count++;
    b->total += b->filled;
    b->filled = 0;
    return BUILD_OK;
}

int build_is_gpt(const unsigned char head[16])
{
    uint64_t version_and_size = load_le64(head + 8); /* version in the low 32 bits */
    uint32_t version = (uint32_t)version_and_size;
    uint32_t header_size = (uint32_t)(version_and_size >> 32);
    if (memcmp(head, BUILD_MAGIC, 8) == 0 && header_size == BUILD_HEADER_SIZE && version <= BUILD_VERSION)
        return 1;
    if (memcmp(head, GPT2_MAGIC, 8) == 0 && header_size == GPT2_HEADER_SIZE &&
        (version == 0u || version == GPT2_VERSION))
        return 1;
    return 0;
}

/* Adds one code to the untimed chunk, writing a run first if full. */
static enum build_status add_code(struct build *b, uint64_t code)
{
    if (b->filled == b->chunk_codes) {
        enum build_status status = flush_run(b);
        if (status != BUILD_OK)
            return status;
    }
    uint64_t *codes = b->buf;
    codes[b->filled++] = code;
    return BUILD_OK;
}

static enum build_status add_pair(struct build *b, uint64_t code, int64_t ts)
{
    if (ts < IMPORT_TIME_MIN || ts > IMPORT_TIME_MAX)
        return BUILD_BAD_TIME;
    if (!b->has_time_bounds) {
        b->t_min = ts;
        b->t_max = ts;
        b->has_time_bounds = 1;
    } else {
        if (ts < b->t_min)
            b->t_min = ts;
        if (ts > b->t_max)
            b->t_max = ts;
    }
    if (b->filled == b->chunk_pairs) {
        enum build_status status = flush_run(b);
        if (status != BUILD_OK)
            return status;
    }
    struct radix_pair *pairs = b->buf;
    pairs[b->filled++] = (struct radix_pair){.code = code, .tkey = (uint64_t)ts ^ (UINT64_C(1) << 63)};
    return BUILD_OK;
}

enum build_status build_add_mode(struct build *b, FILE *in, int mode)
{
    /* Read up to 40 bytes (multiple of 8, >= 36-byte timed header) so .gpt/.gpt2 headers (16B),
     * valid timed .pts headers (36B, total length ≡ 4 mod 8), and untimed legacy .pts (8*N) —
     * even one whose first 36 bytes happen to spell a 0-count timed header — are unambiguously
     * distinguished. */
    unsigned char head[40];
    size_t got = sys_fread(head, 1, sizeof head, in);
    if (got >= 16u && build_is_gpt(head))
        return BUILD_GPT_INPUT;
    uint64_t expected_count = 0;
    int is_timed = 0;
    if (mode == 2) {
        if (got < IMPORT_TIMED_HEADER_SIZE || import_decode_timed_header(head, &expected_count) != 0)
            return sys_ferror(in) ? BUILD_READ_ERROR : BUILD_BAD_TIME;
        is_timed = 1;
    } else if (mode == 0 && got >= IMPORT_TIMED_HEADER_SIZE &&
               import_decode_timed_header(head, &expected_count) == 0) {
        /* A valid 0-count timed stream is exactly 36 bytes; extra bytes in a 40-byte probe belong
         * to a legacy 8*N stream (or if total length ≡ 4 mod 8, fail as BUILD_BAD_INPUT at EOF). */
        if (expected_count > 0u || got == IMPORT_TIMED_HEADER_SIZE)
            is_timed = 1;
    }
    if (is_timed) {
        if (b->input_kind == 1)
            return BUILD_MIXED_INPUT;
        b->input_kind = 2;

        size_t carry = got - IMPORT_TIMED_HEADER_SIZE;
        if (expected_count == 0u) {
            if (carry > 0u)
                return BUILD_BAD_TIME;
            unsigned char extra = 0;
            if (sys_fread(&extra, 1, 1, in) != 0)
                return BUILD_BAD_TIME;
            return sys_ferror(in) ? BUILD_READ_ERROR : BUILD_OK;
        }

        unsigned char rbuf[8192]; /* 512 timed records per read */
        if (carry > 0u)
            memcpy(rbuf, head + IMPORT_TIMED_HEADER_SIZE, carry);
        uint64_t rem = expected_count;
        while (rem > 0) {
            size_t want_recs = rem > (sizeof rbuf / IMPORT_TIMED_RECORD_SIZE)
                                   ? (sizeof rbuf / IMPORT_TIMED_RECORD_SIZE)
                                   : (size_t)rem;
            size_t want_bytes = want_recs * IMPORT_TIMED_RECORD_SIZE;
            size_t need = want_bytes - carry;
            size_t nread = carry + (need > 0u ? sys_fread(rbuf + carry, 1, need, in) : 0u);
            carry = 0u;
            if (nread != want_bytes)
                return sys_ferror(in) ? BUILD_READ_ERROR : BUILD_BAD_TIME;
            for (size_t i = 0; i < want_recs; i++) {
                uint64_t code = load_le64(rbuf + IMPORT_TIMED_RECORD_SIZE * i);
                int64_t ts = (int64_t)load_le64(rbuf + IMPORT_TIMED_RECORD_SIZE * i + 8u);
                enum build_status st = add_pair(b, code, ts);
                if (st != BUILD_OK)
                    return st;
            }
            rem -= (uint64_t)want_recs;
        }
        unsigned char extra = 0;
        if (sys_fread(&extra, 1, 1, in) != 0)
            return BUILD_BAD_TIME; /* trailing bytes past header count */
        return sys_ferror(in) ? BUILD_READ_ERROR : BUILD_OK;
    }

    if (got == 0u)
        return sys_ferror(in) ? BUILD_READ_ERROR : BUILD_OK;
    if (b->input_kind == 2)
        return BUILD_MIXED_INPUT;
    b->input_kind = 1;

    for (size_t i = 0; i + sizeof(uint64_t) <= got; i += sizeof(uint64_t)) {
        enum build_status status = add_code(b, load_le64(head + i));
        if (status != BUILD_OK)
            return status;
    }
    if (got < sizeof head) {
        if (sys_ferror(in))
            return BUILD_READ_ERROR;
        return got % sizeof(uint64_t) == 0 ? BUILD_OK : BUILD_BAD_INPUT;
    }
    uint64_t *codes = b->buf;
    for (;;) {
        if (b->filled == b->chunk_codes) {
            enum build_status status = flush_run(b);
            if (status != BUILD_OK)
                return status;
        }
        unsigned char *space = (unsigned char *)(codes + b->filled);
        size_t want = (b->chunk_codes - b->filled) * sizeof(uint64_t);
        got = sys_fread(space, 1, want, in);
        size_t ncodes = got / sizeof(uint64_t);
        for (size_t i = 0; i < ncodes; i++) /* .pts is little-endian; the chunk is in this machine's order */
            codes[b->filled + i] = load_le64(space + sizeof(uint64_t) * i);
        b->filled += ncodes;
        if (got < want) { /* fread stops short only at the end of the file or on an error */
            if (sys_ferror(in))
                return BUILD_READ_ERROR;
            return got % sizeof(uint64_t) == 0 ? BUILD_OK : BUILD_BAD_INPUT;
        }
    }
}

enum build_status build_add(struct build *b, FILE *in)
{
    return build_add_mode(b, in, 0);
}

/* One run during the merge: a window of up to `window` codes, refilled from the run file. */
struct run {
    uint64_t pos, left; /* next code to load from the file, and how many are still there */
    uint64_t *buf;
    size_t window, have, next;
};

static int run_load(struct run *r, FILE *runs)
{
    size_t n = r->left < r->window ? (size_t)r->left : r->window;
    r->next = 0;
    r->have = n;
    if (n == 0)
        return 0;
    if (sys_fseeko(runs, (off_t)(r->pos * sizeof(uint64_t)), SEEK_SET) != 0 ||
        sys_fread(r->buf, sizeof(uint64_t), n, runs) != n)
        return -1;
    r->pos += n;
    r->left -= n;
    return 0;
}

static uint64_t front(const struct run *runs, size_t i)
{
    return runs[i].buf[runs[i].next];
}

/* Min-heap of run numbers, ordered by each run's next code. */
static void sift_down(size_t *heap, size_t n, const struct run *runs, size_t i)
{
    for (;;) {
        size_t smallest = i, left = 2 * i + 1, right = left + 1;
        if (left < n && front(runs, heap[left]) < front(runs, heap[smallest]))
            smallest = left;
        if (right < n && front(runs, heap[right]) < front(runs, heap[smallest]))
            smallest = right;
        if (smallest == i)
            return;
        size_t swap = heap[i];
        heap[i] = heap[smallest];
        heap[smallest] = swap;
        i = smallest;
    }
}

/* Header stats, counted one sorted code at a time. */
struct stats {
    struct build_header *h;
    uint64_t pixel[GEO_MAX_ZOOM + 1], same[GEO_MAX_ZOOM + 1]; /* current pixel per zoom, and its count so far */
    uint64_t *hist_x, *hist_y;
};

static void count_point(struct stats *s, uint64_t code)
{
    struct build_header *h = s->h;
    uint32_t x, y;
    geo_split(code, &x, &y);
    if (h->count == 0) {
        h->min_x = h->max_x = x;
        h->min_y = h->max_y = y;
    }
    h->min_x = x < h->min_x ? x : h->min_x;
    h->max_x = x > h->max_x ? x : h->max_x;
    h->min_y = y < h->min_y ? y : h->min_y;
    h->max_y = y > h->max_y ? y : h->max_y;
    s->hist_x[x >> 16]++;
    s->hist_y[y >> 16]++;
    /* Codes arrive sorted, so the points of one pixel arrive together. */
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++) {
        uint64_t pixel = code >> (48 - 2 * z); /* top 2(z + 8) bits */
        if (h->count > 0 && pixel == s->pixel[z]) {
            s->same[z]++;
        } else {
            s->pixel[z] = pixel;
            s->same[z] = 1;
        }
        if (s->same[z] > h->max_pixel_count[z])
            h->max_pixel_count[z] = s->same[z];
    }
    h->count++;
}

/* The histogram bucket holding the point of 0-based rank `rank` (rank < number of points). */
static uint32_t bucket_of_rank(const uint64_t *hist, uint64_t rank)
{
    uint64_t seen = 0;
    uint32_t bucket = 0;
    for (; bucket < HISTOGRAM_BUCKETS - 1; bucket++) {
        seen += hist[bucket];
        if (seen > rank)
            break;
    }
    return bucket;
}

static void set_view_box(struct build_header *h, const uint64_t *hist_x, const uint64_t *hist_y)
{
    uint64_t cut = h->count / 20; /* 5% from each end (DESIGN §9.3: 1% let GeoLife's travels set the view) */
    h->view_min_x = bucket_of_rank(hist_x, cut) << 16;
    h->view_min_y = bucket_of_rank(hist_y, cut) << 16;
    h->view_max_x = bucket_of_rank(hist_x, h->count - 1 - cut) << 16 | 0xFFFF;
    h->view_max_y = bucket_of_rank(hist_y, h->count - 1 - cut) << 16 | 0xFFFF;
}

/* Merges every run into `out` (v1 flat codes) or `v2` (streaming .gpt2 superblocks), counting stats. */
static enum build_status merge(struct build *b, FILE *out, struct gpt2_writer *v2, uint64_t pyr_thresh,
                               struct stats *s)
{
    enum build_status status = BUILD_NO_MEMORY;
    size_t n = b->run_count;
    struct run *runs = sys_calloc(n, sizeof *runs);
    size_t *heap = sys_calloc(n, sizeof *heap);
    unsigned char *out_buf = v2 == NULL ? sys_malloc(OUT_CODES * sizeof(uint64_t)) : NULL;
    if (runs == NULL || heap == NULL || (v2 == NULL && out_buf == NULL))
        goto done;
    /* The sort buffer is freed by now: windows share its size (minus v2 directory metadata) to stay near --mem. */
    size_t budget_codes = b->chunk_codes;
    if (v2 != NULL) {
        uint64_t meta_codes = gpt2_writer_meta_bytes(b->total, pyr_thresh) / sizeof(uint64_t);
        budget_codes = meta_codes < budget_codes ? (size_t)(budget_codes - meta_codes) : 0u;
    }
    size_t window = budget_codes / n;
    window = window < BUILD_MERGE_MIN ? BUILD_MERGE_MIN : window > BUILD_MERGE_CODES ? BUILD_MERGE_CODES : window;
    for (size_t i = 0; i < n; i++) {
        runs[i].window = window;
        runs[i].buf = sys_malloc(window * sizeof(uint64_t));
        if (runs[i].buf == NULL)
            goto done;
        runs[i].pos = b->run_start[i];
        runs[i].left = b->run_length[i];
        if (run_load(&runs[i], b->runs) != 0) {
            status = BUILD_TEMP_ERROR;
            goto done;
        }
        heap[i] = i;
    }
    for (size_t i = n / 2; i-- > 0;)
        sift_down(heap, n, runs, i);

    size_t used = 0;
    while (n > 0) {
        struct run *r = &runs[heap[0]];
        uint64_t code = r->buf[r->next];
        count_point(s, code);
        if (v2 != NULL) {
            status = gpt2_writer_push(v2, code);
            if (status != BUILD_OK)
                goto done;
        } else {
            store_le64(out_buf + sizeof(uint64_t) * used++, code);
            if (used == OUT_CODES) {
                if (sys_fwrite(out_buf, sizeof(uint64_t), used, out) != used) {
                    status = BUILD_WRITE_ERROR;
                    goto done;
                }
                used = 0;
            }
        }
        if (++r->next == r->have) {
            if (run_load(r, b->runs) != 0) {
                status = BUILD_TEMP_ERROR;
                goto done;
            }
            if (r->have == 0) /* this run is used up */
                heap[0] = heap[--n];
        }
        sift_down(heap, n, runs, 0);
    }
    if (v2 != NULL)
        status = BUILD_OK;
    else
        status = sys_fwrite(out_buf, sizeof(uint64_t), used, out) == used ? BUILD_OK : BUILD_WRITE_ERROR;
done:
    if (runs != NULL) {
        for (size_t i = 0; i < b->run_count; i++)
            free(runs[i].buf);
    }
    free(runs);
    free(heap);
    free(out_buf);
    return status;
}

/* Timed merge: k-way merge of 16-byte radix_pair runs in deterministic (code, tkey) order. */
struct pair_run {
    uint64_t pos, left;
    struct radix_pair *buf;
    size_t window, have, next;
};

static int pair_run_load(struct pair_run *r, FILE *runs)
{
    size_t n = r->left < r->window ? (size_t)r->left : r->window;
    r->next = 0;
    r->have = n;
    if (n == 0)
        return 0;
    if (sys_fseeko(runs, (off_t)(r->pos * sizeof(struct radix_pair)), SEEK_SET) != 0 ||
        sys_fread(r->buf, sizeof(struct radix_pair), n, runs) != n)
        return -1;
    r->pos += n;
    r->left -= n;
    return 0;
}

static int pair_run_lt(const struct pair_run *runs, size_t a, size_t b)
{
    struct radix_pair pa = runs[a].buf[runs[a].next];
    struct radix_pair pb = runs[b].buf[runs[b].next];
    return pa.code < pb.code || (pa.code == pb.code && pa.tkey < pb.tkey);
}

static void pair_sift_down(size_t *heap, size_t n, const struct pair_run *runs, size_t i)
{
    for (;;) {
        size_t smallest = i, left = 2u * i + 1u, right = left + 1u;
        if (left < n && pair_run_lt(runs, heap[left], heap[smallest]))
            smallest = left;
        if (right < n && pair_run_lt(runs, heap[right], heap[smallest]))
            smallest = right;
        if (smallest == i)
            return;
        size_t swap = heap[i];
        heap[i] = heap[smallest];
        heap[smallest] = swap;
        i = smallest;
    }
}

static enum build_status merge_timed(struct build *b, struct gpt2_writer *v2, uint64_t pyr_thresh,
                                     const struct wm_params *wm_p, struct stats *s)
{
    enum build_status status = BUILD_NO_MEMORY;
    size_t n = b->run_count;
    struct pair_run *runs = sys_calloc(n, sizeof *runs);
    size_t *heap = sys_calloc(n, sizeof *heap);
    if (runs == NULL || heap == NULL)
        goto done;

    uint64_t meta_bytes = gpt2_writer_meta_bytes_timed(b->total, pyr_thresh, wm_p->wm_bits);
    uint64_t budget_bytes = b->chunk_bytes > meta_bytes ? b->chunk_bytes - meta_bytes : 0u;
    size_t window = (size_t)(budget_bytes / ((uint64_t)n * sizeof(struct radix_pair)));
    size_t min_w = BUILD_MERGE_MIN / 2u;   /* 256 pairs = 4 KiB */
    size_t max_w = BUILD_MERGE_CODES / 2u; /* 4096 pairs = 64 KiB */
    window = window < min_w ? min_w : window > max_w ? max_w : window;

    for (size_t i = 0; i < n; i++) {
        runs[i].window = window;
        runs[i].buf = sys_malloc(window * sizeof *runs[i].buf);
        if (runs[i].buf == NULL)
            goto done;
        runs[i].pos = b->run_start[i];
        runs[i].left = b->run_length[i];
        if (pair_run_load(&runs[i], b->runs) != 0) {
            status = BUILD_TEMP_ERROR;
            goto done;
        }
        heap[i] = i;
    }
    for (size_t i = n / 2u; i-- > 0;)
        pair_sift_down(heap, n, runs, i);

    while (n > 0) {
        struct pair_run *r = &runs[heap[0]];
        struct radix_pair rec = r->buf[r->next];
        int64_t ts = (int64_t)(rec.tkey ^ (UINT64_C(1) << 63));
        count_point(s, rec.code);
        status = gpt2_writer_push_timed(v2, rec.code, wm_bucket_of(wm_p, ts));
        if (status != BUILD_OK)
            goto done;
        if (++r->next == r->have) {
            if (pair_run_load(r, b->runs) != 0) {
                status = BUILD_TEMP_ERROR;
                goto done;
            }
            if (r->have == 0)
                heap[0] = heap[--n];
        }
        pair_sift_down(heap, n, runs, 0);
    }
    status = BUILD_OK;
done:
    if (runs != NULL) {
        for (size_t i = 0; i < b->run_count; i++)
            free(runs[i].buf);
    }
    free(runs);
    free(heap);
    return status;
}

static FILE *default_open_tmp(void *ctx)
{
    (void)ctx;
    return sys_tmpfile();
}

enum build_status build_finish_opts(struct build *b, FILE *out, const struct build_finish_opts *opts,
                                    struct build_header *header, size_t *runs_used)
{
    enum build_format format = opts != NULL ? opts->format : BUILD_FORMAT_V1;
    uint64_t pyr_thresh = opts != NULL ? opts->pyr_thresh : 0u;
    uint32_t user_step = opts != NULL ? opts->time_step : 0u;

    enum build_status status = flush_run(b);
    if (status != BUILD_OK)
        return status;
    free(b->buf); /* the merge needs only small buffers */
    b->buf = NULL;
    *runs_used = b->run_count;
    memset(header, 0, sizeof *header);
    if (sys_fflush(b->runs) != 0)
        return BUILD_TEMP_ERROR;

    if (b->input_kind == 2 && format != BUILD_FORMAT_V2)
        return BUILD_TIME_NEEDS_V2;

    if (opts != NULL && opts->has_grid) {
        if (format != BUILD_FORMAT_V2)
            return BUILD_TIME_NEEDS_V2;
        if (b->input_kind != 2 || b->total == 0u || user_step == 0u)
            return BUILD_BAD_GRID_SLOT;
    }

    if (format == BUILD_FORMAT_V2) {
        struct wm_params wm_p;
        const struct wm_params *wm_ptr = NULL;
        int set_slot = 0;
        int64_t slot_k = 0;
        struct wm_tmp_factory tmp = {
            .open = (opts != NULL && opts->open_tmp != NULL) ? opts->open_tmp : default_open_tmp,
            .ctx = opts != NULL ? opts->tmp_ctx : NULL,
        };
        if (b->input_kind == 2 && b->total > 0u) {
            if (opts != NULL && opts->has_grid) {
                int64_t slot_min = 0, slot_max = 0, ep_min = 0, ep_max = 0;
                if (gpt2_compute_epoch_slot(opts->grid_anchor, user_step, b->t_min, &slot_min, &ep_min) != 0 ||
                    gpt2_compute_epoch_slot(opts->grid_anchor, user_step, b->t_max, &slot_max, &ep_max) != 0 ||
                    slot_min != slot_max || (opts->has_slot && slot_min != opts->want_slot))
                    return BUILD_BAD_GRID_SLOT;
                uint64_t mb64 = ((uint64_t)b->t_max - (uint64_t)ep_min) / user_step;
                if (mb64 > 65535u)
                    return BUILD_BAD_GRID_SLOT;
                uint32_t mb = (uint32_t)mb64;
                uint32_t bits = 0u;
                uint32_t v = mb;
                do {
                    bits++;
                    v >>= 1;
                } while (v != 0u);
                wm_p = (struct wm_params){
                    .t_min = ep_min,
                    .t_max = b->t_max,
                    .t_epoch = ep_min,
                    .t_step = user_step,
                    .wm_bits = bits,
                    .max_bucket = mb,
                };
                wm_ptr = &wm_p;
                set_slot = 1;
                slot_k = slot_min;
            } else {
                if (wm_choose_params(b->t_min, b->t_max, user_step, &wm_p,
                                     opts != NULL ? opts->min_time_step_out : NULL) != 0)
                    return BUILD_TIME_STEP_TOO_SMALL;
                wm_ptr = &wm_p;
            }
        }

        struct gpt2_writer *v2 = NULL;
        status = gpt2_writer_start_timed(out, b->total, pyr_thresh, wm_ptr, &tmp, (uint64_t)b->chunk_bytes, &v2);
        if (status != BUILD_OK)
            return status;
        if (set_slot)
            gpt2_writer_set_epoch_slot(v2, opts->grid_anchor, slot_k, b->t_min);
        if (b->run_count > 0) {
            struct stats s = {header, {0}, {0}, sys_calloc(HISTOGRAM_BUCKETS, sizeof(uint64_t)),
                              sys_calloc(HISTOGRAM_BUCKETS, sizeof(uint64_t))};
            if (s.hist_x == NULL || s.hist_y == NULL)
                status = BUILD_NO_MEMORY;
            else if (wm_ptr != NULL)
                status = merge_timed(b, v2, pyr_thresh, wm_ptr, &s);
            else
                status = merge(b, out, v2, pyr_thresh, &s);
            if (status == BUILD_OK)
                set_view_box(header, s.hist_x, s.hist_y);
            free(s.hist_x);
            free(s.hist_y);
        }
        if (status == BUILD_OK)
            status = gpt2_writer_finish(v2, header);
        gpt2_writer_free(v2);
        return status;
    }

    /* v1: space for the 256-byte header, written last. Until then it is an "unfinished" header
     * (version 0), so a killed build's leftover is never taken for points or for a finished .gpt. */
    unsigned char bytes[BUILD_HEADER_SIZE] = {0};
    build_encode_header(header, bytes);
    memset(bytes + 8, 0, 4);
    if (sys_fwrite(bytes, 1, sizeof bytes, out) != sizeof bytes)
        return BUILD_WRITE_ERROR;
    if (b->run_count > 0) {
        struct stats s = {header, {0}, {0}, sys_calloc(HISTOGRAM_BUCKETS, sizeof(uint64_t)),
                          sys_calloc(HISTOGRAM_BUCKETS, sizeof(uint64_t))};
        status = s.hist_x != NULL && s.hist_y != NULL ? merge(b, out, NULL, 0, &s) : BUILD_NO_MEMORY;
        if (status == BUILD_OK)
            set_view_box(header, s.hist_x, s.hist_y);
        free(s.hist_x);
        free(s.hist_y);
        if (status != BUILD_OK)
            return status;
    }
    build_encode_header(header, bytes);
    if (sys_fseeko(out, 0, SEEK_SET) != 0 || sys_fwrite(bytes, 1, sizeof bytes, out) != sizeof bytes || sys_fflush(out) != 0)
        return BUILD_WRITE_ERROR;
    return BUILD_OK;
}

enum build_status build_finish_format(struct build *b, FILE *out, enum build_format format, uint64_t pyr_thresh,
                                      struct build_header *header, size_t *runs_used)
{
    struct build_finish_opts opts = {.format = format, .pyr_thresh = pyr_thresh};
    return build_finish_opts(b, out, &opts, header, runs_used);
}

enum build_status build_finish(struct build *b, FILE *out, struct build_header *header, size_t *runs_used)
{
    return build_finish_format(b, out, BUILD_FORMAT_V1, 0, header, runs_used);
}

void build_encode_header(const struct build_header *h, unsigned char out[BUILD_HEADER_SIZE])
{
    memset(out, 0, BUILD_HEADER_SIZE);
    memcpy(out, BUILD_MAGIC, 8);
    store_le32(out + 8, BUILD_VERSION);
    store_le32(out + 12, BUILD_HEADER_SIZE);
    store_le64(out + 16, h->count);
    store_le32(out + 24, h->min_x);
    store_le32(out + 28, h->min_y);
    store_le32(out + 32, h->max_x);
    store_le32(out + 36, h->max_y);
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++)
        store_le64(out + 40 + 8 * z, h->max_pixel_count[z]);
    store_le32(out + 240, h->view_min_x);
    store_le32(out + 244, h->view_min_y);
    store_le32(out + 248, h->view_max_x);
    store_le32(out + 252, h->view_max_y);
}
