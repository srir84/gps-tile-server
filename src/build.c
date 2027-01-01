/* build.c: external merge sort and .gpt header, declared in build.h (DESIGN §5.3, §9.3). */
#define _POSIX_C_SOURCE 200809L /* fseeko and off_t with -std=c11: run files can pass 2 GB */

#include "build.h"

#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include "gpt2.h"
#include "mapstats.h"
#include "import.h"
#include "pts.h"
#include "radix.h"
#include "wm.h"
#include "sys.h"

#define OUT_CODES 8192
#define SIGN (UINT64_C(1) << 63) /* a time XOR this: unsigned numbers in the order of the times */
#define MOST_WORDS 3u

/* A point's record is `words` numbers of 64 bits: its code; with times also the time ^ SIGN; with values also these. */
struct build {
    FILE *runs;
    uint64_t *buf;          /* the chunk */
    size_t chunk_bytes;
    unsigned words;         /* 0: no input yet */
    size_t chunk_records;   /* as many fit into the chunk */
    size_t filled;
    int has_time_bounds;
    int64_t t_min;
    int64_t t_max;
    uint64_t run_start[BUILD_MAX_RUNS], run_length[BUILD_MAX_RUNS]; /* in records */
    size_t run_count;
    uint64_t total;         /* records written to the run file so far */
    struct wm_params time;  /* choose_times() */
    int64_t slot;
    const struct columns *columns; /* of the points' values, or NULL */
    int64_t first, last;           /* with values: the inputs' heads promise these times, */
    int exact;                     /* and the file will know their seconds */
    const struct columns *its;     /* the columns of the input that is being read, */
    const struct columns_map *map; /* what its names are in `columns`, */
    int64_t from, to;              /* the times that its own head promises, */
    unsigned ends;                 /* and whether they have come: bit 0 the first one, bit 1 the last */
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
    b->runs = runs;
    b->chunk_bytes = chunk_codes * sizeof(uint64_t);
    /* cmd_build asks for no more than the input when its size is known (a large --mem, a small file). */
    b->buf = sys_malloc(chunk_codes < MOST_WORDS ? MOST_WORDS * sizeof(uint64_t) : b->chunk_bytes);
    if (b->buf == NULL) {
        free(b);
        return NULL;
    }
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
    return b != NULL && b->words > 1u;
}

/* The first input decides what a record is. Returns 0, or -1 if this one has other ones. */
static int set_words(struct build *b, unsigned words)
{
    if (b->words == 0u) {
        const size_t fit = b->chunk_bytes / (words * sizeof(uint64_t));
        b->words = words;
        b->chunk_records = fit != 0u ? fit : 1u;
    }
    return b->words == words ? 0 : -1;
}

