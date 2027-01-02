/* ztable.c: reads .gpzone headers and .gpzt tables, and answers from them (ztable.h). The browser reader has this file, too. */
#define _POSIX_C_SOURCE 200809L
#include "ztable.h"

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "area.h"
#include "gpt2.h"
#include "import.h"
#include "remote.h"
#include "sys.h"
#include "threadctx.h"
#include "wm.h"

static uint32_t load32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t load64(const unsigned char *p)
{
    return (uint64_t)load32(p) | (uint64_t)load32(p + 4) << 32;
}

static void store(unsigned char *p, uint64_t v, size_t bytes)
{
    for (size_t i = 0u; i < bytes; i++)
        p[i] = (unsigned char)(v >> (8u * i));
}

static uint32_t crc_of(const unsigned char *p, size_t n)
{
    return (uint32_t)crc32(0u, p, (uInt)n);
}

int text_is_plain(const char *s, size_t size)
{
    const unsigned char *p = (const unsigned char *)s, *end = p + size;
    while (p < end) {
        const unsigned c = *p++, need = c >= 0xf0u ? 3u : c >= 0xe0u ? 2u : c >= 0xc2u ? 1u : 0u;
        const unsigned next = need == 0u || p == end ? 0u : *p;
        /* C0 controls and DEL, stray or overlong bytes, C1 controls, surrogates, beyond U+10FFFF */
        if (c < 0x20u || c == 0x7fu || (c >= 0x80u && need == 0u) || c > 0xf4u || need > (size_t)(end - p) ||
            ((c == 0xc2u || c == 0xe0u) && next < 0xa0u) || (c == 0xedu && next >= 0xa0u) || (c == 0xf0u && next < 0x90u) ||
            (c == 0xf4u && next >= 0x90u))
            return 0;
        for (const unsigned char *last = p + need; p < last; p++) {
            if ((*p & 0xc0u) != 0x80u)
                return 0;
        }
    }
    return 1;
}

/* ---- Zones ---- */

int zones_read_head(const unsigned char *data, uint64_t size, struct zones_head *out)
{
    static const unsigned char zero[16];
    if (size < ZONES_HEADER || size > ZONES_MOST_BYTES || memcmp(data, "GPSZONE1\1\0\0", 12) != 0 || memcmp(data + 44, zero, 16) != 0 ||
        crc_of(data, 60) != load32(data + 60))
        return -1;
    *out = (struct zones_head){load32(data + 12), load32(data + 16), load32(data + 20), load32(data + 24), load32(data + 28), load32(data + 32),
                               load32(data + 36), load32(data + 40), 0u, 0u};
    if (out->zones == 0u || out->zones > ZONES_MOST || (uint64_t)out->names_bytes + out->shapes_bytes != size - ZONES_HEADER)
        return -1;
    gpt2_fingerprint(data, ZONES_HEADER, &out->fp1, &out->fp2);
    return 0;
}

/* The next text of least to most bytes: UTF-8 without control characters. */
static int next_text(const unsigned char **p, const unsigned char *end, uint64_t least, uint64_t most, const char **text, uint32_t *size)
{
    uint64_t n = 0u;
    if (gpt2_decode_leb128(p, end, &n) != 0 || n < least || n > most || n > (uint64_t)(end - *p) || !text_is_plain((const char *)*p, (size_t)n))
        return -1;
    *text = (const char *)*p;
    *size = (uint32_t)n;
    *p += n;
    return 0;
}

int zones_read_names(const unsigned char *names, const struct zones_head *h, struct zone_label *out)
{
    const unsigned char *p = names, *end = names + h->names_bytes;
    if (crc_of(names, h->names_bytes) != h->names_crc)
        return -1;
    for (uint32_t i = 0u; i < h->zones; i++) {
        struct zone_label *z = &out[i];
        if (next_text(&p, end, 1u, ZONES_MOST_ID, &z->id, &z->id_size) != 0 || next_text(&p, end, 0u, ZONES_MOST_NAME, &z->name, &z->name_size) != 0)
            return -1;
    }
    return p == end ? 0 : -1;
}

/* ---- Tables ---- */

