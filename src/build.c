/* build.c: points become a file, and the .gpt header, declared in build.h (DESIGN §5.3, §9.3). sorter.c brings them into order. */
#define _POSIX_C_SOURCE 200809L /* fseeko and off_t with -std=c11 */

#include "build.h"

#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include "gpt2.h"
#include "mapstats.h"
#include "import.h"
#include "pts.h"
#include "sorter.h"
#include "tracks.h"
#include "wm.h"
#include "sys.h"

#define OUT_CODES 8192
#define SIGN (UINT64_C(1) << 63) /* a time XOR this: unsigned numbers in the order of the times */

/* A point's record is its code; with times also the time ^ SIGN; with values also these. */
struct build {
    struct sorter sort;     /* has no words as long as there was no input */
    int has_time_bounds;
    int64_t t_min;
    int64_t t_max;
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
    /* cmd_build asks for no more than the input when its size is known (a large --mem, a small file). */
    if (b != NULL && sorter_begin(&b->sort, chunk_codes * sizeof(uint64_t), runs) != 0) {
        free(b);
        return NULL;
    }
    return b;
}

void build_free(struct build *b)
{
    if (b == NULL)
        return;
    sorter_free(&b->sort);
    free(b);
}

int build_is_timed(const struct build *b)
{
    return b != NULL && b->sort.words > 1u;
}