/* Sorts the records in the chunk with parallel in-place radix sort and appends them as one run. */
static enum build_status flush_run(struct build *b)
{
    if (b->filled == 0)
        return BUILD_OK;
    if (b->run_count == BUILD_MAX_RUNS)
        return BUILD_TOO_MANY_RUNS;
    radix_sort_records(b->buf, b->filled, b->words, 0);
    if (sys_fwrite(b->buf, b->words * sizeof *b->buf, b->filled, b->runs) != b->filled)
        return BUILD_TEMP_ERROR;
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

/* Reads `left` records into the chunk, or all up to the input's end if that is UINT64_MAX; full chunks become runs. The input's first bytes,
 * head[0..got), have been read already. */
static enum build_status add_records(struct build *b, FILE *in, uint64_t left, const unsigned char *head, size_t got)
{
    const size_t size = b->words * sizeof(uint64_t);
    while (left > 0u) {
        if (b->filled == b->chunk_records) {
            const enum build_status status = flush_run(b);
            if (status != BUILD_OK)
                return status;
        }
        uint64_t *record = b->buf + b->filled * b->words;
        unsigned char *const space = (unsigned char *)record;
        const size_t room = b->chunk_records - b->filled, want = (left < room ? (size_t)left : room) * size, begun = got < want ? got : want;
        memcpy(space, head, begun);
        const size_t have = begun + (want > begun ? sys_fread(space + begun, 1, want - begun, in) : 0u), n = have / size;
        head += begun;
        got -= begun;
        for (size_t i = 0u; i < n; i++, record += b->words) {
            for (unsigned w = 0u; w < b->words; w++) /* .pts is little-endian; the chunk is in this machine's order */
                record[w] = load_le64((const unsigned char *)(record + w));
            if (b->words == 1u)
                continue;
            const int64_t ts = (int64_t)record[1];
            if (ts < IMPORT_TIME_MIN || ts > IMPORT_TIME_MAX)
                return BUILD_BAD_TIME;
            if (!b->has_time_bounds)
                b->t_min = b->t_max = ts;
            b->has_time_bounds = 1;
            b->t_min = ts < b->t_min ? ts : b->t_min;
            b->t_max = ts > b->t_max ? ts : b->t_max;
            if (b->words == MOST_WORDS) {
                if (ts < b->from || ts > b->to)
                    return BUILD_BAD_TIME;
                b->ends |= (unsigned)(ts == b->from) | (unsigned)(ts == b->to) << 1;
                if (columns_translate(b->its, b->map, &record[2]) != 0)
                    return BUILD_BAD_VALUE;
                if (!b->exact) /* the file knows only its step, so points of the same place and step are in the order of their values */
                    record[1] = (uint64_t)(ts - (ts - b->time.t_epoch) % b->time.t_step);
            }
            record[1] ^= SIGN;
        }
        b->filled += n;
        if (have < want) { /* fread stops short only at the end of the file or on an error */
            if (sys_ferror(in))
                return BUILD_READ_ERROR;
            return left != UINT64_MAX ? BUILD_BAD_TIME : have % size == 0u ? BUILD_OK : BUILD_BAD_INPUT;
        }
        left -= left != UINT64_MAX ? n : 0u;
    }
    unsigned char extra = 0;
    if (b->words < MOST_WORDS && (got > 0u || sys_fread(&extra, 1, 1, in) != 0))
        return BUILD_BAD_TIME; /* trailing bytes past header count */
    return sys_ferror(in) ? BUILD_READ_ERROR : BUILD_OK;
}

enum build_status build_add_mode(struct build *b, FILE *in, int mode)
{
    /* Read up to 64 bytes (multiple of 8, >= the 60-byte head with values and the 36-byte timed header) so .gpt/.gpt2 headers (16B),
     * valid timed .pts headers (36B, total length ≡ 4 mod 8), and untimed legacy .pts (8*N) —
     * even one whose first 36 bytes happen to spell a 0-count timed header — are unambiguously
     * distinguished. */
    unsigned char head[64];
    size_t got = sys_fread(head, 1, sizeof head, in);
    if (got >= 16u && build_is_gpt(head))
        return BUILD_GPT_INPUT;
    if (mode != 1 && pts_has_values(head, got))
        return BUILD_VALUES_NEED_FILE;
    uint64_t count = 0;
    const int timed = got >= IMPORT_TIMED_HEADER_SIZE && import_decode_timed_header(head, &count) == 0;
    if (mode == 2 && !timed)
        return sys_ferror(in) ? BUILD_READ_ERROR : BUILD_BAD_TIME;
    if (timed && mode != 1 && count > UINT64_MAX / IMPORT_TIMED_RECORD_SIZE) /* for add_records() the largest number means all that come */
        return BUILD_BAD_TIME;
    /* A valid 0-count timed stream is exactly 36 bytes; extra bytes in a 64-byte probe belong
     * to a legacy 8*N stream (or if total length ≡ 4 mod 8, fail as BUILD_BAD_INPUT at EOF). */
    if (timed && (mode == 2 || (mode == 0 && (count > 0u || got == IMPORT_TIMED_HEADER_SIZE))))
        return set_words(b, 2u) != 0 ? BUILD_MIXED_INPUT : add_records(b, in, count, head + IMPORT_TIMED_HEADER_SIZE, got - IMPORT_TIMED_HEADER_SIZE);
    if (got == 0u)
        return sys_ferror(in) ? BUILD_READ_ERROR : BUILD_OK;
    return set_words(b, 1u) != 0 ? BUILD_MIXED_INPUT : add_records(b, in, UINT64_MAX, head, got);
}

enum build_status build_add(struct build *b, FILE *in)
{
    return build_add_mode(b, in, 0);
}

/* The time steps for points whose times are from first to last. */
static enum build_status choose_times(struct build *b, const struct build_finish_opts *opts, int64_t first, int64_t last)
{
    const uint32_t step = opts != NULL ? opts->time_step : 0u;
    if (opts != NULL && opts->has_grid)
        return step == 0u || gpt2_compute_epoch_slot(opts->grid_anchor, step, first, &b->slot, NULL) != 0 ||
                       (opts->has_slot && b->slot != opts->want_slot) || gpt2_slot_wm_params(opts->grid_anchor, step, b->slot, first, last, &b->time) != 0
                   ? BUILD_BAD_GRID_SLOT
                   : BUILD_OK;
    if (wm_choose_params(first, last, step, &b->time, opts != NULL ? opts->min_time_step_out : NULL) != 0)
        return BUILD_TIME_STEP_TOO_SMALL;
    if (opts != NULL && opts->seconds && step == 0u && b->time.t_step > WM_SECONDS_MOST_STEP) /* the longest one may be enough */
        (void)wm_choose_params(first, last, WM_SECONDS_MOST_STEP, &b->time, NULL);
    return BUILD_OK;
}

enum build_status build_set_values(struct build *b, const struct columns *cs, int64_t first, int64_t last, const struct build_finish_opts *opts)
{
    b->columns = cs;
    b->first = first;
    b->last = last;
    b->exact = opts->seconds;
    (void)set_words(b, MOST_WORDS);
    return choose_times(b, opts, first, last);
}

enum build_status build_add_values(struct build *b, FILE *in, uint64_t size, const struct columns *its, const struct columns_map *map)
{
    unsigned char head[PTS_HEAD];
    struct pts_head h;
    if (sys_fread(head, 1u, sizeof head, in) != sizeof head)
        return sys_ferror(in) ? BUILD_READ_ERROR : BUILD_BAD_TIME;
    if (pts_decode_head(head, size, &h) != 0)
        return BUILD_BAD_TIME;
    b->its = its;
    b->map = map;
    b->from = h.first;
    b->to = h.last;
    b->ends = 0u;
    const enum build_status st = add_records(b, in, h.points, head, 0u);
    if (st != BUILD_OK)
        return st;
    if (h.points != 0u && b->ends != 3u) /* its earliest and latest points must be there */
        return BUILD_BAD_TIME;
    /* The points' names were taken for those of the list that was read before. If another file is in its place by now, the list's checksum is another one. */
    unsigned char sum[4];
    const int same = sys_fread(sum, 1u, sizeof sum, in) == sizeof sum && memcmp(sum, its->bytes, sizeof sum) == 0;
    return same && sys_fseeko(in, (off_t)(h.list - sizeof sum), SEEK_CUR) == 0 ? BUILD_OK : BUILD_READ_ERROR;
}

/* One run during the merge: a window of its records, refilled from the run file. */
struct run {
    uint64_t pos, left; /* next record to load from the file, and how many are still there */
    uint64_t *buf;
    size_t have, next;
};

static int run_load(struct run *r, FILE *runs, size_t window, unsigned words)
{
    const size_t n = r->left < window ? (size_t)r->left : window;
    r->next = 0;
    r->have = n;
    if (n == 0)
        return 0;
    if (sys_fseeko(runs, (off_t)(r->pos * words * sizeof(uint64_t)), SEEK_SET) != 0 ||
        sys_fread(r->buf, words * sizeof(uint64_t), n, runs) != n)
        return -1;
    r->pos += n;
    r->left -= n;
    return 0;
}

/* 1 if run a's next record comes before run b's. */
static int comes_first(const struct run *a, const struct run *b, unsigned words)
{
    const uint64_t *const x = a->buf + a->next * words, *const y = b->buf + b->next * words;
    for (unsigned w = 0u; w < words; w++) {
        if (x[w] != y[w])
            return x[w] < y[w];
    }
    return 0;
}

/* Min-heap of run numbers, ordered by each run's next record. */
static void sift_down(size_t *heap, size_t n, const struct run *runs, size_t i, unsigned words)
{
    for (;;) {
        size_t smallest = i, left = 2 * i + 1, right = left + 1;
        if (left < n && comes_first(&runs[heap[left]], &runs[heap[smallest]], words))
            smallest = left;
        if (right < n && comes_first(&runs[heap[right]], &runs[heap[smallest]], words))
            smallest = right;
        if (smallest == i)
            return;
        size_t swap = heap[i];
        heap[i] = heap[smallest];
        heap[smallest] = swap;
        i = smallest;
    }
}

/* Merges every run into `out` (v1 flat codes) or `v2` (streaming .gpt2 superblocks; meta: the memory for its lists), counting stats. */
static enum build_status merge(struct build *b, FILE *out, struct gpt2_writer *v2, uint64_t meta, struct mapstats_count *s, struct build_header *h)
{
    enum build_status status = BUILD_NO_MEMORY;
    const unsigned words = b->words;
    size_t n = b->run_count, used = 0;
    struct run *runs = sys_calloc(n, sizeof *runs);
    size_t *heap = sys_calloc(n, sizeof *heap);
    unsigned char *out_buf = v2 == NULL ? sys_malloc(OUT_CODES * sizeof(uint64_t)) : NULL;
    if (runs == NULL || heap == NULL || (v2 == NULL && out_buf == NULL))
        goto done;
    /* The sort buffer is freed by now: windows share its size (minus v2 directory metadata) to stay near --mem. */
    uint64_t window = (meta < b->chunk_bytes ? b->chunk_bytes - meta : 0u) / n;
    window = window < BUILD_MERGE_MIN ? BUILD_MERGE_MIN : window > BUILD_MERGE_MOST ? BUILD_MERGE_MOST : window;
    window /= words * sizeof(uint64_t);
    for (size_t i = 0; i < n; i++) {
        runs[i].buf = sys_malloc((size_t)window * words * sizeof(uint64_t));
        if (runs[i].buf == NULL)
            goto done;
        runs[i].pos = b->run_start[i];
        runs[i].left = b->run_length[i];
        if (run_load(&runs[i], b->runs, (size_t)window, words) != 0) {
            status = BUILD_TEMP_ERROR;
            goto done;
        }
        heap[i] = i;
    }
    for (size_t i = n / 2; i-- > 0;)
        sift_down(heap, n, runs, i, words);