int ztable_read(int fd, void *buf, size_t size, uint64_t at)
{
    unsigned char *p = buf;
    while (size > 0u) {
        if (threadctx_ended(1)) {
            errno = ECANCELED;
            return -1;
        }
        const ssize_t got = sys_pread(fd, p, size, (off_t)at);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0) {
            errno = got == 0 ? 0 : errno;
            return -1;
        }
        p += got;
        size -= (size_t)got;
        at += (uint64_t)got;
    }
    return 0;
}

/* Whether these bytes have the CRC-32 `crc`, or if that is NULL the one in their last 4 (that goes on from `start`). Of a file on a server
 * (remote.h) wrong ones are fetched again. */
static int came_right(int fd, const unsigned char *data, size_t size, uint64_t at, uint32_t start, const uint32_t *crc)
{
    const size_t n = crc != NULL ? size : size - 4u;
    const int right = crc32(start, data, (uInt)n) == (crc != NULL ? *crc : load32(data + n));
    if (!right)
        remote_wrong(fd, at, size);
    return right;
}

uint32_t ztable_row_start(uint64_t fp1, uint64_t fp2, const unsigned char zones[ZONES_HEADER])
{
    unsigned char b[20];
    store(b, fp1, 8);
    store(b + 8, fp2, 8);
    memcpy(b + 16, zones + 60, 4); /* the CRC-32 of the zones' header */
    return crc_of(b, sizeof b);
}

int ztable_describe(struct ztable *t, const struct zones_file *file, uint64_t *base)
{
    const struct tilefile *tf = file->tf;
    struct area_time_grid g = {0, 0u, 0u, 0u};
    if (tf->format != TILEFILE_FORMAT_V2 || (tilefile_has_time(tf) && (area_file_grid(tf, &g) != AREA_OK || g.hi > UINT16_MAX)))
        return -1; /* a .gpt has no fingerprint: nothing says which one a table was made from */
    t->fp1 = file->fp1;
    t->fp2 = file->fp2;
    t->count = tf->header.count;
    t->data_bytes = tf->size;
    t->epoch = g.epoch;
    t->step = tilefile_has_time(tf) ? wm_get_params(tilefile_wm(tf))->t_step : 0u;
    t->first = (uint32_t)g.lo;
    t->last = (uint32_t)g.hi;
    *base = g.base;
    return 0;
}

void ztable_write_header(const struct ztable *t, unsigned char out[ZTABLE_HEADER])
{
    const uint64_t size[3] = {t->zones_bytes, t->block_bytes, (uint64_t)(ztable_blocks(t) + 1u) * ztable_row_bytes(ztable_columns(t))};
    uint64_t at = ZTABLE_HEADER;
    memset(out, 0, ZTABLE_HEADER);
    memcpy(out, "GPSSIDE1\1\0\0\0GPZT", 16);
    store(out + 16, t->fp1, 8);
    store(out + 24, t->fp2, 8);
    store(out + 32, t->count, 8);
    store(out + 40, t->data_bytes, 8);
    store(out + 56, 3u, 4);
    for (size_t i = 0u; i < 3u; i++) {
        unsigned char *section = out + 64 + 24 * i;
        memcpy(section, &"ZONEDATAROWS"[4 * i], 4);
        store(section + 4, t->crc[i], 4);
        store(section + 8, at, 8);
        store(section + 16, size[i], 8);
        at += size[i];
    }
    store(out + 48, at, 8);
    store(out + 160, (uint64_t)t->epoch, 8);
    store(out + 168, t->step, 4);
    store(out + 172, t->first, 4);
    store(out + 176, t->last, 4);
    store(out + 180, t->zones.zones, 4);
    store(out + 184, t->kind, 4);
    store(out + 508, crc_of(out, 508), 4);
}

static uint64_t rows_at(const struct ztable *t)
{
    return ZTABLE_HEADER + (uint64_t)t->zones_bytes + t->block_bytes;
}