/* The first input decides what a record is. Returns 0, or -1 if this one has other ones. */
static int set_words(struct build *b, unsigned words)
{
    if (b->sort.words == 0u)
        sorter_set_words(&b->sort, words);
    return b->sort.words == words ? 0 : -1;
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
    struct sorter *const s = &b->sort;
    const unsigned words = s->words;
    const size_t size = words * sizeof(uint64_t);
    while (left > 0u) {
        if (s->filled == s->room) {
            const enum build_status status = sorter_flush(s);
            if (status != BUILD_OK)
                return status;
        }
        uint64_t *record = s->chunk + s->filled * words;
        unsigned char *const space = (unsigned char *)record;
        const size_t room = s->room - s->filled, want = (left < room ? (size_t)left : room) * size, begun = got < want ? got : want;
        memcpy(space, head, begun);
        const size_t have = begun + (want > begun ? sys_fread(space + begun, 1, want - begun, in) : 0u), n = have / size;
        head += begun;
        got -= begun;
        for (size_t i = 0u; i < n; i++, record += words) {
            for (unsigned w = 0u; w < words; w++) /* .pts is little-endian; the chunk is in this machine's order */
                record[w] = load_le64((const unsigned char *)(record + w));
            if (words == 1u)
                continue;
            const int64_t ts = (int64_t)record[1];
            if (ts < IMPORT_TIME_MIN || ts > IMPORT_TIME_MAX)
                return BUILD_BAD_TIME;
            if (!b->has_time_bounds)
                b->t_min = b->t_max = ts;
            b->has_time_bounds = 1;
            b->t_min = ts < b->t_min ? ts : b->t_min;
            b->t_max = ts > b->t_max ? ts : b->t_max;
            if (words == SORTER_WORDS) {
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
        s->filled += n;
        if (have < want) { /* fread stops short only at the end of the file or on an error */
            if (sys_ferror(in))
                return BUILD_READ_ERROR;
            return left != UINT64_MAX ? BUILD_BAD_TIME : have % size == 0u ? BUILD_OK : BUILD_BAD_INPUT;
        }
        left -= left != UINT64_MAX ? n : 0u;
    }
    unsigned char extra = 0;
    if (words < SORTER_WORDS && (got > 0u || sys_fread(&extra, 1, 1, in) != 0))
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
    (void)set_words(b, SORTER_WORDS);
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

/* What is made of the points in order: a .gpt2, or the codes of a .gpt */
struct output {
    unsigned words;
    struct mapstats_count stats;
    struct build_header *header;
    struct gpt2_writer *v2; /* or NULL, and then: */
    FILE *out;
    size_t used;
    unsigned char codes[OUT_CODES * sizeof(uint64_t)];
};

static enum build_status put_point(void *ctx, const uint64_t *record)
{
    struct output *const o = ctx;
    mapstats_count_point(&o->stats, o->header, record[0]);
    if (o->v2 != NULL)
        return o->words == 1u ? gpt2_writer_push(o->v2, record[0]) : gpt2_writer_push_values(o->v2, record[0], (int64_t)(record[1] ^ SIGN), o->words > 2u ? record[2] : 0u);
    store_le64(o->codes + sizeof(uint64_t) * o->used++, record[0]);
    if (o->used < OUT_CODES)
        return BUILD_OK;
    o->used = 0u;
    return sys_fwrite(o->codes, sizeof(uint64_t), OUT_CODES, o->out) == OUT_CODES ? BUILD_OK : BUILD_WRITE_ERROR;
}

/* Puts all points into `out`, or into v2 (whose lists take `meta` bytes), and counts what the header says of them. */
static enum build_status merge(struct build *b, FILE *out, struct gpt2_writer *v2, uint64_t meta, struct build_header *h)
{
    struct output *const o = sys_malloc(sizeof *o);
    enum build_status status = BUILD_NO_MEMORY;
    if (o != NULL && mapstats_count_start(&o->stats) == 0) {
        o->words = b->sort.words;
        o->header = h;
        o->v2 = v2;
        o->out = out;
        o->used = 0u;
        /* The chunk's memory is free by now: the runs share what the writer leaves of it. */
        status = sorter_merge(&b->sort, meta < b->sort.bytes ? b->sort.bytes - meta : 0u, put_point, o);
        if (status == BUILD_OK && o->used != 0u && sys_fwrite(o->codes, sizeof(uint64_t), o->used, out) != o->used)
            status = BUILD_WRITE_ERROR;
        mapstats_count_end(&o->stats, h);
    }
    free(o);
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

    enum build_status status = sorter_end(&b->sort);
    if (status != BUILD_OK)
        return status;
    const unsigned words = b->sort.words;
    const uint64_t total = b->sort.total;
    *runs_used = b->sort.run_count;
    memset(header, 0, sizeof *header);

    if (words > 1u && format != BUILD_FORMAT_V2)
        return BUILD_TIME_NEEDS_V2;

    if (opts != NULL && opts->has_grid) {
        if (format != BUILD_FORMAT_V2)
            return BUILD_TIME_NEEDS_V2;
        if (words < 2u || total == 0u || user_step == 0u)
            return BUILD_BAD_GRID_SLOT;
    }

    if (format == BUILD_FORMAT_V2) {
        const struct wm_params *wm_ptr = NULL;
        struct wm_tmp_factory tmp = {
            .open = (opts != NULL && opts->open_tmp != NULL) ? opts->open_tmp : default_open_tmp,
            .ctx = opts != NULL ? opts->tmp_ctx : NULL,
        };
        if (words > 1u && total > 0u) {
            if (b->columns == NULL)
                status = choose_times(b, opts, b->t_min, b->t_max);
            else if (b->t_min != b->first || b->t_max != b->last)
                status = BUILD_BAD_TIME;
            if (status != BUILD_OK)
                return status;
            wm_ptr = &b->time;
        }

        struct gpt2_writer *v2 = NULL;
        uint64_t taken = wm_ptr != NULL ? gpt2_writer_meta_bytes_timed(total, pyr_thresh, wm_ptr->wm_bits) : gpt2_writer_meta_bytes(total, pyr_thresh);
        status = gpt2_writer_start_timed(out, total, pyr_thresh, wm_ptr, &tmp, (uint64_t)b->sort.bytes, &v2);
        if (status != BUILD_OK)
            return status;
        if (opts != NULL && opts->has_grid)
            gpt2_writer_set_epoch_slot(v2, opts->grid_anchor, b->slot, b->t_min);
        if (opts != NULL && opts->by_time)
            status = gpt2_writer_set_time_order(v2);
        if (status == BUILD_OK && opts != NULL && opts->seconds)
            status = gpt2_writer_set_seconds(v2);
        if (status == BUILD_OK && b->columns != NULL && total > 0u)
            status = gpt2_writer_set_values(v2, b->columns);
        if (status == BUILD_OK && b->columns != NULL && total > 0u && opts != NULL && opts->tracks != 0u) {
            /* While the runs are merged the points are sorted once more, by their names, in most of the memory. */
            const uint64_t left = taken < b->sort.bytes ? b->sort.bytes - taken : 0u, most = left / 4u * 3u > TRACKS_LEAST ? left / 4u * 3u : TRACKS_LEAST;
            status = gpt2_writer_set_tracks(v2, opts->tracks - 1u, most);
            taken += most;
        }
        if (status == BUILD_OK && total > 0u)
            status = merge(b, out, v2, taken, header);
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
    status = total > 0u ? merge(b, out, NULL, 0u, header) : BUILD_OK;
    if (status != BUILD_OK)
        return status;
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