    while (n > 0) {
        struct run *r = &runs[heap[0]];
        const uint64_t *const record = r->buf + r->next * words;
        mapstats_count_point(s, h, record[0]);
        status = BUILD_OK;
        if (v2 == NULL) {
            store_le64(out_buf + sizeof(uint64_t) * used++, record[0]);
            if (used == OUT_CODES) {
                status = sys_fwrite(out_buf, sizeof(uint64_t), used, out) == used ? BUILD_OK : BUILD_WRITE_ERROR;
                used = 0;
            }
        } else if (words == 1u) {
            status = gpt2_writer_push(v2, record[0]);
        } else {
            status = gpt2_writer_push_values(v2, record[0], (int64_t)(record[1] ^ SIGN), words > 2u ? record[2] : 0u);
        }
        if (status != BUILD_OK)
            goto done;
        if (++r->next == r->have) {
            if (run_load(r, b->runs, (size_t)window, words) != 0) {
                status = BUILD_TEMP_ERROR;
                goto done;
            }
            if (r->have == 0) /* this run is used up */
                heap[0] = heap[--n];
        }
        sift_down(heap, n, runs, 0, words);
    }
    status = used == 0u || sys_fwrite(out_buf, sizeof(uint64_t), used, out) == used ? BUILD_OK : BUILD_WRITE_ERROR;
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