/* Why bytes that must be there couldn't be read. Where nobody knows the size of a file, one that ends too early isn't a table. */
static enum ztable_status short_file(uint64_t size)
{
    if (errno == 0 && size == 0u)
        return ZTABLE_NOT_ONE;
    errno = errno != 0 ? errno : EIO; /* 0: it has become shorter meanwhile */
    return ZTABLE_IO_ERROR;
}

enum ztable_status ztable_open(int fd, uint64_t size, int names, struct ztable **out)
{
    const uint64_t known = size;
    unsigned char head[ZTABLE_HEADER + ZONES_HEADER], again[ZTABLE_HEADER];
    const unsigned char *const zones = head + ZTABLE_HEADER;
    enum ztable_status status = ZTABLE_NOT_ONE;
    struct ztable *t = NULL;
    if (size != 0u && size < sizeof head)
        return status;
    if (ztable_read(fd, head, sizeof head, 0u) != 0)
        return short_file(known);
    if (remote_index_of(fd) != NULL && (!came_right(fd, head, sizeof again, 0u, 0u, NULL) || !came_right(fd, zones, ZONES_HEADER, sizeof again, 0u, NULL)))
        return status;
    size = size != 0u ? size : load64(head + 48);
    t = sys_calloc(1u, sizeof *t);
    if (t == NULL)
        return ZTABLE_NO_MEMORY;
    t->fd = fd;
    t->size = size;
    t->fp1 = load64(head + 16);
    t->fp2 = load64(head + 24);
    t->count = load64(head + 32);
    t->data_bytes = load64(head + 40);
    t->epoch = (int64_t)load64(head + 160);
    t->step = load32(head + 168);
    t->first = load32(head + 172);
    t->last = load32(head + 176);
    t->zones.zones = load32(head + 180);
    t->zones_bytes = load32(head + 80);
    t->block_bytes = load64(head + 104);
    for (size_t i = 0u; i < 3u; i++)
        t->crc[i] = load32(head + 68 + 24 * i);
    t->row_start = ztable_row_start(t->fp1, t->fp2, zones);
    /* What the header says about itself is right if writing it again gives the same bytes. Not so what it says about the rest. */
    ztable_write_header(t, again);
    const uint32_t count = t->zones.zones;
    if (memcmp(head, again, sizeof again) != 0 || load64(head + 48) != size || t->first > t->last || t->last > UINT16_MAX ||
        t->block_bytes > size ||
        (t->step == 0u ? t->epoch != 0 || t->last != 0u : t->epoch < IMPORT_TIME_MIN || t->epoch > IMPORT_TIME_MAX) ||
        zones_read_head(zones, t->zones_bytes, &t->zones) != 0 || t->zones.zones != count)
        goto failed;
    t->text = names ? sys_malloc(t->zones.names_bytes + 1u) : NULL;
    t->names = names ? sys_calloc(count, sizeof *t->names) : NULL;
    if (names && (t->text == NULL || t->names == NULL)) {
        status = ZTABLE_NO_MEMORY;
        goto failed;
    }
    if (names && ztable_read(fd, t->text, t->zones.names_bytes, sizeof head) != 0) {
        status = short_file(known);
        if (remote_missing == 0u)
            goto failed; /* else only the names aren't here yet: the caller can already find out what else is needed */
    } else if (names && ((remote_index_of(fd) != NULL && !came_right(fd, t->text, t->zones.names_bytes, sizeof head, 0u, &t->zones.names_crc)) ||
                         zones_read_names(t->text, &t->zones, t->names) != 0)) {
        goto failed;
    }
    *out = t;
    return ZTABLE_OK;
failed:
    t->fd = -1;
    ztable_close(t);
    return status;
}

void ztable_close(struct ztable *t)
{
    if (t == NULL)
        return;
    if (t->fd >= 0)
        sys_close(t->fd);
    free(t->names);
    free(t->text);
    free(t);
}

const char *ztable_unfit(const struct ztable *t, const struct zones_file *file, const struct ztable *first)
{
    struct ztable of;
    uint64_t base;
    return ztable_describe(&of, file, &base) != 0 || t->fp1 != of.fp1 || t->fp2 != of.fp2 || t->count != of.count || t->data_bytes != of.data_bytes ||
                   t->epoch != of.epoch || t->step != of.step || t->first != of.first || t->last != of.last
               ? "was made from other data: gpstiles zones makes it again"
           : t->zones.fp1 != first->zones.fp1 || t->zones.fp2 != first->zones.fp2
               ? "was made from other zones than the first: gpstiles zones makes them again"
               : NULL;
}

/* ---- Answers ---- */

/* Holds one row of a table, and if that was needed the block behind it. */
struct reader {
    const struct ztable *t;
    uint32_t block;      /* UINT32_MAX: none yet */
    unsigned char *row;  /* where the block lies (offset, size, CRC-32), a total for each column, the row's number, CRC-32 */
    uint64_t *before;    /* before[c * 64 + s]: points of column c before step s of the block; NULL until a step inside a block is asked for */
    int has_before;      /* it is this block's */
    unsigned char *bytes;
    size_t bytes_room;
};

static enum zonal_status failed_read(void)
{
    return errno == 0 ? ZONAL_CORRUPT : ZONAL_IO_ERROR;
}

static enum zonal_status read_row(struct reader *p, uint32_t block)
{
    const uint32_t size = ztable_row_bytes(ztable_columns(p->t));
    const uint64_t at = rows_at(p->t) + (uint64_t)block * size;
    p->block = UINT32_MAX;
    p->has_before = 0;
    if (ztable_read(p->t->fd, p->row, size, at) != 0) {
        if (remote_missing == 0u)
            return failed_read();
        memset(p->row, 0, size); /* it isn't here yet: the answer won't count, but it asks for all that it needs */
    } else if (!came_right(p->t->fd, p->row, size, at, p->t->row_start, NULL) || load32(p->row + size - 8) != block) {
        return ZONAL_CORRUPT;
    } else { /* no column has more points than there are, and at the end they are all there */
        for (uint32_t i = 16u; i < size - 8u; i += 8u)
            if (load64(p->row + i) > p->t->count)
                return ZONAL_CORRUPT;
        if (block == ztable_blocks(p->t) && load64(p->row + 16) != p->t->count)
            return ZONAL_CORRUPT;
    }
    p->block = block;
    return ZONAL_OK;
}

/* A block's numbers lie column after column. Each is a LEB128 number: twice a count of points above 0, or twice how many 0 follow, and 1. */
static APART enum zonal_status read_block(struct reader *p)
{
    const struct ztable *t = p->t;
    const size_t columns = ztable_columns(t), cells = columns * ZTABLE_STEPS;
    const uint64_t at = load64(p->row);
    const uint32_t size = load32(p->row + 8), crc = load32(p->row + 12);
    const int unknown = remote_missing != 0u && at == 0u; /* the row isn't here yet */
    if (!unknown && (at < (uint64_t)ZTABLE_HEADER + t->zones_bytes || at > rows_at(t) || size > rows_at(t) - at || size == 0u || size > cells * 10u))
        return ZONAL_CORRUPT;
    if (p->before == NULL)
        p->before = sys_malloc(cells * sizeof *p->before);
    if (size > p->bytes_room) {
        free(p->bytes);
        p->bytes = sys_malloc(size);
        p->bytes_room = p->bytes == NULL ? 0u : size;
    }
    if (p->before == NULL || (size > 0u && p->bytes == NULL))
        return ZONAL_NO_MEMORY;
    if (unknown || ztable_read(t->fd, p->bytes, size, at) != 0) {
        if (remote_missing == 0u)
            return failed_read();
        memset(p->before, 0, cells * sizeof *p->before);
        p->has_before = 1;
        return ZONAL_OK;
    }
    if (!came_right(t->fd, p->bytes, size, at, 0u, &crc))
        return ZONAL_CORRUPT;
    const unsigned char *b = p->bytes, *end = b + size;
    uint64_t zeros = 0u, sum = 0u, token = 0u;
    for (size_t i = 0u; i < cells; i++) {
        if (i % ZTABLE_STEPS == 0u)
            sum = load64(p->row + 16 + 8 * (i / ZTABLE_STEPS));
        p->before[i] = sum;
        if (zeros > 0u) {
            zeros--;
            continue;
        }
        const uint64_t last = token;
        if (gpt2_decode_leb128(&b, end, &token) != 0 || token < 2u || (token & last & 1u) != 0u) /* the last: two runs of 0 are one */
            return ZONAL_CORRUPT;
        if (token & 1u)
            zeros = (token >> 1) - 1u;
        else if (token >> 1 > t->count - sum)
            return ZONAL_CORRUPT;
        else
            sum += token >> 1;
    }
    if (b != end || zeros != 0u)
        return ZONAL_CORRUPT;
    p->has_before = 1;
    return ZONAL_OK;
}