    if (b->words > 1u && format != BUILD_FORMAT_V2)
        return BUILD_TIME_NEEDS_V2;

    if (opts != NULL && opts->has_grid) {
        if (format != BUILD_FORMAT_V2)
            return BUILD_TIME_NEEDS_V2;
        if (b->words < 2u || b->total == 0u || user_step == 0u)
            return BUILD_BAD_GRID_SLOT;
    }

    if (format == BUILD_FORMAT_V2) {
        const struct wm_params *wm_ptr = NULL;
        struct wm_tmp_factory tmp = {
            .open = (opts != NULL && opts->open_tmp != NULL) ? opts->open_tmp : default_open_tmp,
            .ctx = opts != NULL ? opts->tmp_ctx : NULL,
        };
        if (b->words > 1u && b->total > 0u) {
            if (b->columns == NULL)
                status = choose_times(b, opts, b->t_min, b->t_max);
            else if (b->t_min != b->first || b->t_max != b->last)
                status = BUILD_BAD_TIME;
            if (status != BUILD_OK)
                return status;
            wm_ptr = &b->time;
        }

        struct gpt2_writer *v2 = NULL;
        status = gpt2_writer_start_timed(out, b->total, pyr_thresh, wm_ptr, &tmp, (uint64_t)b->chunk_bytes, &v2);
        if (status != BUILD_OK)
            return status;
        if (opts != NULL && opts->has_grid)
            gpt2_writer_set_epoch_slot(v2, opts->grid_anchor, b->slot, b->t_min);
        if (opts != NULL && opts->by_time)
            status = gpt2_writer_set_time_order(v2);
        if (status == BUILD_OK && opts != NULL && opts->seconds)
            status = gpt2_writer_set_seconds(v2);
        if (status == BUILD_OK && b->columns != NULL && b->total > 0u)
            status = gpt2_writer_set_values(v2, b->columns);
        if (status == BUILD_OK && b->run_count > 0) {
            struct mapstats_count s;
            const uint64_t meta = wm_ptr != NULL ? gpt2_writer_meta_bytes_timed(b->total, pyr_thresh, wm_ptr->wm_bits)
                                                 : gpt2_writer_meta_bytes(b->total, pyr_thresh);
            status = mapstats_count_start(&s) == 0 ? merge(b, out, v2, meta, &s, header) : BUILD_NO_MEMORY;
            mapstats_count_end(&s, header);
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
        struct mapstats_count s;
        status = mapstats_count_start(&s) == 0 ? merge(b, out, NULL, 0, &s, header) : BUILD_NO_MEMORY;
        mapstats_count_end(&s, header);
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