/* Adds the points of each column in the steps before `step` to sum[0], sum[stride], ... The table's own step 0 is `from`. */
static APART enum zonal_status add_before(struct reader *p, int64_t step, int64_t from, const uint32_t *columns, size_t n, uint64_t *sum, size_t stride)
{
    const struct ztable *t = p->t;
    enum zonal_status status = ZONAL_OK;
    if (step <= from + t->first)
        return status;
    const uint32_t at = step > from + t->last ? ztable_blocks(t) * ZTABLE_STEPS : (uint32_t)(step - from) - (t->first - t->first % ZTABLE_STEPS);
    const uint32_t block = at / ZTABLE_STEPS, inside = at % ZTABLE_STEPS;
    if (block != p->block)
        status = read_row(p, block);
    if (status == ZONAL_OK && inside != 0u && !p->has_before)
        status = read_block(p);
    for (size_t i = 0u; status == ZONAL_OK && i < n; i++)
        sum[i * stride] += inside != 0u ? p->before[columns[i] * ZTABLE_STEPS + inside] : load64(p->row + 16 + 8 * (size_t)columns[i]);
    return status;
}

/* 1 if there can be points that give these numbers. A sum has all the points of the one before it. Of the points in any zone, `several` are in two
 * of them at least; the others are in one alone. A zone has at most `several` of the first kind: what it has beyond that are its alone. */
static int make_sense(const uint64_t *sum, size_t stride, uint32_t zones, int all)
{
    for (size_t i = 0u; i + 1u < stride; i++) {
        uint64_t n[ZTABLE_EXTRA + 1u] = {0u}, together = 0u, alone = 0u; /* all points, those in any zone, in several, and in this zone */
        for (size_t c = 0u; c < ZTABLE_EXTRA + (size_t)zones; c++) {
            const uint64_t before = sum[c * stride + i], after = sum[c * stride + i + 1u], points = after - before;
            n[c < ZTABLE_EXTRA ? c : ZTABLE_EXTRA] = points;
            if (after < before || (c > 0u && points > n[c < ZTABLE_EXTRA ? c - 1u : 1u]))
                return 0;
            together += n[ZTABLE_EXTRA];
            alone += n[ZTABLE_EXTRA] > n[2] ? n[ZTABLE_EXTRA] - n[2] : 0u;
        }
        if (all && (together < n[1] + n[2] || alone > n[1] - n[2]))
            return 0;
    }
    return 1;
}

void text_put(struct text *t, const void *data, size_t size)
{
    if (size > t->capacity - t->length && !t->failed) {
        const size_t capacity = (t->capacity + size) * 2u;
        char *more = sys_realloc(t->data, capacity);
        if (more == NULL) {
            t->failed = 1;
        } else {
            t->data = more;
            t->capacity = capacity;
        }
    }
    if (t->failed)
        return;
    memcpy(t->data + t->length, data, size);
    t->length += size;
}

void text_cat(struct text *t, const char *s)
{
    text_put(t, s, strlen(s));
}

void text_number(struct text *t, uint64_t v)
{
    char digits[20];
    size_t at = sizeof digits;
    do {
        digits[--at] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v != 0u);
    text_put(t, digits + at, sizeof digits - at);
}

void text_add(struct text *t, const char *format, ...)
{
    for (int attempt = 0; attempt < 2 && !t->failed; attempt++) {
        va_list args;
        va_start(args, format);
        const int n = vsnprintf(t->data == NULL ? NULL : t->data + t->length, t->capacity - t->length, format, args);
        va_end(args);
        if (n >= 0 && (size_t)n < t->capacity - t->length) {
            t->length += (size_t)n;
            return;
        }
        const size_t capacity = (t->capacity + (size_t)n + 1u) * 2u;
        char *const data = n < 0 ? NULL : sys_realloc(t->data, capacity);
        if (data == NULL) {
            t->failed = 1;
            return;
        }
        t->data = data;
        t->capacity = capacity;
    }
}

int text_to_number(const char *s, size_t n, uint64_t most, uint64_t *out)
{
    uint64_t v = 0u;
    for (size_t i = 0u; i < n; i++) {
        const uint64_t digit = (uint64_t)(unsigned char)s[i] - '0'; /* of anything else a large number */
        if (digit > 9u || digit > most || v > (most - digit) / 10u)
            return -1;
        v = v * 10u + digit;
    }
    *out = v;
    return n != 0u ? 0 : -1;
}

int text_to_whole(const char *s, size_t n, int64_t *out)
{
    const size_t minus = n != 0u && s[0] == '-';
    uint64_t v;
    if (text_to_number(s + minus, n - minus, (uint64_t)INT64_MAX + minus, &v) != 0)
        return -1;
    *out = v > (uint64_t)INT64_MAX ? INT64_MIN : minus != 0u ? -(int64_t)v : (int64_t)v;
    return 0;
}

void text_quoted(struct text *t, const char *s, size_t size, char escape)
{
    text_cat(t, "\"");
    for (size_t i = 0u; i < size; i++) {
        if (s[i] == '"' || (s[i] == '\\' && escape == '\\'))
            text_put(t, &escape, 1u);
        text_put(t, s + i, 1u);
    }
    text_cat(t, "\"");
}

/* time = quotient * step + rest, with a rest from 0 on. */
static int64_t divide(int64_t time, int64_t step, int64_t *rest)
{
    const int64_t r = time % step;
    *rest = r < 0 ? r + step : r;
    return time / step - (r < 0);
}

int text_utc(int64_t ts, char *out, size_t cap)
{
    /* Hinnant's civil_from_days(), also for times before 1970 */
    int64_t sod;
    const int64_t days = divide(ts, 86400, &sod);
    const int64_t z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097), yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    const unsigned doy = doe - (365u * yoe + yoe / 4u - yoe / 100u), mp = (5u * doy + 2u) / 153u;
    const unsigned d = doy - (153u * mp + 2u) / 5u + 1u, m = mp < 10u ? mp + 3u : mp - 9u;
    return snprintf(out, cap, "%04" PRId64 "-%02u-%02uT%02u:%02u:%02uZ", (int64_t)yoe + era * 400 + (m <= 2u), m, d, (unsigned)(sod / 3600),
                    (unsigned)(sod % 3600 / 60), (unsigned)(sod % 60));
}

const char *zonal_reason(enum zonal_status status, int *http)
{
    static const short codes[] = {[ZONAL_OK] = 200,        [ZONAL_NO_ZONE] = 404,  [ZONAL_NO_TIME] = 400, [ZONAL_BAD_EVERY] = 400, [ZONAL_CUTS_STEP] = 422,
                                  [ZONAL_TOO_MANY] = 422, [ZONAL_CORRUPT] = 500, [ZONAL_IO_ERROR] = 500, [ZONAL_NO_MEMORY] = 500};
    if (http != NULL)
        *http = codes[status];
    switch (status) {
    case ZONAL_OK: break;
    case ZONAL_NO_ZONE: return "there is no zone with this id";
    case ZONAL_NO_TIME: return "the points have no times";
    case ZONAL_BAD_EVERY: return "every must be a multiple of the data's time step";
    case ZONAL_CUTS_STEP: return "zones are counted by the data's time steps: begin with the first second of one, and end with the last";
    case ZONAL_TOO_MANY: return "more than 262144 numbers: ask for less time, a longer every, or one zone";
    case ZONAL_CORRUPT: return "the zones' table is damaged: gpstiles zones makes it again";
    case ZONAL_IO_ERROR: return "the zones' table can't be read";
    case ZONAL_NO_MEMORY: return "out of memory";
    }
    return "";
}

enum zonal_status ztable_zones(const struct ztable *t, struct text *out)
{
    *out = (struct text){.data = sys_malloc(t->zones_bytes), .capacity = t->zones_bytes};
    if (out->data == NULL) {
        out->capacity = 0u;
        return ZONAL_NO_MEMORY;
    }
    if (ztable_read(t->fd, out->data, t->zones_bytes, ZTABLE_HEADER) != 0)
        return failed_read();
    if (!came_right(t->fd, (const unsigned char *)out->data, t->zones_bytes, ZTABLE_HEADER, 0u, &t->crc[0]))
        return ZONAL_CORRUPT;
    out->length = t->zones_bytes;
    return ZONAL_OK;
}

static void put_list(struct text *out, const char *before, const uint64_t *sum, uint64_t bins)
{
    text_cat(out, before);
    for (uint64_t i = 0u; i < bins; i++) {
        if (i > 0u)
            text_put(out, ",", 1u);
        text_number(out, sum[i + 1u] - sum[i]);
    }
    text_cat(out, "]");
}

enum zonal_status zonal_answer(const struct ztable *const *tables, size_t n, const char *dataset, const char *set, const struct zonal_ask *ask,
                               struct text *out)
{
    const struct ztable *t = tables[0], *end = tables[n - 1u];
    const int64_t step = t->step != 0u ? t->step : 1; /* without times all points are in one step, the first after 1970 */
    uint32_t zone = 0u, zones = t->zones.zones;
    if (ask->zone != NULL) {
        const size_t size = strlen(ask->zone);
        while (zone < zones && (t->names[zone].id_size != size || memcmp(t->names[zone].id, ask->zone, size) != 0))
            zone++;
        if (zone == zones && remote_missing == 0u)
            return ZONAL_NO_ZONE;
        zone = zone < zones ? zone : 0u; /* the names aren't here yet: a table's rows have the numbers of all zones, so what is needed is the same */
        zones = 1u;
    }
    if (t->step == 0u && (ask->has_time || ask->every != 0u))
        return ZONAL_NO_TIME;
    if (ask->every % (uint64_t)step != 0u)
        return ZONAL_BAD_EVERY;

    /* The window's first and last step. Step k begins at late + k * step, so that every time has its step, however far away it is; the tables' epochs
     * are all as `late`. A step is in the window if it begins there. */
    int64_t late, rest;
    const int64_t first = divide(t->epoch, step, &late) + t->first; /* the first point's */
    int64_t lo = first, hi = divide(end->epoch, step, &rest) + end->last;
    if (ask->has_time) {
        lo = divide(ask->t0, step, &rest);
        lo += rest > late;
        const int cut = ask->seconds && rest != late && (ask->t0 <= ask->last || ask->every != 0u); /* the step before lo has points from t0 on, */
        hi = divide(ask->t1, step, &rest);
        hi -= rest < late;
        const int past = ask->seconds && (rest + 1 - late) % step != 0 && ask->t1 < ask->last; /* and hi has some after t1 */
        if ((cut && (ask->t0 > ask->first || ask->every != 0u)) || (past && ask->t1 >= ask->first))
            return ZONAL_CUTS_STEP;
        lo = cut && lo > first ? first : lo; /* of the first step all points count, */
        hi = past && hi >= first ? first - 1 : hi; /* or none */
    }
    const uint64_t length = ask->every / (uint64_t)step, steps = hi < lo ? 0u : (uint64_t)hi - (uint64_t)lo; /* after the first one */
    const uint64_t more = length != 0u ? steps / length : 0u, bins = more + 1u;
    if (more >= ZTABLE_MOST_NUMBERS / zones)
        return ZONAL_TOO_MANY;

    /* sum[c * stride + i]: points of column c before bin i */
    const size_t columns = ZTABLE_EXTRA + (size_t)zones, stride = (size_t)bins + 1u;
    uint32_t *column = sys_malloc(columns * sizeof *column);
    uint64_t *sum = sys_calloc(columns * stride, sizeof *sum);
    enum zonal_status status = column == NULL || sum == NULL ? ZONAL_NO_MEMORY : ZONAL_OK;
    for (uint32_t c = 0u; status == ZONAL_OK && c < columns; c++)
        column[c] = c < ZTABLE_EXTRA ? c : c + zone;
    for (size_t k = 0u; status == ZONAL_OK && k < n; k++) {
        const int64_t from = divide(tables[k]->epoch, step, &rest);
        if (hi < lo || lo > from + tables[k]->last || hi < from + tables[k]->first)
            continue; /* no step is in the window, or none of this table: it isn't read */
        struct reader p = {.t = tables[k], .block = UINT32_MAX, .row = sys_malloc(ztable_row_bytes(ztable_columns(tables[k])))};
        status = p.row == NULL ? ZONAL_NO_MEMORY : ZONAL_OK;
        for (uint64_t i = 0u; status == ZONAL_OK && i <= bins; i++) /* the last one: all up to `hi`; no table has a step near INT64_MAX */
            status = add_before(&p, i < bins ? (int64_t)((uint64_t)lo + i * length) : hi + (hi < INT64_MAX), from, column, columns, sum + i, stride);
        free(p.row);
        free(p.before);
        free(p.bytes);
    }
    if (status == ZONAL_OK && remote_missing == 0u && !make_sense(sum, stride, zones, zones == t->zones.zones))
        status = ZONAL_CORRUPT;
    if (status == ZONAL_OK) {
        char text[160];
        const uint64_t start = hi < lo ? (uint64_t)ask->t0 : (uint64_t)late + (uint64_t)lo * (uint64_t)step;
        if (ask->csv) {
            text_cat(out, "zone,name,start,points\n");
        } else {
            snprintf(text, sizeof text, "\",\"zv\":\"%016" PRIx64 "%016" PRIx64 "\",\"bins\":%" PRIu64, t->zones.fp1, t->zones.fp2, bins);
            text_cat(out, "{\"id\":");
            text_quoted(out, dataset, strlen(dataset), '\\');
            text_cat(out, ",\"zones\":\"");
            text_cat(out, set);
            text_cat(out, text);
            if (t->step != 0u) {
                const uint64_t all = hi < lo ? 0u : steps >= UINT64_MAX / (uint64_t)step ? UINT64_MAX : (steps + 1u) * (uint64_t)step;
                snprintf(text, sizeof text, ",\"start\":%" PRId64 ",\"every\":%" PRIu64, (int64_t)start, ask->every != 0u ? ask->every : all);
                text_cat(out, text);
            }
            put_list(out, ",\"points\":[", sum, bins);
            put_list(out, ",\"in_any_zone\":[", sum + stride, bins);
            put_list(out, ",\"in_several_zones\":[", sum + 2u * stride, bins);
            text_cat(out, ",\"counts\":[");
        }
        for (uint32_t z = 0u; z < zones; z++) {
            const struct zone_label *name = &t->names[zone + z];
            const uint64_t *s = sum + (ZTABLE_EXTRA + z) * stride;
            if (!ask->csv) {
                text_cat(out, z > 0u ? ",{\"id\":" : "{\"id\":");
                text_quoted(out, name->id, name->id_size, '\\');
                text_cat(out, ",\"name\":");
                text_quoted(out, name->name, name->name_size, '\\');
                put_list(out, ",\"points\":[", s, bins);
                text_cat(out, "}");
            }
            for (uint64_t i = 0u; ask->csv && i < bins; i++) {
                text_quoted(out, name->id, name->id_size, '"');
                text_cat(out, ",");
                text_quoted(out, name->name, name->name_size, '"');
                text_cat(out, ",");
                if (t->step != 0u) {
                    text_utc((int64_t)(start + i * ask->every), text, sizeof text);
                    text_cat(out, text);
                }
                text_cat(out, ",");
                text_number(out, s[i + 1u] - s[i]);
                text_cat(out, "\n");
            }
        }
        if (!ask->csv)
            text_cat(out, "]}\n");
        if (out->failed)
            status = ZONAL_NO_MEMORY;
    }
    free(column);
    free(sum);
    return status;
}
