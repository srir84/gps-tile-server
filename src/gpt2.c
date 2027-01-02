/* gpt2.c: v2 out-of-RAM compressed tile file (.gpt2) builder and pure-pread() reader declared in
 * gpt2.h (DESIGN §9.3, step 20). Zero mmap; all on-disk tables are explicit little-endian and
 * protected by zlib CRC-32. */
#define _POSIX_C_SOURCE 200809L /* pread, fileno, fseeko with -std=c11 */

#include "gpt2.h"

#include <errno.h>
#ifdef __linux__
#include <fcntl.h>
#endif
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>

#include "ahead.h"
#include "cache.h"
#include "geo.h"
#include "import.h"
#include "lanes.h"
#include "remote.h"
#include "seconds.h"
#include "sys.h"
#include "threadctx.h"
#include "tracks.h"
#include "values.h"

#define GPT2_CRC_CHUNK (16u * 1024u * 1024u)
#ifndef GPT2_STAGE_SIZE
#define GPT2_STAGE_SIZE (256u * 1024u)
#endif
#define GPT2_WRITE_STAGE (GPT2_STAGE_SIZE > FOR64_MAX_SUPER_BYTES ? GPT2_STAGE_SIZE : FOR64_MAX_SUPER_BYTES) /* it takes a block, too */
#define GPT2_PREAD_MAX (1024u * 1024u * 1024u) /* 1 GiB cap: macOS EINVAL above INT_MAX */

/* ---- Explicit Little-Endian & Chunked CRC-32 ---- */

static uint32_t load_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t load_le64(const unsigned char *p)
{
    return (uint64_t)load_le32(p) | ((uint64_t)load_le32(p + 4) << 32);
}

static void store_le32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

static void store_le64(unsigned char *p, uint64_t v)
{
    store_le32(p, (uint32_t)v);
    store_le32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t crc32_chunked(uint32_t crc, const unsigned char *buf, size_t len)
{
    while (len > 0) {
        size_t chunk = len > GPT2_CRC_CHUNK ? GPT2_CRC_CHUNK : len;
        crc = (uint32_t)crc32(crc, buf, (uInt)chunk);
        buf += chunk;
        len -= chunk;
    }
    return crc;
}

/* ---- Canonical LEB128 for Morton-Order Pyramid Blobs ---- */

size_t gpt2_encode_leb128(uint64_t v, unsigned char out[10])
{
    size_t n = 0;
    while (v >= 0x80u) {
        out[n++] = (unsigned char)((v & 0x7Fu) | 0x80u);
        v >>= 7;
    }
    out[n++] = (unsigned char)v;
    return n;
}

static inline int decode_leb128(const unsigned char **pp, const unsigned char *end, uint64_t *out)
{
    const unsigned char *p = *pp;
    if (p >= end)
        return -1;
    unsigned char b0 = *p++;
    if ((b0 & 0x80u) == 0u) {
        *pp = p;
        *out = b0;
        return 0;
    }
    uint64_t v = (uint64_t)(b0 & 0x7Fu);
    unsigned shift = 7u;
    size_t bytes = 1u;
    for (;;) {
        if (p >= end || bytes >= 10u)
            return -1;
        unsigned char b = *p++;
        bytes++;
        if (bytes == 10u && b > 1u)
            return -1;
        if (b == 0u)
            return -1; /* reject non-minimal overlong encoding */
        v |= (uint64_t)(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0u) {
            *pp = p;
            *out = v;
            return 0;
        }
        shift += 7u;
    }
}

int gpt2_decode_leb128(const unsigned char **pp, const unsigned char *end, uint64_t *out)
{
    return decode_leb128(pp, end, out);
}

/* ---- Exact Positioned pread() Helper ---- */

static SMALL int pread_exact_fd(int fd, unsigned char *dst, size_t len, uint64_t off, uint64_t file_size,
                          int *eof_out, int *err_out)
{
    if (eof_out != NULL)
        *eof_out = 0;
    if (err_out != NULL)
        *err_out = 0;
    if (off > file_size || len > file_size - off || off > (uint64_t)INT64_MAX ||
        len > (uint64_t)INT64_MAX - off) {
        if (eof_out != NULL)
            *eof_out = 1;
        return -1;
    }
    size_t done = 0;
    while (done < len) {
        size_t rem = len - done;
        size_t chunk = rem > GPT2_PREAD_MAX ? GPT2_PREAD_MAX : rem;
        ssize_t got = ahead_pread(fd, dst + done, chunk, (off_t)(off + done));
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0) {
            if (err_out != NULL)
                *err_out = errno;
            return -1;
        }
        if (got == 0) {
            if (eof_out != NULL)
                *eof_out = 1;
            return -1;
        }
        done += (size_t)got;
    }
    return 0;
}

/* ---- Header Layout (512 bytes, DESIGN §9.3) ---- */

struct gpt2_hdr_meta {
    uint32_t version;
    uint32_t flags;
    uint64_t pyr_thresh;
    uint64_t block_count;
    uint64_t pidx_count;
    uint64_t sb_off;
    uint64_t pyr_off;
    uint64_t dir_off;
    uint64_t pidx_off;
    uint64_t file_size;
    uint32_t dir_crc32;
    uint32_t pidx_crc32;
    uint64_t wm_off;
    uint64_t wm_bytes;
    uint64_t t_epoch_bits;
    uint32_t t_step;
    uint32_t wm_crc32;
    uint32_t wm_bits;
    int64_t grid_anchor;
    int64_t slot_index;
    int64_t t_data_min;
    struct gpt2_section {
        char name[4]; /* "" from the first unused one on */
        uint32_t crc32;
        uint64_t off, size;
    } sections[GPT2_SECTIONS];
    uint64_t before_wm; /* where the part before the time index ends: the pyramid's index, or the last section */
};

SELDOM int gpt2_slot_epoch(int64_t anchor, uint32_t step, int64_t slot, int64_t *t_epoch_out)
{
    if (step == 0u || anchor < IMPORT_TIME_MIN || anchor > IMPORT_TIME_MAX)
        return -1;
    uint64_t slot_span = (uint64_t)step * UINT64_C(65536);
    int64_t ep = 0;
    if (slot >= 0) {
        uint64_t us = (uint64_t)slot;
        if (us > (uint64_t)INT64_MAX / slot_span)
            return -1;
        uint64_t delta = us * slot_span;
        uint64_t room = (uint64_t)(IMPORT_TIME_MAX - anchor);
        if (delta > room)
            return -1;
        ep = (int64_t)((uint64_t)anchor + delta);
    } else {
        uint64_t us = (uint64_t)(-(slot + 1)) + 1u;
        if (us > (uint64_t)INT64_MAX / slot_span)
            return -1;
        uint64_t delta = us * slot_span;
        uint64_t room = (uint64_t)(anchor - IMPORT_TIME_MIN);
        if (delta > room)
            return -1;
        ep = (int64_t)((uint64_t)anchor - delta);
    }
    if (ep < IMPORT_TIME_MIN || ep > IMPORT_TIME_MAX)
        return -1;
    if (t_epoch_out != NULL)
        *t_epoch_out = ep;
    return 0;
}

SELDOM int gpt2_compute_epoch_slot(int64_t anchor, uint32_t step, int64_t ts, int64_t *slot_out, int64_t *t_epoch_out)
{
    if (step == 0u || anchor < IMPORT_TIME_MIN || anchor > IMPORT_TIME_MAX ||
        ts < IMPORT_TIME_MIN || ts > IMPORT_TIME_MAX)
        return -1;
    uint64_t slot_span = (uint64_t)step * UINT64_C(65536);
    int64_t diff = ts - anchor; /* safe: span of [IMPORT_TIME_MIN, IMPORT_TIME_MAX] < 2^39 */
    int64_t slot = 0;
    if (diff >= 0) {
        slot = (int64_t)((uint64_t)diff / slot_span);
    } else {
        uint64_t mag = (uint64_t)(-(diff + 1)) + 1u;
        slot = -(int64_t)((mag - 1u) / slot_span + 1u);
    }
    int64_t ep = 0;
    if (gpt2_slot_epoch(anchor, step, slot, &ep) != 0)
        return -1;
    if (ep > ts || ((uint64_t)ts - (uint64_t)ep) / step > 65535u)
        return -1;
    if (slot_out != NULL)
        *slot_out = slot;
    if (t_epoch_out != NULL)
        *t_epoch_out = ep;
    return 0;
}

SELDOM int gpt2_slot_wm_params(int64_t anchor, uint32_t step, int64_t slot, int64_t t_min, int64_t t_max, struct wm_params *out)
{
    int64_t ep = 0;
    if (gpt2_slot_epoch(anchor, step, slot, &ep) != 0 || t_min < ep || t_max < t_min || t_max > IMPORT_TIME_MAX)
        return -1;
    uint64_t lo = ((uint64_t)t_min - (uint64_t)ep) / step, hi = ((uint64_t)t_max - (uint64_t)ep) / step;
    if (hi > 65535u)
        return -1;
    uint32_t bits = 1u;
    uint64_t base = lo;
    while (((hi - base) >> bits) != 0u) {
        bits++;
        base = lo & ~((UINT64_C(1) << (bits - 1u)) - 1u);
    }
    ep = (int64_t)((uint64_t)ep + base * step);
    *out = (struct wm_params){
        .t_min = ep,
        .t_max = t_max,
        .t_epoch = ep,
        .t_step = step,
        .wm_bits = bits,
        .max_bucket = (uint32_t)(hi - base),
    };
    return 0;
}

static SELDOM void encode_gpt2_header(const struct build_header *h, const struct gpt2_hdr_meta *m,
                               unsigned char out[GPT2_HEADER_SIZE])
{
    memset(out, 0, GPT2_HEADER_SIZE);
    memcpy(out, GPT2_MAGIC, 8);
    store_le32(out + 8, m->version);
    store_le32(out + 12, GPT2_HEADER_SIZE);
    /* bytes 16..19 = header_crc32, filled last with CRC over all 512 bytes (16..19 zeroed) */
    store_le32(out + 20, m->flags);
    store_le64(out + 24, h->count);
    store_le32(out + 32, h->min_x);
    store_le32(out + 36, h->min_y);
    store_le32(out + 40, h->max_x);
    store_le32(out + 44, h->max_y);
    store_le32(out + 48, h->view_min_x);
    store_le32(out + 52, h->view_min_y);
    store_le32(out + 56, h->view_max_x);
    store_le32(out + 60, h->view_max_y);
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++)
        store_le64(out + 64 + 8u * z, h->max_pixel_count[z]);
    store_le32(out + 264, FOR64_SUPER);
    store_le32(out + 268, FOR64_BLOCK);
    store_le64(out + 272, m->pyr_thresh);
    store_le64(out + 280, m->block_count);
    store_le64(out + 288, m->pidx_count);
    store_le64(out + 296, m->sb_off);
    store_le64(out + 304, m->pyr_off);
    store_le64(out + 312, m->dir_off);
    store_le64(out + 320, m->pidx_off);
    store_le64(out + 328, m->file_size);
    store_le32(out + 336, m->dir_crc32);
    store_le32(out + 340, m->pidx_crc32);
    store_le64(out + 344, m->wm_off);
    store_le64(out + 352, m->wm_bytes);
    store_le64(out + 360, m->t_epoch_bits);
    store_le32(out + 368, m->t_step);
    store_le32(out + 372, m->wm_crc32);
    store_le32(out + 376, m->wm_bits);
    if ((m->flags & GPT2_FLAG_EPOCH_SLOT) != 0u) {
        store_le64(out + 380, (uint64_t)m->grid_anchor);
        store_le64(out + 388, (uint64_t)m->slot_index);
        store_le64(out + 396, (uint64_t)m->t_data_min);
    }
    for (size_t i = 0u; i < GPT2_SECTIONS && m->sections[i].name[0] != '\0'; i++) {
        memcpy(out + 408u + 24u * i, m->sections[i].name, 4u);
        store_le32(out + 412u + 24u * i, m->sections[i].crc32);
        store_le64(out + 416u + 24u * i, m->sections[i].off);
        store_le64(out + 424u + 24u * i, m->sections[i].size);
    }
    if (m->version != 0u) {
        uint32_t hcrc = crc32_chunked(0, out, GPT2_HEADER_SIZE);
        store_le32(out + 16, hcrc);
    }
}

/* Reads the header's list of sections. Each begins where the one before it ends (the first: at *end), at the next multiple of 64.
 * *end becomes the last one's end. */
static SELDOM enum tilefile_status decode_sections(const unsigned char in[GPT2_HEADER_SIZE], uint64_t file_size, struct gpt2_hdr_meta *m,
                                            uint64_t *end)
{
    static const unsigned char UNUSED[24];
    size_t n = 0u;
    for (size_t i = 0u; i < GPT2_SECTIONS; i++) {
        const unsigned char *rec = in + 408u + 24u * i;
        if (memcmp(rec, UNUSED, sizeof UNUSED) == 0)
            continue;
        struct gpt2_section *s = &m->sections[i];
        memcpy(s->name, rec, 4u);
        s->crc32 = load_le32(rec + 4);
        s->off = load_le64(rec + 8);
        s->size = load_le64(rec + 16);
        for (size_t k = 0u; k < 4u; k++) {
            if (s->name[k] < 'A' || s->name[k] > 'Z')
                return TILEFILE_BAD_HEADER;
        }
        for (size_t k = 0u; k < i; k++) {
            if (memcmp(m->sections[k].name, s->name, 4u) == 0)
                return TILEFILE_BAD_HEADER;
        }
        if (n++ != i) /* an unused one lies before it */
            return TILEFILE_BAD_HEADER;
        if (s->off != ((*end + 63u) & ~UINT64_C(63)) || s->off >= file_size || s->size == 0u || s->size > file_size - s->off)
            return TILEFILE_CORRUPT;
        *end = s->off + s->size;
    }
    return n > 0u ? TILEFILE_OK : TILEFILE_BAD_HEADER;
}

static const struct gpt2_section *find_section(const struct gpt2_hdr_meta *m, const char name[5])
{
    for (size_t i = 0u; i < GPT2_SECTIONS; i++) {
        if (memcmp(m->sections[i].name, name, 4u) == 0)
            return &m->sections[i];
    }
    return NULL;
}

static APART enum tilefile_status decode_gpt2_header(const unsigned char in[GPT2_HEADER_SIZE], uint64_t actual_size,
                                               struct build_header *h, struct gpt2_hdr_meta *m)
{
    if (memcmp(in, GPT2_MAGIC, 8) != 0)
        return TILEFILE_NOT_GPT;
    uint32_t version = load_le32(in + 8);
    if (version == 0u)
        return TILEFILE_UNFINISHED; /* report unfinished before checking CRC */
    if (version != GPT2_VERSION)
        return TILEFILE_BAD_VERSION;

    unsigned char copy[GPT2_HEADER_SIZE];
    memcpy(copy, in, GPT2_HEADER_SIZE);
    memset(copy + 16, 0, 4);
    uint32_t want_crc = crc32_chunked(0, copy, GPT2_HEADER_SIZE);
    if (want_crc != load_le32(in + 16))
        return TILEFILE_CORRUPT;
    /* From here on, what doesn't fit was written like that: BAD_HEADER, no damage. */
    if (load_le32(in + 12) != GPT2_HEADER_SIZE)
        return TILEFILE_BAD_HEADER;

    uint32_t flags = load_le32(in + 20);
    if ((flags & ~(GPT2_FLAG_WM_TIME | GPT2_FLAG_EPOCH_SLOT | GPT2_FLAG_LOCAL_WM_BASE | GPT2_FLAG_SECTIONS | GPT2_FLAG_SECONDS)) != 0u)
        return TILEFILE_BAD_HEADER;
    if (((flags & (GPT2_FLAG_EPOCH_SLOT | GPT2_FLAG_SECONDS)) != 0u && (flags & GPT2_FLAG_WM_TIME) == 0u) ||
        ((flags & GPT2_FLAG_LOCAL_WM_BASE) != 0u && (flags & GPT2_FLAG_EPOCH_SLOT) == 0u))
        return TILEFILE_BAD_HEADER;
    const int has_sections = (flags & GPT2_FLAG_SECTIONS) != 0u;
    size_t res_start = (flags & GPT2_FLAG_EPOCH_SLOT) != 0u ? 404u : 380u;
    for (size_t i = res_start; i < GPT2_HEADER_SIZE; i++) {
        if (in[i] != 0u && !(has_sections && i >= 408u && i < 504u))
            return TILEFILE_BAD_HEADER;
    }
    if (load_le32(in + 264) != FOR64_SUPER || load_le32(in + 268) != FOR64_BLOCK)
        return TILEFILE_BAD_HEADER;

    memset(h, 0, sizeof *h);
    h->count = load_le64(in + 24);
    h->min_x = load_le32(in + 32);
    h->min_y = load_le32(in + 36);
    h->max_x = load_le32(in + 40);
    h->max_y = load_le32(in + 44);
    h->view_min_x = load_le32(in + 48);
    h->view_min_y = load_le32(in + 52);
    h->view_max_x = load_le32(in + 56);
    h->view_max_y = load_le32(in + 60);
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++)
        h->max_pixel_count[z] = load_le64(in + 64 + 8u * z);
    if (!tilefile_stats_possible(h))
        return TILEFILE_BAD_STATS;

    memset(m, 0, sizeof *m);
    m->version = version;
    m->flags = flags;
    m->pyr_thresh = load_le64(in + 272);
    m->block_count = load_le64(in + 280);
    m->pidx_count = load_le64(in + 288);
    m->sb_off = load_le64(in + 296);
    m->pyr_off = load_le64(in + 304);
    m->dir_off = load_le64(in + 312);
    m->pidx_off = load_le64(in + 320);
    m->file_size = load_le64(in + 328);
    m->dir_crc32 = load_le32(in + 336);
    m->pidx_crc32 = load_le32(in + 340);
    m->wm_off = load_le64(in + 344);
    m->wm_bytes = load_le64(in + 352);
    m->t_epoch_bits = load_le64(in + 360);
    m->t_step = load_le32(in + 368);
    m->wm_crc32 = load_le32(in + 372);
    m->wm_bits = load_le32(in + 376);
    if ((flags & GPT2_FLAG_EPOCH_SLOT) != 0u) {
        m->grid_anchor = (int64_t)load_le64(in + 380);
        m->slot_index = (int64_t)load_le64(in + 388);
        m->t_data_min = (int64_t)load_le64(in + 396);
    }

    if (m->pyr_thresh < GPT2_MIN_PYR_THRESH || m->pyr_thresh > GPT2_MAX_PYR_THRESH)
        return TILEFILE_BAD_HEADER;

    uint64_t expected_blocks = h->count / FOR64_SUPER + (h->count % FOR64_SUPER != 0u ? 1u : 0u);
    if (m->block_count != expected_blocks)
        return TILEFILE_CORRUPT;
    if ((h->count < m->pyr_thresh) != (m->pidx_count == 0u))
        return TILEFILE_CORRUPT;

    if (m->file_size != actual_size || m->file_size > (uint64_t)INT64_MAX)
        return TILEFILE_SIZE_MISMATCH;
    if (m->sb_off != GPT2_HEADER_SIZE || m->pyr_off < m->sb_off || m->dir_off < m->pyr_off ||
        m->dir_off > m->file_size)
        return TILEFILE_CORRUPT;
    if (m->pidx_count == 0u && m->dir_off != m->pyr_off)
        return TILEFILE_CORRUPT;

    /* Bound superblock section size against exact canonical FOR-64 min/max before allocating. */
    uint64_t sb_bytes = m->pyr_off - m->sb_off;
    uint64_t full_sbs = h->count / FOR64_SUPER;
    size_t tail_n = (size_t)(h->count % FOR64_SUPER);
    uint64_t full_min = (uint64_t)for64_min_bytes(FOR64_SUPER);
    uint64_t full_max = (uint64_t)for64_max_bytes(FOR64_SUPER);
    uint64_t tail_min = tail_n > 0u ? (uint64_t)for64_min_bytes(tail_n) : 0u;
    uint64_t tail_max = tail_n > 0u ? (uint64_t)for64_max_bytes(tail_n) : 0u;
    if (full_sbs > (UINT64_MAX - tail_min) / full_min)
        return TILEFILE_CORRUPT;
    uint64_t min_sb_total = full_sbs * full_min + tail_min;
    if (sb_bytes < min_sb_total)
        return TILEFILE_CORRUPT;
    if (full_sbs <= (UINT64_MAX - tail_max) / full_max && sb_bytes > full_sbs * full_max + tail_max)
        return TILEFILE_CORRUPT;

    /* Bound pidx_count by both exact mathematical upper bound (25 zooms * floor(N / T)) and
     * pyramid blob section length (each blob is >= 1 byte) before allocating. */
    uint64_t max_per_zoom = h->count / m->pyr_thresh;
    uint64_t max_pidx = max_per_zoom <= UINT64_MAX / (GEO_MAX_ZOOM + 1u)
                            ? max_per_zoom * (GEO_MAX_ZOOM + 1u)
                            : UINT64_MAX;
    if (m->pidx_count > max_pidx || m->pidx_count > m->dir_off - m->pyr_off)
        return TILEFILE_CORRUPT;

    /* Exact overflow-safe directory and pyramid index extents. */
    if (m->block_count > (UINT64_MAX - 8u) / 20u)
        return TILEFILE_CORRUPT;
    uint64_t dir_bytes = m->block_count * 20u + 8u;
    if (dir_bytes > m->file_size - m->dir_off || m->pidx_off != m->dir_off + dir_bytes)
        return TILEFILE_CORRUPT;

    if (m->pidx_count > UINT64_MAX / GPT2_PENTRY_WIRE_SIZE)
        return TILEFILE_CORRUPT;
    uint64_t pidx_bytes = m->pidx_count * GPT2_PENTRY_WIRE_SIZE;
    if (pidx_bytes > m->file_size - m->pidx_off)
        return TILEFILE_CORRUPT;
    uint64_t end = m->pidx_off + pidx_bytes; /* of what lies before the time index */
    if (has_sections) {
        enum tilefile_status st = decode_sections(in, m->file_size, m, &end);
        if (st != TILEFILE_OK)
            return st;
    }

    const struct gpt2_section *seconds = find_section(m, GPT2_SECONDS);
    if (find_section(m, GPT2_TRACKS) != NULL && (find_section(m, GPT2_VALUES) == NULL || (flags & GPT2_FLAG_SECONDS) == 0u))
        return TILEFILE_BAD_HEADER;
    if ((flags & GPT2_FLAG_WM_TIME) == 0u) {
        if (m->wm_off != 0u || m->wm_bytes != 0u || m->t_epoch_bits != 0u || m->t_step != 0u ||
            m->wm_crc32 != 0u || m->wm_bits != 0u || find_section(m, GPT2_TIME_ORDER) != NULL || seconds != NULL ||
            find_section(m, GPT2_VALUES) != NULL)
            return TILEFILE_BAD_HEADER;
        if (end != m->file_size)
            return TILEFILE_SIZE_MISMATCH;
    } else {
        if (m->wm_bits == 0u || m->wm_bits > WM_MAX_BITS || m->t_step == 0u)
            return TILEFILE_BAD_HEADER;
        if ((flags & GPT2_FLAG_SECONDS) == 0u
                ? seconds != NULL
                : m->t_step > WM_SECONDS_MOST_STEP || (seconds != NULL ? seconds->size : 0u) != wm_seconds_bytes(h->count, m->t_step))
            return TILEFILE_BAD_HEADER;
        if (h->count == 0u)
            return TILEFILE_CORRUPT;
        if (end > UINT64_MAX - 63u)
            return TILEFILE_CORRUPT;
        uint64_t want_wm_off = (end + 63u) & ~UINT64_C(63);
        m->before_wm = end;
        uint64_t want_wm = wm_section_bytes(h->count, m->wm_bits);
        if (want_wm == 0u || m->wm_off != want_wm_off || m->wm_bytes != want_wm ||
            m->wm_off > m->file_size || m->wm_bytes != m->file_size - m->wm_off)
            return TILEFILE_CORRUPT;
        if ((flags & GPT2_FLAG_EPOCH_SLOT) != 0u) {
            int64_t slot_ep = 0, ep = (int64_t)m->t_epoch_bits;
            int local = (flags & GPT2_FLAG_LOCAL_WM_BASE) != 0u;
            if (gpt2_slot_epoch(m->grid_anchor, m->t_step, m->slot_index, &slot_ep) != 0 || ep < slot_ep ||
                (ep != slot_ep) != local || ((uint64_t)ep - (uint64_t)slot_ep) % m->t_step != 0u)
                return TILEFILE_BAD_HEADER;
            if (m->t_data_min < ep || m->t_data_min > IMPORT_TIME_MAX ||
                ((uint64_t)m->t_data_min - (uint64_t)slot_ep) / m->t_step > 65535u)
                return TILEFILE_BAD_HEADER;
        }
    }

    return TILEFILE_OK;
}

/* ============================================================================
 * Streaming Out-of-Core Writer (Phase 1 superblocks, Phase 2 bottom-up Morton
 * pyramid with zero 512 KiB grid, Phase 3 directory + pidx + header backpatch)
 * ============================================================================ */

struct dense_rec {
    uint64_t prefix;
    uint64_t first;
    uint64_t count;
    uint64_t file_off;
    uint32_t comp_len;
    uint32_t crc32;
};

struct dense_list {
    struct dense_rec *items;
    size_t len;
    size_t cap;
};

/* Blocks written one after the other, and what their directory will say. */
struct block_list {
    uint64_t *first_keys; /* [blocks] */
    uint64_t *offs;       /* [blocks + 1] */
    uint32_t *crcs;       /* [blocks] */
    uint64_t blocks;      /* so many there will be */
    uint64_t written;
};

/* A temporary file with a number of 16 bits for each point, by place. */
struct spool {
    FILE *file;
    unsigned char *buf; /* [GPT2_WRITE_STAGE] */
    size_t used;
    unsigned bytes; /* that a number takes */
    uint64_t sum;   /* of all numbers */
};

struct gpt2_writer {
    FILE *out;
    uint64_t total_points;
    uint64_t pyr_thresh;
    uint64_t pushed;
    uint64_t prev_code;
    uint64_t out_pos;
    struct block_list by_place;
    int by_time;             /* the points are to be written in the order of their times, too, */
    int seconds;             /* and their seconds */
    uint64_t *bucket_points; /* [max_bucket + 1] so far, if one of these needs it */

    uint64_t *sb_keys;    /* [FOR64_SUPER] */
    unsigned char *sb_buf; /* [FOR64_MAX_SUPER_BYTES] */
    size_t sb_len;

    /* Per-zoom active tile tracker during Phase 1 merge. */
    uint64_t tile_first[GEO_MAX_ZOOM + 1]; /* the first point of the tile that the last one is in */
    struct dense_list dense[GEO_MAX_ZOOM + 1];

    /* Optional Step 21 Wavelet Matrix time index spool & params. */
    int has_wm;
    struct wm_params wm_params;
    struct wm_tmp_factory wm_tmp;
    uint64_t wm_mem_budget;
    struct spool buckets, in_bucket; /* the points' buckets, and their seconds within them */
    const struct columns *columns;   /* or NULL: the points have no values */
    struct spool values;
    struct tracks *tracks; /* or NULL */
    int has_epoch_slot;
    int64_t grid_anchor;
    int64_t slot_index;
    int64_t t_data_min;
    uint64_t prev_when, prev_values; /* of the point before */
    int64_t first_ts, last_ts;       /* the earliest and the latest time so far */
};

void gpt2_writer_set_epoch_slot(struct gpt2_writer *w, int64_t grid_anchor, int64_t slot_index, int64_t t_data_min)
{
    if (w == NULL || !w->has_wm)
        return;
    w->has_epoch_slot = 1;
    w->grid_anchor = grid_anchor;
    w->slot_index = slot_index;
    w->t_data_min = t_data_min;
}

static SELDOM enum build_status count_buckets(struct gpt2_writer *w)
{
    if (w->bucket_points == NULL)
        w->bucket_points = sys_calloc((size_t)w->wm_params.max_bucket + 1u, sizeof *w->bucket_points);
    return w->bucket_points != NULL ? BUILD_OK : BUILD_NO_MEMORY;
}

enum build_status gpt2_writer_set_time_order(struct gpt2_writer *w)
{
    w->by_time = w->has_wm;
    return w->has_wm ? count_buckets(w) : BUILD_OK;
}

static SELDOM enum build_status spool_open(struct spool *s, unsigned bytes, const struct wm_tmp_factory *tmp)
{
    s->bytes = bytes;
    s->buf = sys_malloc(GPT2_WRITE_STAGE);
    if (s->buf == NULL)
        return BUILD_NO_MEMORY;
    errno = 0;
    s->file = tmp->open(tmp->ctx);
    return s->file != NULL ? BUILD_OK : BUILD_TEMP_ERROR;
}

static void spool_close(struct spool *s)
{
    const int why = errno; /* of a failure before this */
    free(s->buf);
    s->buf = NULL;
    if (s->file != NULL)
        sys_fclose(s->file);
    s->file = NULL;
    errno = why;
}

enum build_status gpt2_writer_set_seconds(struct gpt2_writer *w)
{
    if (!w->has_wm)
        return BUILD_OK;
    if (w->wm_params.t_step > WM_SECONDS_MOST_STEP)
        return BUILD_STEP_TOO_LONG;
    w->seconds = 1;
    if (w->wm_params.t_step == 1u)
        return BUILD_OK;
    const enum build_status st = count_buckets(w);
    return st != BUILD_OK ? st : spool_open(&w->in_bucket, 2u, &w->wm_tmp);
}

enum build_status gpt2_writer_set_values(struct gpt2_writer *w, const struct columns *cs)
{
    if (!w->has_wm)
        return BUILD_OK;
    if (!columns_sums_fit(cs, w->total_points))
        return BUILD_SUMS_TOO_LARGE;
    w->columns = cs;
    return spool_open(&w->values, (cs->c[0].shift + cs->c[0].bits + 7u) / 8u, &w->wm_tmp);
}

SELDOM enum build_status gpt2_writer_set_tracks(struct gpt2_writer *w, uint32_t who, uint64_t bytes)
{
    const struct wm_params *const p = &w->wm_params;
    const int64_t first = w->has_epoch_slot ? w->t_data_min : p->t_epoch;
    if (!w->has_wm)
        return BUILD_OK;
    if ((uint64_t)p->t_max - (uint64_t)first > TRACKS_LONGEST)
        return BUILD_SPAN_TOO_LONG;
    errno = 0;
    FILE *const runs = w->wm_tmp.open(w->wm_tmp.ctx);
    return runs != NULL ? tracks_begin(&w->tracks, w->columns, who, w->total_points, first, p->t_max, bytes, runs) : BUILD_TEMP_ERROR;
}

static int dense_push(struct dense_list *list, uint64_t prefix, uint64_t first, uint64_t count)
{
    if (list->len == list->cap) {
        size_t ncap = list->cap == 0 ? 64u : (list->cap <= SIZE_MAX / 2u ? list->cap * 2u : 0);
        if (ncap == 0 || ncap > SIZE_MAX / sizeof *list->items)
            return -1;
        struct dense_rec *next = sys_realloc(list->items, ncap * sizeof *next);
        if (next == NULL)
            return -1;
        list->items = next;
        list->cap = ncap;
    }
    list->items[list->len++] = (struct dense_rec){
        .prefix = prefix, .first = first, .count = count, .file_off = 0, .comp_len = 0, .crc32 = 0};
    return 0;
}

uint64_t gpt2_writer_meta_bytes(uint64_t total_points, uint64_t pyr_thresh)
{
    if (pyr_thresh == 0)
        pyr_thresh = GPT2_DEFAULT_PYR_THRESH;
    uint64_t b = total_points / FOR64_SUPER + (total_points % FOR64_SUPER != 0u ? 1u : 0u);
    uint64_t dir = b * 20u + 8u;
    uint64_t max_dense = (total_points / pyr_thresh) * (GEO_MAX_ZOOM + 1u);
    return dir + max_dense * sizeof(struct dense_rec) + 128u * 1024u;
}

SELDOM uint64_t gpt2_writer_meta_bytes_timed(uint64_t total_points, uint64_t pyr_thresh, uint32_t wm_bits)
{
    return gpt2_writer_meta_bytes(total_points, pyr_thresh) + wm_meta_bytes(total_points, wm_bits) + GPT2_STAGE_SIZE;
}

SELDOM enum build_status gpt2_writer_start_timed(FILE *out, uint64_t total_points, uint64_t pyr_thresh,
                                          const struct wm_params *wm_p, const struct wm_tmp_factory *tmp,
                                          uint64_t mem_budget, struct gpt2_writer **w_out)
{
    enum build_status st = gpt2_writer_start(out, total_points, pyr_thresh, w_out);
    if (st != BUILD_OK || wm_p == NULL || total_points == 0u)
        return st;
    struct gpt2_writer *w = *w_out;
    if (tmp == NULL || tmp->open == NULL) {
        gpt2_writer_free(w);
        *w_out = NULL;
        errno = EIO;
        return BUILD_TEMP_ERROR;
    }
    st = spool_open(&w->buckets, 2u, tmp);
    if (st != BUILD_OK) {
        const int why = errno;
        gpt2_writer_free(w);
        *w_out = NULL;
        errno = why;
        return st;
    }
    w->has_wm = 1;
    w->wm_params = *wm_p;
    w->wm_tmp = *tmp;
    w->wm_mem_budget = mem_budget;
    return BUILD_OK;
}

static uint64_t blocks_for(uint64_t points)
{
    return points / FOR64_SUPER + (points % FOR64_SUPER != 0u ? 1u : 0u);
}

/* Room for a list of so many blocks, the first one at `off`. Returns 0 or -1. */
static int block_list_make(struct block_list *l, uint64_t blocks, uint64_t off)
{
    if (blocks > (UINT64_MAX - 8u) / 20u || blocks >= SIZE_MAX / sizeof(uint64_t))
        return -1;
    l->blocks = blocks;
    l->first_keys = sys_malloc(((size_t)blocks + 1u) * sizeof *l->first_keys);
    l->offs = sys_malloc(((size_t)blocks + 1u) * sizeof *l->offs);
    l->crcs = sys_malloc(((size_t)blocks + 1u) * sizeof *l->crcs);
    if (l->first_keys == NULL || l->offs == NULL || l->crcs == NULL)
        return -1;
    l->offs[0] = off;
    return 0;
}

static void block_list_free(struct block_list *l)
{
    free(l->first_keys);
    free(l->offs);
    free(l->crcs);
}

/* Writes n sorted keys (1..FOR64_SUPER) as the list's next block. `buf`: room for FOR64_MAX_SUPER_BYTES. */
static SMALL enum build_status write_block(struct gpt2_writer *w, struct block_list *l, const uint64_t *keys, size_t n, unsigned char *buf)
{
    size_t clen = 0;
    if (l->written >= l->blocks || for64_encode_super(keys, n, buf, FOR64_MAX_SUPER_BYTES, &clen) != 0 ||
        sys_fwrite(buf, 1, clen, w->out) != clen)
        return BUILD_WRITE_ERROR;
    const uint64_t b = l->written++;
    l->first_keys[b] = keys[0];
    l->crcs[b] = crc32_chunked(0, buf, clen);
    w->out_pos += (uint64_t)clen;
    l->offs[b + 1u] = w->out_pos;
    return BUILD_OK;
}

SELDOM enum build_status gpt2_writer_start(FILE *out, uint64_t total_points, uint64_t pyr_thresh,
                                    struct gpt2_writer **w_out)
{
    *w_out = NULL;
    if (pyr_thresh == 0)
        pyr_thresh = GPT2_DEFAULT_PYR_THRESH;
    if (out == NULL || pyr_thresh < GPT2_MIN_PYR_THRESH || pyr_thresh > GPT2_MAX_PYR_THRESH)
        return BUILD_WRITE_ERROR;

    struct gpt2_writer *w = sys_calloc(1, sizeof *w);
    if (w == NULL)
        return BUILD_NO_MEMORY;
    w->out = out;
    w->total_points = total_points;
    w->pyr_thresh = pyr_thresh;
    const int listed = block_list_make(&w->by_place, blocks_for(total_points), GPT2_HEADER_SIZE);
    w->sb_keys = sys_malloc(FOR64_SUPER * sizeof *w->sb_keys);
    w->sb_buf = sys_malloc(FOR64_MAX_SUPER_BYTES);
    if (listed != 0 || w->sb_keys == NULL || w->sb_buf == NULL) {
        gpt2_writer_free(w);
        return BUILD_NO_MEMORY;
    }

    /* Write 512-byte unfinished placeholder (version 0) so a killed build is never misread. */
    struct build_header zero_h;
    struct gpt2_hdr_meta zero_m;
    memset(&zero_h, 0, sizeof zero_h);
    memset(&zero_m, 0, sizeof zero_m);
    unsigned char hbuf[GPT2_HEADER_SIZE];
    encode_gpt2_header(&zero_h, &zero_m, hbuf);
    if (sys_fwrite(hbuf, 1, sizeof hbuf, out) != sizeof hbuf) {
        gpt2_writer_free(w);
        return BUILD_WRITE_ERROR;
    }
    w->out_pos = GPT2_HEADER_SIZE;
    *w_out = w;
    return BUILD_OK;
}

static enum build_status writer_flush_sb(struct gpt2_writer *w)
{
    if (w->sb_len == 0)
        return BUILD_OK;
    const enum build_status st = write_block(w, &w->by_place, w->sb_keys, w->sb_len, w->sb_buf);
    if (st == BUILD_OK)
        w->sb_len = 0;
    return st;
}

/* The tiles of zooms `from` and up that end between the last point and one whose code differs from its in the bits `changed`. */
static int end_tiles(struct gpt2_writer *w, unsigned from, uint64_t changed)
{
    for (unsigned z = GEO_MAX_ZOOM; z >= from && z <= GEO_MAX_ZOOM; z--) {
        const uint64_t points = w->pushed - w->tile_first[z];
        if (z > 0u && changed >> (64u - 2u * z) == 0u)
            break;
        if (points >= w->pyr_thresh &&
            dense_push(&w->dense[z], z == 0u ? 0u : w->prev_code >> (64u - 2u * z), w->tile_first[z], points) != 0)
            return -1;
        w->tile_first[z] = w->pushed;
    }
    return 0;
}

enum build_status gpt2_writer_push(struct gpt2_writer *w, uint64_t code)
{
    if (w->pushed >= w->total_points)
        return BUILD_WRITE_ERROR;
    if (w->pushed > 0 && code < w->prev_code)
        return BUILD_WRITE_ERROR;
    if (w->pushed > 0u && end_tiles(w, 1u, code ^ w->prev_code) != 0)
        return BUILD_NO_MEMORY;

    w->sb_keys[w->sb_len++] = code;
    w->prev_code = code;
    w->pushed++;
    if (w->sb_len == FOR64_SUPER)
        return writer_flush_sb(w);
    return BUILD_OK;
}

/* All numbers are in the temporary file from here on. Returns 0 or -1. */
static int spool_flush(struct spool *s)
{
    if (sys_fwrite(s->buf, 1, s->used, s->file) != s->used)
        return -1;
    s->used = 0;
    return 0;
}

static int spool_add(struct spool *s, uint64_t number)
{
    if (s->used + s->bytes > GPT2_STAGE_SIZE && spool_flush(s) != 0)
        return -1;
    s->sum += number;
    for (unsigned i = 0u; i < s->bytes; i++, number >>= 8)
        s->buf[s->used++] = (unsigned char)number;
    return 0;
}

/* The next n numbers of the file (at most FOR64_SUPER). */
static int spool_take(struct spool *s, uint64_t *numbers, size_t n)
{
    errno = 0;
    if (sys_fread(s->buf, s->bytes, n, s->file) != n)
        return -1;
    const unsigned char *p = s->buf + n * s->bytes;
    while (n-- > 0u) {
        numbers[n] = 0u;
        for (unsigned i = 0u; i < s->bytes; i++)
            numbers[n] = numbers[n] << 8 | *--p;
    }
    return 0;
}

enum build_status gpt2_writer_push_timed(struct gpt2_writer *w, uint64_t code, int64_t ts)
{
    return gpt2_writer_push_values(w, code, ts, 0u);
}

enum build_status gpt2_writer_push_values(struct gpt2_writer *w, uint64_t code, int64_t ts, uint64_t values)
{
    if (!w->has_wm)
        return gpt2_writer_push(w, code);
    const uint64_t after = (uint64_t)ts - (uint64_t)w->wm_params.t_epoch; /* of a time before the epoch: a huge number */
    const uint32_t step = w->wm_params.t_step;
    const uint64_t bucket = after / step;
    if (bucket > w->wm_params.max_bucket)
        return BUILD_BAD_TIME;
    const uint64_t when = w->columns != NULL && !w->seconds ? bucket : after; /* with values, the order goes by what the file knows of the time */
    if (w->pushed > 0u && code == w->prev_code && (when < w->prev_when || (when == w->prev_when && values < w->prev_values)))
        return BUILD_WRITE_ERROR;
    enum build_status st = gpt2_writer_push(w, code);
    if (st != BUILD_OK)
        return st;
    w->prev_when = when;
    w->prev_values = values;
    w->first_ts = w->pushed == 1u || ts < w->first_ts ? ts : w->first_ts;
    w->last_ts = w->pushed == 1u || ts > w->last_ts ? ts : w->last_ts;
    if (w->bucket_points != NULL)
        w->bucket_points[bucket]++;
    if (spool_add(&w->buckets, bucket) != 0 || (w->in_bucket.file != NULL && spool_add(&w->in_bucket, after - bucket * step) != 0) ||
        (w->columns != NULL && spool_add(&w->values, values) != 0))
        return BUILD_TEMP_ERROR;
    return w->tracks != NULL ? tracks_add(w->tracks, code, ts, values) : BUILD_OK;
}

/* Staging buffer writer that appends bytes to FILE* while tracking running CRC-32 and byte count. */
struct stage_out {
    FILE *out;
    unsigned char *buf;
    size_t used;
    uint64_t written;
    uint32_t crc;
};

static int stage_flush(struct stage_out *s)
{
    if (s->used == 0)
        return 0;
    if (sys_fwrite(s->buf, 1, s->used, s->out) != s->used)
        return -1;
    s->crc = crc32_chunked(s->crc, s->buf, s->used);
    s->written += (uint64_t)s->used;
    s->used = 0;
    return 0;
}

static int stage_write(struct stage_out *s, const unsigned char *data, size_t len)
{
    while (len > 0) {
        if (s->used == GPT2_STAGE_SIZE && stage_flush(s) != 0)
            return -1;
        size_t room = GPT2_STAGE_SIZE - s->used;
        size_t take = len < room ? len : room;
        memcpy(s->buf + s->used, data, take);
        s->used += take;
        data += take;
        len -= take;
    }
    return 0;
}

/* Streaming Morton-order pyramid blob encoder (zero 512 KiB grid needed). */
struct pyr_stream_enc {
    struct stage_out stage;
    uint32_t next_cell;
    uint32_t cur_cell;
    uint64_t cur_cnt;
    int have_cur;
    uint64_t total_pushed;
    uint64_t max_allowed;
};

static int pyr_emit_token(struct pyr_stream_enc *e, uint64_t token)
{
    unsigned char tmp[10];
    size_t n = gpt2_encode_leb128(token, tmp);
    if (e->stage.written + (uint64_t)e->stage.used + (uint64_t)n > GPT2_MAX_PYR_BLOB)
        return -1;
    return stage_write(&e->stage, tmp, n);
}

static int pyr_flush_cell(struct pyr_stream_enc *e)
{
    if (!e->have_cur)
        return 0;
    if (e->cur_cell > e->next_cell) {
        uint64_t zrun = (uint64_t)(e->cur_cell - e->next_cell);
        if (pyr_emit_token(e, (zrun << 1) | 1u) != 0)
            return -1;
    }
    if (e->cur_cnt == 0 || e->cur_cnt > e->max_allowed || e->cur_cnt > (UINT64_MAX >> 1))
        return -1;
    if (pyr_emit_token(e, e->cur_cnt << 1) != 0)
        return -1;
    e->total_pushed += e->cur_cnt;
    e->next_cell = e->cur_cell + 1u;
    e->have_cur = 0;
    e->cur_cnt = 0;
    return 0;
}

static int pyr_push_cell(struct pyr_stream_enc *e, uint32_t cell, uint64_t cnt)
{
    if (cnt == 0)
        return 0;
    if (cell >= GPT2_TILE_PIXELS)
        return -1;
    if (e->have_cur) {
        if (cell == e->cur_cell) {
            if (cnt > UINT64_MAX - e->cur_cnt)
                return -1;
            e->cur_cnt += cnt;
            return 0;
        }
        if (cell < e->cur_cell)
            return -1; /* contributions must arrive in nondecreasing Morton cell order */
        if (pyr_flush_cell(e) != 0)
            return -1;
    }
    e->cur_cell = cell;
    e->cur_cnt = cnt;
    e->have_cur = 1;
    return 0;
}

static int pyr_finish_blob(struct pyr_stream_enc *e, uint64_t expected_total)
{
    if (pyr_flush_cell(e) != 0)
        return -1;
    if (e->next_cell < GPT2_TILE_PIXELS) {
        uint64_t zrun = (uint64_t)(GPT2_TILE_PIXELS - e->next_cell);
        if (pyr_emit_token(e, (zrun << 1) | 1u) != 0)
            return -1;
        e->next_cell = GPT2_TILE_PIXELS;
    }
    if (stage_flush(&e->stage) != 0)
        return -1;
    if (e->total_pushed != expected_total || e->stage.written < 1u || e->stage.written > GPT2_MAX_PYR_BLOB)
        return -1;
    return 0;
}

/* 1-slot superblock read memo used during Phase 2 bottom-up pyramid construction. */
struct build_sb_memo {
    int fd;
    uint64_t file_limit;
    uint64_t blk_id;
    size_t blk_n;
    uint64_t *keys;        /* [FOR64_SUPER] */
    unsigned char *raw;    /* [FOR64_MAX_SUPER_BYTES] */
};

static int build_load_sb(const struct gpt2_writer *w, struct build_sb_memo *memo, uint64_t b)
{
    if (memo->blk_id == b)
        return 0;
    if (b >= w->by_place.blocks)
        return -1;
    uint64_t off = w->by_place.offs[b];
    uint64_t clen = w->by_place.offs[b + 1u] - off;
    size_t bn = (size_t)(w->total_points - b * FOR64_SUPER < FOR64_SUPER ? w->total_points - b * FOR64_SUPER
                                                                         : FOR64_SUPER);
    if (clen == 0 || clen > FOR64_MAX_SUPER_BYTES)
        return -1;
    memo->blk_id = UINT64_MAX;
    if (pread_exact_fd(memo->fd, memo->raw, (size_t)clen, off, memo->file_limit, NULL, NULL) != 0)
        return -1;
    if (crc32_chunked(0, memo->raw, (size_t)clen) != w->by_place.crcs[b])
        return -1;
    if (for64_decode_super(memo->raw, (size_t)clen, bn, memo->keys) != 0)
        return -1;
    memo->blk_id = b;
    memo->blk_n = bn;
    return 0;
}

/* Bins sorted points [pos, end) at zoom z directly into the Morton-order pyramid encoder. */
static int build_bin_range(const struct gpt2_writer *w, struct build_sb_memo *memo, uint64_t pos, uint64_t end,
                           unsigned z, struct pyr_stream_enc *enc)
{
    unsigned shift = 48u - 2u * z;
    while (pos < end) {
        uint64_t b = pos / FOR64_SUPER;
        if (build_load_sb(w, memo, b) != 0)
            return -1;
        uint64_t sb_start = b * FOR64_SUPER;
        uint64_t stop = sb_start + memo->blk_n;
        if (stop > end)
            stop = end;
        for (uint64_t i = pos; i < stop; i++) {
            uint32_t cell = (uint32_t)((memo->keys[i - sb_start] >> shift) & 0xFFFFu);
            if (pyr_push_cell(enc, cell, 1u) != 0)
                return -1;
        }
        pos = stop;
    }
    return 0;
}

/* Reads dense child blob C from w->out via pread(), verifies CRC-32, and 2x2 downsamples its
 * Morton cells into parent encoder `enc`. */
static APART int build_add_child(int fd, uint64_t file_limit, const struct dense_rec *child, uint64_t child_max_pixel,
                           unsigned char **blob_buf, size_t *blob_cap, struct pyr_stream_enc *enc)
{
    if (child->comp_len == 0 || child->comp_len > GPT2_MAX_PYR_BLOB)
        return -1;
    if (child->comp_len > *blob_cap) {
        unsigned char *next = sys_realloc(*blob_buf, child->comp_len);
        if (next == NULL)
            return -2; /* out of memory */
        *blob_buf = next;
        *blob_cap = child->comp_len;
    }
    if (pread_exact_fd(fd, *blob_buf, child->comp_len, child->file_off, file_limit, NULL, NULL) != 0)
        return -1;
    if (crc32_chunked(0, *blob_buf, child->comp_len) != child->crc32)
        return -1;

    uint32_t quad_hi = (uint32_t)(child->prefix & 3u) << 14;
    const unsigned char *p = *blob_buf;
    const unsigned char *end = p + child->comp_len;
    uint32_t cell = 0;
    uint64_t sum = 0;
    int prev_zero = 0;
    while (cell < GPT2_TILE_PIXELS) {
        uint64_t tok = 0;
        if (decode_leb128(&p, end, &tok) != 0 || tok < 2u)
            return -1;
        if (tok & 1u) {
            if (prev_zero)
                return -1;
            uint64_t run = tok >> 1;
            if (run == 0 || run > (uint64_t)(GPT2_TILE_PIXELS - cell))
                return -1;
            cell += (uint32_t)run;
            prev_zero = 1;
        } else {
            uint64_t val = tok >> 1;
            if (val == 0 || val > child_max_pixel || val > child->count - sum)
                return -1;
            if (pyr_push_cell(enc, quad_hi | (cell >> 2), val) != 0)
                return -1;
            sum += val;
            cell++;
            prev_zero = 0;
        }
    }
    return (p == end && sum == child->count) ? 0 : -1;
}

/* The directory of a list of blocks: their first keys, where they begin and the last one ends, their CRC-32s. Returns 0 or -1. */
static SELDOM int write_directory(struct stage_out *s, const struct block_list *l)
{
    unsigned char v[8];
    int rc = 0;
    for (uint64_t b = 0; rc == 0 && b < l->blocks; b++) {
        store_le64(v, l->first_keys[b]);
        rc = stage_write(s, v, 8);
    }
    for (uint64_t b = 0; rc == 0 && b <= l->blocks; b++) {
        store_le64(v, l->offs[b]);
        rc = stage_write(s, v, 8);
    }
    for (uint64_t b = 0; rc == 0 && b < l->blocks; b++) {
        store_le32(v, l->crcs[b]);
        rc = stage_write(s, v, 4);
    }
    return rc;
}

/* Zeros up to the next multiple of 64, where a section or the time index begins. Returns 0 or -1. */
static int pad_to_64(struct gpt2_writer *w)
{
    static const unsigned char ZEROS[64];
    const size_t pad = (size_t)(-w->out_pos & 63u);
    if (sys_fwrite(ZEROS, 1, pad, w->out) != pad)
        return -1;
    w->out_pos += (uint64_t)pad;
    return 0;
}

/* What is left of the memory that the build may take, beside the directories and so many bytes more. */
static uint64_t writer_room(const struct gpt2_writer *w, uint64_t more)
{
    const uint64_t used = gpt2_writer_meta_bytes_timed(w->total_points, w->pyr_thresh, w->wm_params.wm_bits) + more;
    return w->wm_mem_budget > used ? w->wm_mem_budget - used : 0u;
}

/* What goes from the order by place into the order by time: the points' keys, as blocks of the list l, or their values, to `lanes`. */
struct ordering {
    struct gpt2_writer *w;
    struct build_sb_memo *memo; /* keys[0..blk_n) are the numbers of the points in the last block that was asked for */
    struct block_list *l;
    unsigned char *buf; /* [FOR64_MAX_SUPER_BYTES] */
    struct lanes *lanes;
    uint64_t room;              /* so many numbers fit into v */
    uint64_t *v, *at, *left;    /* [room], [buckets]: where the bucket's next number goes in v, and how many are still to come */
};

/* The numbers of block b by place. Values are read from the first block to the last. */
static enum build_status numbers_of(struct ordering *o, uint64_t b)
{
    struct build_sb_memo *const memo = o->memo;
    if (o->lanes == NULL)
        return build_load_sb(o->w, memo, b) == 0 ? BUILD_OK : BUILD_WRITE_ERROR;
    if (b == 0u && sys_fseeko(o->w->values.file, 0, SEEK_SET) != 0)
        return BUILD_TEMP_ERROR;
    const uint64_t rest = o->w->total_points - b * FOR64_SUPER;
    memo->blk_id = UINT64_MAX; /* these aren't keys */
    memo->blk_n = rest < FOR64_SUPER ? (size_t)rest : FOR64_SUPER;
    return spool_take(&o->w->values, memo->keys, memo->blk_n) == 0 ? BUILD_OK : BUILD_TEMP_ERROR;
}

/* Writes the numbers v[from..to), which are all of one bucket. */
static enum build_status put_blocks(struct ordering *o, uint64_t from, uint64_t to)
{
    enum build_status st = BUILD_OK;
    for (; st == BUILD_OK && from < to; from += FOR64_SUPER) {
        const size_t n = to - from < FOR64_SUPER ? (size_t)(to - from) : FOR64_SUPER;
        st = o->lanes != NULL ? lanes_block(o->lanes, o->v + from, n) : write_block(o->w, o->l, o->v + from, n, o->buf);
    }
    return st;
}

/* Goes through all points by place and puts the numbers of those in the buckets from..to-1 at v[at[bucket]++], for left[bucket]
 * of each. A single bucket's numbers come in order: whenever `room` of them are together, they are written as blocks. */
static NOINLINE enum build_status gather_buckets(struct ordering *o, uint32_t from, uint32_t to)
{
    struct gpt2_writer *const w = o->w;
    const struct build_sb_memo *const memo = o->memo;
    uint64_t *const keys = o->v, *const at = o->at, *const left = o->left;
    const uint64_t room = o->room;
    if (sys_fflush(w->buckets.file) != 0 || sys_fseeko(w->buckets.file, 0, SEEK_SET) != 0)
        return BUILD_TEMP_ERROR;
    for (uint64_t b = 0u; b < w->by_place.blocks; b++) {
        const enum build_status got = numbers_of(o, b);
        if (got != BUILD_OK)
            return got;
        errno = 0;
        if (sys_fread(w->buckets.buf, 2u, memo->blk_n, w->buckets.file) != memo->blk_n)
            return BUILD_TEMP_ERROR;
        for (size_t i = 0u; i < memo->blk_n; i++) {
            const uint32_t k = w->buckets.buf[2u * i] | (uint32_t)w->buckets.buf[2u * i + 1u] << 8;
            if (k < from || k >= to)
                continue;
            if (left[k] == 0u) { /* the temporary file says something else than what went into it */
                errno = EIO;
                return BUILD_TEMP_ERROR;
            }
            left[k]--;
            keys[at[k]++] = memo->keys[i];
            if (at[k] == room && to - from == 1u) {
                const enum build_status st = put_blocks(o, 0u, room);
                if (st != BUILD_OK)
                    return st;
                at[k] = 0u;
            }
        }
    }
    return BUILD_OK;
}

/* So many blocks the points in the order of their times take. */
static uint64_t blocks_by_time(const struct gpt2_writer *w)
{
    uint64_t blocks = 0u;
    for (uint32_t k = 0u; k <= w->wm_params.max_bucket; k++)
        blocks += blocks_for(w->bucket_points[k]);
    return blocks;
}

/* Writes one number for each point in the order of (bucket, place), in blocks that never hold points of two buckets. Reads what it needs by place, for as
 * many buckets at a time as fit into the memory beside `used` bytes; for a 256th of the points at least, or little memory would mean reading them
 * thousands of times. */
static SELDOM enum build_status order_by_time(struct ordering *o, uint64_t used)
{
    struct gpt2_writer *const w = o->w;
    const uint32_t buckets = w->wm_params.max_bucket + 1u;
    const uint64_t least = w->by_place.blocks / 256u + 1u;
    uint64_t room = writer_room(w, used + buckets * 16u) / (FOR64_SUPER * sizeof(uint64_t)); /* blocks, then points */
    o->room = room = (room < least ? least : room > w->by_place.blocks ? w->by_place.blocks : room) * FOR64_SUPER;

    enum build_status st = BUILD_NO_MEMORY;
    uint64_t *const at = o->at = sys_malloc(buckets * sizeof *at), *const left = o->left = sys_malloc(buckets * sizeof *left);
    o->v = room <= SIZE_MAX / sizeof *o->v ? sys_malloc((size_t)room * sizeof *o->v) : NULL;
    if (at == NULL || left == NULL || o->v == NULL)
        goto done;
    st = BUILD_OK;
    memcpy(left, w->bucket_points, buckets * sizeof *left);
    for (uint32_t from = 0u, to; st == BUILD_OK && from < buckets; from = to) {
        uint64_t n = 0u;
        to = from;
        do {
            at[to] = n;
            n += w->bucket_points[to++];
        } while (to < buckets && n + w->bucket_points[to] <= room);
        if (n != 0u)
            st = gather_buckets(o, from, to);
        for (uint32_t k = from; st == BUILD_OK && k < to; k++) {
            if (left[k] != 0u) {
                errno = EIO;
                st = BUILD_TEMP_ERROR;
            } else {
                st = put_blocks(o, to - from == 1u ? 0u : at[k] - w->bucket_points[k], at[k]);
            }
        }
    }
done:;
    const int why = errno;
    free(o->v);
    free(left);
    free(at);
    errno = why;
    return st;
}

/* Writes the points once more, in the order of their times: their blocks, the directory of these, and for each bucket how many points it and all before it
 * have. */
static APART SELDOM enum build_status write_time_order(struct gpt2_writer *w, struct build_sb_memo *memo, unsigned char *buf, struct gpt2_section *out)
{
    const uint32_t buckets = w->wm_params.max_bucket + 1u;
    const uint64_t blocks = blocks_by_time(w);
    struct block_list l = {0};
    struct ordering o = {.w = w, .memo = memo, .l = &l, .buf = buf};
    enum build_status st = pad_to_64(w) != 0 ? BUILD_WRITE_ERROR : block_list_make(&l, blocks, w->out_pos) != 0 ? BUILD_NO_MEMORY : BUILD_OK;
    if (st == BUILD_OK)
        st = order_by_time(&o, blocks * 20u + buckets * 8u);
    if (st != BUILD_OK)
        goto done;

    struct stage_out s = {.out = w->out, .buf = buf, .used = 0, .written = 0, .crc = 0};
    int rc = l.written != l.blocks ? -1 : write_directory(&s, &l);
    uint64_t sum = 0u;
    for (uint32_t k = 0u; rc == 0 && k < buckets; k++) {
        unsigned char v[8];
        sum += w->bucket_points[k];
        store_le64(v, sum);
        rc = stage_write(&s, v, 8);
    }
    if (rc != 0 || stage_flush(&s) != 0) {
        st = BUILD_WRITE_ERROR;
        goto done;
    }
    w->out_pos += s.written;
    *out = (struct gpt2_section){{'T', 'O', 'R', 'D'}, s.crc, l.offs[0], w->out_pos - l.offs[0]};
done:
    block_list_free(&l);
    return st;
}

/* Writes the points' values: by place, and if the points are there by time, once more in that order. */
static SELDOM enum build_status write_values(struct gpt2_writer *w, struct build_sb_memo *memo, struct gpt2_section *out)
{
    if (spool_flush(&w->values) != 0 || sys_fflush(w->values.file) != 0)
        return BUILD_TEMP_ERROR;
    if (pad_to_64(w) != 0)
        return BUILD_WRITE_ERROR;
    const uint64_t blocks[2] = {w->by_place.blocks, w->by_time ? blocks_by_time(w) : 0u};
    struct ordering o = {.w = w, .memo = memo};
    *out = (struct gpt2_section){{'V', 'A', 'L', 'S'}, 0u, w->out_pos, 0u};
    enum build_status st = lanes_begin(w->out, w->out_pos, w->columns, blocks, &o.lanes);
    for (uint64_t b = 0u; st == BUILD_OK && b < blocks[0]; b++) {
        st = numbers_of(&o, b);
        if (st == BUILD_OK)
            st = lanes_block(o.lanes, memo->keys, memo->blk_n);
    }
    if (st == BUILD_OK && w->by_time)
        st = order_by_time(&o, lanes_bytes(w->columns, blocks));
    if (st == BUILD_OK)
        st = lanes_end(o.lanes, w->values.sum, &out->size, &out->crc32);
    lanes_free(o.lanes);
    w->out_pos += out->size;
    spool_close(&w->values);
    return st;
}

/* Writes the points' seconds. */
static SELDOM enum build_status write_seconds(struct gpt2_writer *w, struct gpt2_section *out)
{
    if (spool_flush(&w->in_bucket) != 0)
        return BUILD_TEMP_ERROR;
    if (pad_to_64(w) != 0)
        return BUILD_WRITE_ERROR;
    *out = (struct gpt2_section){{'S', 'E', 'C', 'S'}, 0u, w->out_pos, wm_seconds_bytes(w->total_points, w->wm_params.t_step)};
    const struct seconds_in in = {.buckets = w->buckets.file,
                                  .seconds = w->in_bucket.file,
                                  .points = w->total_points,
                                  .sum = w->in_bucket.sum,
                                  .each = w->bucket_points,
                                  .time = &w->wm_params};
    const enum build_status st = seconds_write(w->out, w->out_pos, &in, writer_room(w, 0u), &out->crc32);
    w->out_pos += out->size;
    spool_close(&w->in_bucket);
    return st;
}

/* Writes the points name by name. */
static SELDOM enum build_status write_tracks(struct gpt2_writer *w, struct gpt2_section *out)
{
    if (pad_to_64(w) != 0)
        return BUILD_WRITE_ERROR;
    *out = (struct gpt2_section){{'T', 'R', 'A', 'K'}, 0u, w->out_pos, 0u};
    const enum build_status st = tracks_write(w->tracks, w->out, w->out_pos, writer_room(w, 0u), &out->size, &out->crc32);
    w->out_pos += out->size;
    tracks_free(w->tracks); /* the time index needs its memory and its place on the disk */
    w->tracks = NULL;
    return st;
}

/* Readers rely on what a file says about its first and its last time: to the second if it knows the seconds, else to the step. */
static SELDOM int times_are_others(const struct gpt2_writer *w)
{
    const struct wm_params *const p = &w->wm_params;
    const uint64_t each = w->seconds ? 1u : p->t_step, from = (uint64_t)p->t_epoch;
    const int64_t first = w->has_epoch_slot ? w->t_data_min : p->t_epoch;
    return ((uint64_t)w->first_ts - from) / each != ((uint64_t)first - from) / each ||
           ((uint64_t)w->last_ts - from) / each != ((uint64_t)p->t_max - from) / each;
}

SELDOM enum build_status gpt2_writer_finish(struct gpt2_writer *w, const struct build_header *stats)
{
    if (w == NULL || stats == NULL || w->pushed != w->total_points || stats->count != w->total_points)
        return BUILD_WRITE_ERROR;
    const enum build_status sorted = w->tracks != NULL ? tracks_added(w->tracks) : BUILD_OK; /* the other sections need its memory */
    if (sorted != BUILD_OK)
        return sorted;
    if (w->has_wm && times_are_others(w))
        return BUILD_BAD_TIME;

    enum build_status status = writer_flush_sb(w);
    if (status != BUILD_OK)
        return status;
    if (w->by_place.written != w->by_place.blocks)
        return BUILD_WRITE_ERROR;

    if (end_tiles(w, 0u, UINT64_MAX) != 0)
        return BUILD_NO_MEMORY;

    uint64_t pyr_off = w->out_pos;
    if (sys_fflush(w->out) != 0)
        return BUILD_WRITE_ERROR;

    unsigned char *stage_buf = sys_malloc(GPT2_WRITE_STAGE);
    unsigned char *blob_buf = NULL;
    size_t blob_cap = 0;
    struct build_sb_memo memo = {
        .fd = fileno(w->out),
        .file_limit = pyr_off,
        .blk_id = UINT64_MAX,
        .blk_n = 0,
        .keys = w->sb_keys, /* reuse Phase 1 buffer (no longer needed for encoding) */
        .raw = w->sb_buf,   /* reuse Phase 1 buffer */
    };
    if (stage_buf == NULL)
        return BUILD_NO_MEMORY;

    /* Phase 2: bottom-up sparse dense-tile pyramid (z = 24 down to 0). */
    uint64_t pidx_count = 0;
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++)
        pidx_count += (uint64_t)w->dense[z].len;

    if (pidx_count > 0) {
        if (memo.fd < 0) {
            free(stage_buf);
            return BUILD_WRITE_ERROR;
        }
        for (unsigned z = GEO_MAX_ZOOM + 1u; z-- > 0;) {
            struct dense_list *cur_list = &w->dense[z];
            const struct dense_list *child_list = z < GEO_MAX_ZOOM ? &w->dense[z + 1u] : NULL;
            size_t child_j = 0;
            uint64_t readable_limit = w->out_pos; /* everything flushed before zoom z started */

            for (size_t i = 0; i < cur_list->len; i++) {
                struct dense_rec *r = &cur_list->items[i];
                r->file_off = w->out_pos;
                struct pyr_stream_enc enc = {
                    .stage = {.out = w->out, .buf = stage_buf, .used = 0, .written = 0, .crc = 0},
                    .next_cell = 0,
                    .cur_cell = 0,
                    .cur_cnt = 0,
                    .have_cur = 0,
                    .total_pushed = 0,
                    .max_allowed = stats->max_pixel_count[z],
                };
                uint64_t pos = r->first;
                uint64_t end = r->first + r->count;
                if (child_list != NULL) {
                    while (child_j < child_list->len && (child_list->items[child_j].prefix >> 2) == r->prefix) {
                        const struct dense_rec *c = &child_list->items[child_j++];
                        if (c->first < pos || c->count > end - c->first) {
                            status = BUILD_WRITE_ERROR;
                            goto done;
                        }
                        if (build_bin_range(w, &memo, pos, c->first, z, &enc) != 0) {
                            status = BUILD_WRITE_ERROR;
                            goto done;
                        }
                        int ch_rc = build_add_child(memo.fd, readable_limit, c, stats->max_pixel_count[z + 1u],
                                                    &blob_buf, &blob_cap, &enc);
                        if (ch_rc != 0) {
                            status = ch_rc == -2 ? BUILD_NO_MEMORY : BUILD_WRITE_ERROR;
                            goto done;
                        }
                        pos = c->first + c->count;
                    }
                }
                if (build_bin_range(w, &memo, pos, end, z, &enc) != 0 || pyr_finish_blob(&enc, r->count) != 0) {
                    status = BUILD_WRITE_ERROR;
                    goto done;
                }
                r->comp_len = (uint32_t)enc.stage.written;
                r->crc32 = enc.stage.crc;
                w->out_pos += enc.stage.written;
            }
            if (child_list != NULL && child_j != child_list->len) {
                status = BUILD_WRITE_ERROR;
                goto done;
            }
            if (sys_fflush(w->out) != 0) {
                status = BUILD_WRITE_ERROR;
                goto done;
            }
        }
    }

    /* Phase 3a: write directory (explicit little-endian: first_keys[B], block_offs[B+1], block_crcs[B]). */
    uint64_t dir_off = w->out_pos;
    struct stage_out dir_out = {.out = w->out, .buf = stage_buf, .used = 0, .written = 0, .crc = 0};
    if (write_directory(&dir_out, &w->by_place) != 0 || stage_flush(&dir_out) != 0) {
        status = BUILD_WRITE_ERROR;
        goto done;
    }
    w->out_pos += dir_out.written;

    /* Phase 3b: write pyramid index sorted by tile_key ascending (z = 0..24, prefix ascending). */
    uint64_t pidx_off = w->out_pos;
    struct stage_out pidx_out = {.out = w->out, .buf = stage_buf, .used = 0, .written = 0, .crc = 0};
    unsigned char rec32[GPT2_PENTRY_WIRE_SIZE];
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++) {
        for (size_t i = 0; i < w->dense[z].len; i++) {
            const struct dense_rec *r = &w->dense[z].items[i];
            uint64_t tile_key = ((uint64_t)z << 48) | r->prefix;
            store_le64(rec32 + 0, tile_key);
            store_le64(rec32 + 8, r->file_off);
            store_le64(rec32 + 16, r->count);
            store_le32(rec32 + 24, r->comp_len);
            store_le32(rec32 + 28, r->crc32);
            if (stage_write(&pidx_out, rec32, sizeof rec32) != 0) {
                status = BUILD_WRITE_ERROR;
                goto done;
            }
        }
    }
    if (stage_flush(&pidx_out) != 0) {
        status = BUILD_WRITE_ERROR;
        goto done;
    }
    w->out_pos += pidx_out.written;

    struct gpt2_section sections[GPT2_SECTIONS] = {{{0}, 0u, 0u, 0u}};
    size_t section_n = 0u;
    if (w->has_wm && spool_flush(&w->buckets) != 0) {
        status = BUILD_TEMP_ERROR;
        goto done;
    }
    if (w->by_time) {
        status = write_time_order(w, &memo, stage_buf, &sections[section_n++]);
        if (status != BUILD_OK)
            goto done;
    }
    if (w->in_bucket.file != NULL) {
        status = write_seconds(w, &sections[section_n++]);
        if (status != BUILD_OK)
            goto done;
    }
    if (w->columns != NULL) {
        status = write_values(w, &memo, &sections[section_n++]);
        if (status != BUILD_OK)
            goto done;
    }
    if (w->tracks != NULL) {
        status = write_tracks(w, &sections[section_n++]);
        if (status != BUILD_OK)
            goto done;
    }

    /* Phase 4 (optional Step 21): append Wavelet Matrix time index after pidx. */
    uint32_t hdr_flags = 0u;
    uint64_t wm_off = 0u, wm_bytes = 0u, t_epoch_bits = 0u;
    uint32_t t_step = 0u, wm_crc32 = 0u, wm_bits = 0u;
    if (w->has_wm && w->total_points > 0u) {
        free(w->buckets.buf);
        w->buckets.buf = NULL;
        free(blob_buf);
        blob_buf = NULL;
        free(stage_buf);
        stage_buf = NULL;

        if (pad_to_64(w) != 0) {
            status = BUILD_WRITE_ERROR;
            goto done;
        }
        wm_off = w->out_pos;
        status = wm_write_section(w->out, w->buckets.file, w->total_points, &w->wm_params, &w->wm_tmp, writer_room(w, 0u),
                                  &w->buckets.sum, &wm_bytes, &wm_crc32);
        int wm_errno = errno;
        spool_close(&w->buckets);
        if (status != BUILD_OK) {
            errno = wm_errno;
            goto done;
        }
        w->out_pos += wm_bytes;
        int64_t slot_ep = w->wm_params.t_epoch;
        if (w->has_epoch_slot)
            (void)gpt2_slot_epoch(w->grid_anchor, w->wm_params.t_step, w->slot_index, &slot_ep);
        hdr_flags = GPT2_FLAG_WM_TIME | (w->has_epoch_slot ? GPT2_FLAG_EPOCH_SLOT : 0u) |
                    (slot_ep != w->wm_params.t_epoch ? GPT2_FLAG_LOCAL_WM_BASE : 0u) | (w->seconds ? GPT2_FLAG_SECONDS : 0u);
        t_epoch_bits = (uint64_t)w->wm_params.t_epoch;
        t_step = w->wm_params.t_step;
        wm_bits = w->wm_params.wm_bits;
    }

    /* Phase 3c: seek to 0 and write finalized 512-byte header with header_crc32. */
    struct gpt2_hdr_meta meta = {
        .version = GPT2_VERSION,
        .flags = hdr_flags | (section_n != 0u ? GPT2_FLAG_SECTIONS : 0u),
        .pyr_thresh = w->pyr_thresh,
        .block_count = w->by_place.blocks,
        .pidx_count = pidx_count,
        .sb_off = GPT2_HEADER_SIZE,
        .pyr_off = pyr_off,
        .dir_off = dir_off,
        .pidx_off = pidx_off,
        .file_size = w->out_pos,
        .dir_crc32 = dir_out.crc,
        .pidx_crc32 = pidx_out.crc,
        .wm_off = wm_off,
        .wm_bytes = wm_bytes,
        .t_epoch_bits = t_epoch_bits,
        .t_step = t_step,
        .wm_crc32 = wm_crc32,
        .wm_bits = wm_bits,
        .grid_anchor = w->has_epoch_slot ? w->grid_anchor : 0,
        .slot_index = w->has_epoch_slot ? w->slot_index : 0,
        .t_data_min = w->has_epoch_slot ? w->t_data_min : 0,
        .sections = {sections[0], sections[1], sections[2], sections[3]},
    };
    unsigned char hbuf[GPT2_HEADER_SIZE];
    encode_gpt2_header(stats, &meta, hbuf);
    if (sys_fseeko(w->out, 0, SEEK_SET) != 0 || sys_fwrite(hbuf, 1, sizeof hbuf, w->out) != sizeof hbuf ||
        sys_fflush(w->out) != 0) {
        status = BUILD_WRITE_ERROR;
        goto done;
    }
    status = BUILD_OK;

done:
    free(blob_buf);
    free(stage_buf);
    return status;
}

SELDOM void gpt2_writer_free(struct gpt2_writer *w)
{
    if (w == NULL)
        return;
    block_list_free(&w->by_place);
    free(w->bucket_points);
    free(w->sb_keys);
    free(w->sb_buf);
    spool_close(&w->buckets);
    spool_close(&w->in_bucket);
    spool_close(&w->values);
    tracks_free(w->tracks);
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++)
        free(w->dense[z].items);
    free(w);
}

/* ============================================================================
 * Immutable Pure-pread() / Buffer Reader & Open-Time Structural Validation
 * ============================================================================ */

struct gpt2_pentry {
    uint64_t tile_key;
    uint64_t file_off;
    uint64_t tile_points;
    uint32_t comp_len;
    uint32_t crc32;
};
_Static_assert(sizeof(struct gpt2_pentry) == GPT2_PENTRY_WIRE_SIZE, "gpt2_pentry must be 32 packed bytes");

/* The points once more, in the order of (bucket, key), in blocks of which none has points of two buckets. The numbers of these
 * blocks go on after those of the blocks by place. */
struct time_order {
    uint32_t buckets;     /* 0: the file doesn't have them */
    uint64_t *ends;       /* [buckets] the points in this bucket and in all before it */
    uint64_t *blocks_at;  /* [buckets + 1] the bucket's first block; the last one is how many blocks there are */
    uint64_t *seconds_at; /* [buckets] only if the file knows the points' seconds: where the bucket's begin (struct wm_run) */
    uint64_t *first_keys; /* [blocks] first of three arrays in one piece of memory, like dir_buf below */
    uint64_t *offs;       /* [blocks + 1] */
    uint32_t *crcs;       /* [blocks] */
};

struct gpt2_file {
    int fd;                      /* >= 0 for pread() file mode; -1 for memory buffer mode */
    const unsigned char *buf;    /* non-NULL for tilefile_check buffer mode; NULL for fd mode */
    uint64_t file_size;
    struct build_header header;
    uint64_t pyr_thresh;
    uint64_t block_count;
    uint64_t pidx_count;
    uint64_t pyr_off;
    uint64_t dir_off;

    unsigned char *dir_buf;      /* single contiguous backing allocation when loaded via fast LE path */
    uint64_t *first_keys;        /* [block_count] */
    uint64_t *block_offs;        /* [block_count + 1] */
    uint32_t *block_crcs;        /* [block_count] */
    struct gpt2_pentry *pidx;    /* [pidx_count], sorted ascending by tile_key */
    struct time_order times;
    struct values values;        /* no columns: the points have none */
    struct values tracks;        /* the same, */
    uint32_t track_names;        /* and which of the points' columns the names are in */
    _Atomic uint32_t *sb_verified;        /* 1 bit per superblock: verified keys[0] and cross-block order */
    _Atomic uint32_t *pidx_verified;      /* 1 bit per pidx entry: verified exact tile_points vs superblocks */
    _Atomic uint32_t *pidx_cuts_verified; /* 1 bit per pidx entry: verified exact per-pixel start/end keys */
    struct wm_index *wm;             /* non-NULL when GPT2_FLAG_WM_TIME is set */
    int has_epoch_slot;
    int64_t grid_anchor;
    int64_t slot_index;
    int64_t t_data_min;
    _Atomic uint64_t dataset_id;     /* monotonic unique ID for cache keys (rotated on ctime-only) */
    unsigned char open_hdr[GPT2_HEADER_SIZE]; /* exact open-time 512-byte header for ETag + ctime revalidation */
    struct blkcache *cache;          /* optional shared checked-data CLOCK cache (borrowed) */
    _Atomic int bypass_cache;        /* non-zero after on-disk mutation/corruption: skip blkcache */
    _Atomic int verified_disabled;   /* non-zero after ctime/mutation/corruption: ignore sb/pidx verified bits */
#ifdef GPSTILES_WASM
    struct remote_index *remote;     /* the file lies on a server */
#endif
};

/* ---- Files on a server (remote.h): what the reader asks before it uses a piece. All of it is constant in the native program. ---- */

#ifdef GPSTILES_WASM
#define SET_REMOTE(g, ix) ((g)->remote = (ix))
#define ON_SERVER(g) ((g)->remote != NULL)
#define HAS_SIDECAR(g) (ON_SERVER(g) && (g)->remote->head != NULL)
#define TILE_UNKNOWN(idx) ((idx) == SIZE_MAX) /* after find_pidx(): the page that says whether the tile is dense isn't here */
static enum tilefile_status remote_tables(struct gpt2_file *g);
static void remote_fingerprint(const struct gpt2_file *g, uint64_t *fp1, uint64_t *fp2);
static int remote_tile_page(const struct gpt2_file *g, uint64_t tile_key, size_t *lo, size_t *hi);
static void need_first_keys(const struct gpt2_file *g, uint64_t first, uint64_t last, uint64_t key);
static int tile_ends_absent(const struct gpt2_file *g, uint64_t low, uint64_t high);
static int block_absent(const struct gpt2_file *g, uint64_t b);
static int blocks_absent(const struct gpt2_file *g, uint64_t first, uint64_t last);
static int blob_absent(const struct gpt2_file *g, const struct gpt2_pentry *pe);
struct block;
static int make_up_block(struct gpt2_cursor *c, uint64_t b, struct block *k);
#else
#define SET_REMOTE(g, ix) ((void)0)
#define ON_SERVER(g) 0
#define HAS_SIDECAR(g) 0
#define TILE_UNKNOWN(idx) 0
#define remote_tables(g) TILEFILE_OK
#define remote_fingerprint(g, fp1, fp2) ((void)0)
#define remote_tile_page(g, tile_key, lo, hi) 1
#define need_first_keys(g, first, last, key) ((void)0)
#define tile_ends_absent(g, low, high) 0
#define block_absent(g, b) 0
#define blocks_absent(g, first, last) 0
#define blob_absent(g, pe) 0
#define make_up_block(c, b, k) (-1)
#endif

static struct blkcache *gpt2_active_cache(const struct gpt2_file *g)
{
    if (g->cache == NULL || atomic_load_explicit(&g->bypass_cache, memory_order_acquire) != 0)
        return NULL;
    return g->cache;
}

static uint64_t gpt2_mix64(uint64_t x)
{
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

static NOINLINE void gpt2_fp_u64(uint64_t *a, uint64_t *b, uint64_t v)
{
    *a = gpt2_mix64(*a ^ v);
    *b = gpt2_mix64(*b + v + UINT64_C(0x9e3779b97f4a7c15));
}

/* Begins with whole u64 numbers. */
static void gpt2_fp_bytes(const unsigned char *data, size_t size, uint64_t *a, uint64_t *b)
{
    *a = UINT64_C(14695981039346656037);
    *b = UINT64_C(0x243f6a8885a308d3);
    for (size_t i = 0u; i + 8u <= size; i += 8u)
        gpt2_fp_u64(a, b, load_le64(data + i));
}

static void gpt2_fp_end(uint64_t a, uint64_t b, uint64_t *fp1, uint64_t *fp2)
{
    if (fp1 != NULL)
        *fp1 = gpt2_mix64(a ^ (b >> 13));
    if (fp2 != NULL)
        *fp2 = gpt2_mix64(b ^ (a << 7));
}

/* Computes a 128-bit content fingerprint over the validated 512-byte header, every superblock CRC,
 * every pyramid tile CRC/key/len, and every WM chunk CRC/popcount already loaded in RAM (Step 27).
 * Computed on demand in gpt2_header_fingerprint() (called once per dataset at server startup) so
 * single-shot CLI opens (render/count/info) on billion-point datasets pay zero open-time hashing cost. */
static void gpt2_compute_fingerprint(const struct gpt2_file *g, uint64_t *fp1, uint64_t *fp2)
{
    uint64_t a, b;
    gpt2_fp_bytes(g->open_hdr, GPT2_HEADER_SIZE, &a, &b);
    gpt2_fp_u64(&a, &b, g->block_count);
    for (uint64_t i = 0u; i < g->block_count; i++) {
        gpt2_fp_u64(&a, &b, g->first_keys[i]);
        gpt2_fp_u64(&a, &b, ((uint64_t)g->block_crcs[i] << 32) ^ (g->block_offs[i + 1u] - g->block_offs[i]));
    }
    gpt2_fp_u64(&a, &b, g->pidx_count);
    for (uint64_t i = 0u; i < g->pidx_count; i++) {
        gpt2_fp_u64(&a, &b, g->pidx[i].tile_key);
        gpt2_fp_u64(&a, &b, ((uint64_t)g->pidx[i].crc32 << 32) | (uint64_t)g->pidx[i].comp_len);
    }
    if (g->wm != NULL) {
        uint64_t wm1 = 0u, wm2 = 0u;
        wm_meta_fingerprint(g->wm, &wm1, &wm2);
        gpt2_fp_u64(&a, &b, UINT64_C(1));
        gpt2_fp_u64(&a, &b, wm1);
        gpt2_fp_u64(&a, &b, wm2);
    } else {
        gpt2_fp_u64(&a, &b, UINT64_C(0));
    }
    gpt2_fp_end(a, b, fp1, fp2);
}

void gpt2_fingerprint(const unsigned char *data, size_t size, uint64_t *fp1, uint64_t *fp2)
{
    uint64_t a, b;
    gpt2_fp_bytes(data, size, &a, &b);
    gpt2_fp_end(a, b, fp1, fp2);
}

#ifdef __linux__
static uint64_t gpt2_os_page_size(void)
{
    long ps = sysconf(_SC_PAGESIZE);
    if (ps >= 4096 && ((uint64_t)ps & ((uint64_t)ps - 1u)) == 0u)
        return (uint64_t)ps;
    return 4096u;
}
#endif

/* Drops full interior OS pages of an admitted read from the Linux page cache (never rounds
 * outward, so uncached neighboring blocks on shared boundary pages are never evicted). Gated
 * on admission and large buffer-pool sizing so default 64 MiB L1 caches preserve Linux L2 hits. */
static void gpt2_fadvise_dontneed(const struct gpt2_file *g, uint64_t off, size_t len)
{
#ifdef __linux__
    if (g->cache == NULL || g->fd < 0 || len == 0u)
        return;
    size_t cap = blkcache_capacity_bytes(g->cache);
    if (cap < BLKCACHE_DONTNEED_MIN_BYTES || g->file_size <= (uint64_t)cap * BLKCACHE_DONTNEED_FILE_RATIO)
        return;
    uint64_t ps = gpt2_os_page_size();
    if (len < ps)
        return;
    uint64_t mask = ps - 1u;
    uint64_t d_off = (off + mask) & ~mask;
    uint64_t d_end = (off + (uint64_t)len) & ~mask;
    if (d_end > d_off)
        (void)posix_fadvise(g->fd, (off_t)d_off, (off_t)(d_end - d_off), POSIX_FADV_DONTNEED);
#else
    (void)g;
    (void)off;
    (void)len;
#endif
}

/* Compile both the direct little-endian pread() path and the portable load_le64/load_le32 path
 * unconditionally so CI type-checks both and exercises the portable path via gpt2_open_buf()
 * (and via -DGPT2_PORTABLE_LOAD for fd-backed files). */
static int gpt2_use_fast_le_load(const struct gpt2_file *g)
{
#if !defined(GPT2_PORTABLE_LOAD) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return g->fd >= 0 && g->buf == NULL;
#else
    (void)g;
    return 0;
#endif
}

static int bitset_test(const _Atomic uint32_t *bits, uint64_t idx)
{
    uint32_t w = atomic_load_explicit(&bits[idx >> 5], memory_order_acquire);
    return (int)((w >> (idx & 31u)) & 1u);
}

static void bitset_set(_Atomic uint32_t *bits, uint64_t idx)
{
    atomic_fetch_or_explicit(&bits[idx >> 5], UINT32_C(1) << (idx & 31u), memory_order_release);
}

static int gpt2_verified_test(const struct gpt2_file *g, const _Atomic uint32_t *bits, uint64_t idx)
{
    if (ON_SERVER(g))
        return 1; /* that is for `gpstiles verify` to find out: it takes reading most of the file */
    if (atomic_load_explicit(&g->bypass_cache, memory_order_acquire) != 0 ||
        atomic_load_explicit(&g->verified_disabled, memory_order_acquire) != 0)
        return 0;
    return bitset_test(bits, idx);
}

static SMALL int gpt2_read_source(const struct gpt2_file *g, unsigned char *dst, size_t len, uint64_t off,
                            struct gpt2_error *err, uint64_t where, const char *what)
{
    if (off > g->file_size || len > g->file_size - off) {
        if (err != NULL && err->code == GPT2_OK) {
            *err = (struct gpt2_error){GPT2_E_CORRUPT, 0, what, where};
            tilefile_record_error("gpt2", what, where, 1, 0);
        }
        return -1;
    }
    if (g->buf != NULL) {
        if (off > (uint64_t)SIZE_MAX || (uint64_t)len > (uint64_t)SIZE_MAX - off) {
            if (err != NULL && err->code == GPT2_OK) {
                *err = (struct gpt2_error){GPT2_E_CORRUPT, 0, what, where};
                tilefile_record_error("gpt2", what, where, 1, 0);
            }
            return -1;
        }
        memcpy(dst, g->buf + (size_t)off, len);
        return 0;
    }
    int eof = 0, sys_err = 0;
    if (pread_exact_fd(g->fd, dst, len, off, g->file_size, &eof, &sys_err) != 0) {
        if (err != NULL && err->code == GPT2_OK) {
            const char *msg = eof ? "truncated read" : what;
            *err = (struct gpt2_error){eof ? GPT2_E_CORRUPT : GPT2_E_IO, sys_err, msg, where};
            tilefile_record_error("gpt2", msg, where, 1, sys_err);
        }
        return -1;
    }
    return 0;
}

static SMALL const struct gpt2_pentry *find_pidx(const struct gpt2_file *g, uint64_t tile_key, size_t *idx_out)
{
    size_t lo = 0, hi = (size_t)g->pidx_count;
    if (!remote_tile_page(g, tile_key, &lo, &hi)) {
        *idx_out = SIZE_MAX;
        return NULL;
    }
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (g->pidx[mid].tile_key < tile_key)
            lo = mid + 1u;
        else
            hi = mid;
    }
    if (lo < (size_t)g->pidx_count && g->pidx[lo].tile_key == tile_key) {
        if (idx_out != NULL)
            *idx_out = lo;
        return &g->pidx[lo];
    }
    return NULL;
}

static enum tilefile_status open_read_status(const struct gpt2_error *err)
{
    if (err->code == GPT2_E_IO) {
        errno = err->sys_errno != 0 ? err->sys_errno : EIO;
        return TILEFILE_OPEN_ERROR;
    }
    return TILEFILE_CORRUPT;
}

#ifndef GPT2_SINGLE_PASS_MAX_BYTES
#define GPT2_SINGLE_PASS_MAX_BYTES (UINT64_C(16) * 1024u * 1024u)
#endif

/* Validates directory invariants and CRC-32 using only the 256 KiB staging buffer (zero large
 * heap allocations) for directories larger than GPT2_SINGLE_PASS_MAX_BYTES.
 * Validates block_offs[0..B] FIRST so a zero-filled sparse hole fails on the first 256 KiB read
 * instead of scanning a huge zeroed first_keys[] section before checking offsets. */
static SELDOM enum tilefile_status prevalidate_dir_streaming(const struct gpt2_file *g, const struct gpt2_hdr_meta *m,
                                                      unsigned char *chunk_buf)
{
    uint64_t b = m->block_count;
    struct gpt2_error io_err = {0};

    /* Pass 1 (fail-fast): block_offs[0..B] monotonicity & exact FOR-64 byte bounds. */
    uint64_t bo_pos = m->dir_off + b * 8u;
    uint64_t idx = 0;
    uint64_t prev_off = 0;
    uint64_t bo_count = b + 1u;
    while (idx < bo_count) {
        uint64_t rem = bo_count - idx;
        size_t take = rem > (GPT2_STAGE_SIZE / 8u) ? (GPT2_STAGE_SIZE / 8u) : (size_t)rem;
        size_t bytes = take * 8u;
        if (gpt2_read_source(g, chunk_buf, bytes, bo_pos, &io_err, 0, "directory read failed") != 0)
            return open_read_status(&io_err);
        for (size_t i = 0; i < take; i++) {
            uint64_t cur_off = load_le64(chunk_buf + 8u * i);
            uint64_t ei = idx + (uint64_t)i;
            if (ei == 0u) {
                if (cur_off != GPT2_HEADER_SIZE)
                    return TILEFILE_CORRUPT;
            } else {
                if (cur_off <= prev_off || cur_off > m->pyr_off)
                    return TILEFILE_CORRUPT;
                uint64_t sb_idx = ei - 1u;
                size_t bn = (size_t)(g->header.count - sb_idx * FOR64_SUPER < FOR64_SUPER
                                         ? g->header.count - sb_idx * FOR64_SUPER
                                         : FOR64_SUPER);
                uint64_t clen = cur_off - prev_off;
                if (clen < for64_min_bytes(bn) || clen > for64_max_bytes(bn))
                    return TILEFILE_CORRUPT;
            }
            prev_off = cur_off;
        }
        bo_pos += (uint64_t)bytes;
        idx += (uint64_t)take;
    }
    if (prev_off != m->pyr_off)
        return TILEFILE_CORRUPT;

    /* Pass 2: monotonic first_keys[] + full directory CRC-32 across first_keys || block_offs || block_crcs. */
    uint32_t crc = 0;
    uint64_t pos = m->dir_off;
    uint64_t prev_fk = 0;
    idx = 0;
    while (idx < b) {
        uint64_t rem = b - idx;
        size_t take = rem > (GPT2_STAGE_SIZE / 8u) ? (GPT2_STAGE_SIZE / 8u) : (size_t)rem;
        size_t bytes = take * 8u;
        if (gpt2_read_source(g, chunk_buf, bytes, pos, &io_err, 0, "directory read failed") != 0)
            return open_read_status(&io_err);
        crc = crc32_chunked(crc, chunk_buf, bytes);
        for (size_t i = 0; i < take; i++) {
            uint64_t fk = load_le64(chunk_buf + 8u * i);
            if ((idx > 0u || i > 0u) && fk < prev_fk)
                return TILEFILE_CORRUPT;
            prev_fk = fk;
        }
        pos += (uint64_t)bytes;
        idx += (uint64_t)take;
    }

    uint64_t tail_rem = (b + 1u) * 8u + b * 4u;
    while (tail_rem > 0u) {
        size_t bytes = tail_rem > GPT2_STAGE_SIZE ? GPT2_STAGE_SIZE : (size_t)tail_rem;
        if (gpt2_read_source(g, chunk_buf, bytes, pos, &io_err, 0, "directory read failed") != 0)
            return open_read_status(&io_err);
        crc = crc32_chunked(crc, chunk_buf, bytes);
        pos += (uint64_t)bytes;
        tail_rem -= (uint64_t)bytes;
    }
    return crc == m->dir_crc32 ? TILEFILE_OK : TILEFILE_CORRUPT;
}

/* Directory loader with multi-entry sparse-hole probes before allocation, bounded streaming
 * pre-validation above 16 MiB (prevents forged sparse-file OOM), and fast single-pass LE load. */
static enum tilefile_status load_and_validate_dir(struct gpt2_file *g, const struct gpt2_hdr_meta *m,
                                                  unsigned char *chunk_buf)
{
    uint64_t b = m->block_count;
    if (b > SIZE_MAX / sizeof(uint64_t) - 1u || b > (SIZE_MAX - 8u) / 20u)
        return TILEFILE_NO_MEMORY;

    struct gpt2_error io_err = {0};
    /* Upfront multi-entry sparse-hole probe of block_offs[0..min(B,32)] and block_offs[B-1..B]
     * BEFORE any heap allocation (rejects boundary-only forged sparse files with zero malloc). */
    size_t probe_n = b < 32u ? (size_t)b : 32u;
    unsigned char probe_buf[33u * 8u];
    if (gpt2_read_source(g, probe_buf, (probe_n + 1u) * 8u, m->dir_off + b * 8u, &io_err, 0,
                         "directory read failed") != 0)
        return open_read_status(&io_err);
    uint64_t prev_off = load_le64(probe_buf);
    if (prev_off != GPT2_HEADER_SIZE)
        return TILEFILE_CORRUPT;
    for (size_t i = 0; i < probe_n; i++) {
        uint64_t cur_off = load_le64(probe_buf + (i + 1u) * 8u);
        if (cur_off <= prev_off || cur_off > m->pyr_off)
            return TILEFILE_CORRUPT;
        size_t bn = (size_t)(g->header.count - (uint64_t)i * FOR64_SUPER < FOR64_SUPER
                                 ? g->header.count - (uint64_t)i * FOR64_SUPER
                                 : FOR64_SUPER);
        uint64_t clen = cur_off - prev_off;
        if (clen < for64_min_bytes(bn) || clen > for64_max_bytes(bn))
            return TILEFILE_CORRUPT;
        prev_off = cur_off;
    }
    if (b == 0u) {
        if (m->pyr_off != GPT2_HEADER_SIZE)
            return TILEFILE_CORRUPT;
    } else if (b > probe_n) {
        unsigned char tail16[16];
        if (gpt2_read_source(g, tail16, 16u, m->dir_off + (2u * b - 1u) * 8u, &io_err, 0,
                             "directory read failed") != 0)
            return open_read_status(&io_err);
        uint64_t tail_prev = load_le64(tail16);
        uint64_t tail_end = load_le64(tail16 + 8u);
        size_t last_bn = (size_t)(g->header.count - (b - 1u) * FOR64_SUPER);
        if (tail_end != m->pyr_off || tail_end <= tail_prev || tail_prev < prev_off)
            return TILEFILE_CORRUPT;
        uint64_t last_clen = tail_end - tail_prev;
        if (last_clen < for64_min_bytes(last_bn) || last_clen > for64_max_bytes(last_bn))
            return TILEFILE_CORRUPT;
    } else if (prev_off != m->pyr_off) {
        return TILEFILE_CORRUPT;
    }

    uint64_t dir_bytes64 = b * 20u + 8u;
    if (dir_bytes64 > GPT2_SINGLE_PASS_MAX_BYTES) {
        enum tilefile_status pst = prevalidate_dir_streaming(g, m, chunk_buf);
        if (pst != TILEFILE_OK)
            return pst;
    }

    if (gpt2_use_fast_le_load(g)) {
        /* Fast little-endian single-buffer single-pread() directory load (1 malloc, 1 pread, 1 CRC). */
        size_t dir_bytes = (size_t)dir_bytes64;
        g->dir_buf = sys_malloc(dir_bytes);
        if (g->dir_buf == NULL)
            return TILEFILE_NO_MEMORY;
        if (gpt2_read_source(g, g->dir_buf, dir_bytes, m->dir_off, &io_err, 0, "directory read failed") != 0)
            return open_read_status(&io_err);
        uint32_t crc = crc32_chunked(0u, g->dir_buf, dir_bytes);
        if (crc != m->dir_crc32)
            return TILEFILE_CORRUPT;

        g->first_keys = b > 0u ? (uint64_t *)(void *)g->dir_buf : NULL;
        g->block_offs = (uint64_t *)(void *)(g->dir_buf + (size_t)b * 8u);
        g->block_crcs = b > 0u ? (uint32_t *)(void *)(g->dir_buf + (size_t)(2u * b + 1u) * 8u) : NULL;

        for (uint64_t ei = 1u; ei < b; ei++) {
            if (g->first_keys[ei] < g->first_keys[ei - 1u])
                return TILEFILE_CORRUPT;
        }
        if (g->block_offs[0] != GPT2_HEADER_SIZE || g->block_offs[b] != m->pyr_off)
            return TILEFILE_CORRUPT;
        const uint64_t full_min = (uint64_t)for64_min_bytes(FOR64_SUPER);
        const uint64_t full_max = (uint64_t)for64_max_bytes(FOR64_SUPER);
        for (uint64_t sb_idx = 0u; sb_idx < b; sb_idx++) {
            uint64_t p_off = g->block_offs[sb_idx];
            uint64_t c_off = g->block_offs[sb_idx + 1u];
            if (c_off <= p_off || c_off > m->pyr_off)
                return TILEFILE_CORRUPT;
            uint64_t clen = c_off - p_off;
            if (sb_idx + 1u < b || (g->header.count % FOR64_SUPER) == 0u) {
                if (clen < full_min || clen > full_max)
                    return TILEFILE_CORRUPT;
            } else {
                size_t bn = (size_t)(g->header.count - sb_idx * FOR64_SUPER);
                if (clen < for64_min_bytes(bn) || clen > for64_max_bytes(bn))
                    return TILEFILE_CORRUPT;
            }
        }
        return TILEFILE_OK;
    }

    if (b > 0) {
        g->first_keys = sys_malloc((size_t)b * sizeof *g->first_keys);
        g->block_crcs = sys_malloc((size_t)b * sizeof *g->block_crcs);
    }
    g->block_offs = sys_malloc((size_t)(b + 1u) * sizeof *g->block_offs);
    if ((b > 0 && (g->first_keys == NULL || g->block_crcs == NULL)) || g->block_offs == NULL)
        return TILEFILE_NO_MEMORY;

    uint32_t crc = 0;
    uint64_t pos = m->dir_off;

    /* 1. first_keys[B] (8 bytes each), checking non-decreasing order inline. */
    uint64_t idx = 0;
    while (idx < b) {
        uint64_t rem = b - idx;
        size_t take_items = rem > (GPT2_STAGE_SIZE / 8u) ? (GPT2_STAGE_SIZE / 8u) : (size_t)rem;
        size_t bytes = take_items * 8u;
        if (gpt2_read_source(g, chunk_buf, bytes, pos, &io_err, 0, "directory read failed") != 0)
            return open_read_status(&io_err);
        crc = crc32_chunked(crc, chunk_buf, bytes);
        for (size_t i = 0; i < take_items; i++) {
            uint64_t fk = load_le64(chunk_buf + 8u * i);
            uint64_t ei = idx + (uint64_t)i;
            if (ei > 0u && fk < g->first_keys[ei - 1u])
                return TILEFILE_CORRUPT;
            g->first_keys[ei] = fk;
        }
        pos += (uint64_t)bytes;
        idx += (uint64_t)take_items;
    }

    /* 2. block_offs[B + 1] (8 bytes each), checking monotonicity and FOR-64 byte bounds inline. */
    idx = 0;
    uint64_t bo_count = b + 1u;
    while (idx < bo_count) {
        uint64_t rem = bo_count - idx;
        size_t take_items = rem > (GPT2_STAGE_SIZE / 8u) ? (GPT2_STAGE_SIZE / 8u) : (size_t)rem;
        size_t bytes = take_items * 8u;
        if (gpt2_read_source(g, chunk_buf, bytes, pos, &io_err, 0, "directory read failed") != 0)
            return open_read_status(&io_err);
        crc = crc32_chunked(crc, chunk_buf, bytes);
        for (size_t i = 0; i < take_items; i++) {
            uint64_t cur_off = load_le64(chunk_buf + 8u * i);
            uint64_t ei = idx + (uint64_t)i;
            if (ei == 0u) {
                if (cur_off != GPT2_HEADER_SIZE)
                    return TILEFILE_CORRUPT;
            } else {
                uint64_t p_off = g->block_offs[ei - 1u];
                if (cur_off <= p_off || cur_off > m->pyr_off)
                    return TILEFILE_CORRUPT;
                uint64_t sb_idx = ei - 1u;
                size_t bn = (size_t)(g->header.count - sb_idx * FOR64_SUPER < FOR64_SUPER
                                         ? g->header.count - sb_idx * FOR64_SUPER
                                         : FOR64_SUPER);
                uint64_t clen = cur_off - p_off;
                if (clen < for64_min_bytes(bn) || clen > for64_max_bytes(bn))
                    return TILEFILE_CORRUPT;
            }
            g->block_offs[ei] = cur_off;
        }
        pos += (uint64_t)bytes;
        idx += (uint64_t)take_items;
    }
    if (g->block_offs[b] != m->pyr_off)
        return TILEFILE_CORRUPT;

    /* 3. block_crcs[B] (4 bytes each) */
    idx = 0;
    while (idx < b) {
        uint64_t rem = b - idx;
        size_t take_items = rem > (GPT2_STAGE_SIZE / 4u) ? (GPT2_STAGE_SIZE / 4u) : (size_t)rem;
        size_t bytes = take_items * 4u;
        if (gpt2_read_source(g, chunk_buf, bytes, pos, &io_err, 0, "directory read failed") != 0)
            return open_read_status(&io_err);
        crc = crc32_chunked(crc, chunk_buf, bytes);
        for (size_t i = 0; i < take_items; i++)
            g->block_crcs[idx + i] = load_le32(chunk_buf + 4u * i);
        pos += (uint64_t)bytes;
        idx += (uint64_t)take_items;
    }

    if (crc != m->dir_crc32)
        return TILEFILE_CORRUPT;
    return TILEFILE_OK;
}

static int pidx_rec_basic_ok(const struct gpt2_file *g, const struct gpt2_hdr_meta *m, size_t idx,
                             uint64_t prev_tk, uint64_t tk, uint64_t foff, uint64_t pts, uint32_t clen)
{
    if (idx == 0u) {
        if (tk != 0u || pts != g->header.count)
            return 0;
    } else {
        if (tk <= prev_tk || (tk >> 53) != 0u)
            return 0;
        unsigned z = (unsigned)(tk >> 48);
        uint64_t prefix = tk & ((UINT64_C(1) << 48) - 1u);
        if (z > GEO_MAX_ZOOM || (z < 24u && (prefix >> (2u * z)) != 0u) ||
            pts < g->pyr_thresh || pts > g->header.count)
            return 0;
    }
    if (clen == 0u || clen > GPT2_MAX_PYR_BLOB || foff < m->pyr_off || foff >= m->dir_off ||
        clen > m->dir_off - foff)
        return 0;
    return 1;
}

static enum tilefile_status prevalidate_pidx_streaming(const struct gpt2_file *g, const struct gpt2_hdr_meta *m,
                                                       unsigned char *chunk_buf)
{
    uint64_t p = m->pidx_count;
    struct gpt2_error io_err = {0};
    uint32_t crc = 0;
    uint64_t pos = m->pidx_off;
    uint64_t idx = 0;
    uint64_t prev_tk = 0;
    uint64_t pyr_span = m->dir_off - m->pyr_off;
    uint64_t blob_sum = 0;
    while (idx < p) {
        uint64_t rem = p - idx;
        size_t take = rem > (GPT2_STAGE_SIZE / GPT2_PENTRY_WIRE_SIZE)
                          ? (GPT2_STAGE_SIZE / GPT2_PENTRY_WIRE_SIZE)
                          : (size_t)rem;
        size_t bytes = take * GPT2_PENTRY_WIRE_SIZE;
        if (gpt2_read_source(g, chunk_buf, bytes, pos, &io_err, 0, "pyramid index read failed") != 0)
            return open_read_status(&io_err);
        crc = crc32_chunked(crc, chunk_buf, bytes);
        for (size_t i = 0; i < take; i++) {
            const unsigned char *rec = chunk_buf + GPT2_PENTRY_WIRE_SIZE * i;
            uint64_t tk = load_le64(rec + 0);
            uint64_t foff = load_le64(rec + 8);
            uint64_t pts = load_le64(rec + 16);
            uint32_t clen = load_le32(rec + 24);
            if (!pidx_rec_basic_ok(g, m, (size_t)(idx + (uint64_t)i), prev_tk, tk, foff, pts, clen))
                return TILEFILE_CORRUPT;
            if ((uint64_t)clen > pyr_span - blob_sum)
                return TILEFILE_CORRUPT;
            blob_sum += (uint64_t)clen;
            prev_tk = tk;
        }
        pos += (uint64_t)bytes;
        idx += (uint64_t)take;
    }
    return crc == m->pidx_crc32 ? TILEFILE_OK : TILEFILE_CORRUPT;
}

static enum tilefile_status load_and_validate_pidx(struct gpt2_file *g, const struct gpt2_hdr_meta *m,
                                                   unsigned char *chunk_buf)
{
    uint64_t p = m->pidx_count;
    if (p == 0) {
        if (m->pidx_crc32 != 0u)
            return TILEFILE_CORRUPT;
        return TILEFILE_OK;
    }
    if (p > SIZE_MAX / sizeof *g->pidx)
        return TILEFILE_NO_MEMORY;

    /* Upfront multi-entry probe of pidx[0..min(P,8)] BEFORE allocating g->pidx (rejects zeroed
     * or root-only forged sparse-hole pidx bombs immediately without heap allocation). */
    struct gpt2_error io_err = {0};
    size_t probe_n = p < 8u ? (size_t)p : 8u;
    unsigned char probe_recs[8u * GPT2_PENTRY_WIRE_SIZE];
    if (gpt2_read_source(g, probe_recs, probe_n * GPT2_PENTRY_WIRE_SIZE, m->pidx_off, &io_err, 0,
                         "pyramid index read failed") != 0)
        return open_read_status(&io_err);
    uint64_t prev_tk = 0;
    for (size_t i = 0; i < probe_n; i++) {
        const unsigned char *rec = probe_recs + i * GPT2_PENTRY_WIRE_SIZE;
        uint64_t tk = load_le64(rec + 0);
        uint64_t foff = load_le64(rec + 8);
        uint64_t pts = load_le64(rec + 16);
        uint32_t clen = load_le32(rec + 24);
        if (!pidx_rec_basic_ok(g, m, i, prev_tk, tk, foff, pts, clen))
            return TILEFILE_CORRUPT;
        prev_tk = tk;
    }

    uint64_t pidx_bytes64 = p * GPT2_PENTRY_WIRE_SIZE;
    if (pidx_bytes64 > GPT2_SINGLE_PASS_MAX_BYTES) {
        enum tilefile_status pst = prevalidate_pidx_streaming(g, m, chunk_buf);
        if (pst != TILEFILE_OK)
            return pst;
    }

    g->pidx = sys_malloc((size_t)p * sizeof *g->pidx);
    if (g->pidx == NULL)
        return TILEFILE_NO_MEMORY;

    /* Single-pass load of pidx[0..p) while computing pidx_crc32. */
    uint32_t crc = 0;
    if (gpt2_use_fast_le_load(g)) {
        size_t pidx_bytes = (size_t)pidx_bytes64;
        if (gpt2_read_source(g, (unsigned char *)g->pidx, pidx_bytes, m->pidx_off, &io_err, 0,
                             "pyramid index read failed") != 0)
            return open_read_status(&io_err);
        crc = crc32_chunked(0u, (const unsigned char *)g->pidx, pidx_bytes);
    } else {
        uint64_t pos = m->pidx_off;
        uint64_t idx = 0;
        while (idx < p) {
            uint64_t rem = p - idx;
            size_t take_items = rem > (GPT2_STAGE_SIZE / GPT2_PENTRY_WIRE_SIZE)
                                    ? (GPT2_STAGE_SIZE / GPT2_PENTRY_WIRE_SIZE)
                                    : (size_t)rem;
            size_t bytes = take_items * GPT2_PENTRY_WIRE_SIZE;
            if (gpt2_read_source(g, chunk_buf, bytes, pos, &io_err, 0, "pyramid index read failed") != 0)
                return open_read_status(&io_err);
            crc = crc32_chunked(crc, chunk_buf, bytes);
            for (size_t i = 0; i < take_items; i++) {
                const unsigned char *rec = chunk_buf + GPT2_PENTRY_WIRE_SIZE * i;
                g->pidx[idx + i] = (struct gpt2_pentry){
                    .tile_key = load_le64(rec + 0),
                    .file_off = load_le64(rec + 8),
                    .tile_points = load_le64(rec + 16),
                    .comp_len = load_le32(rec + 24),
                    .crc32 = load_le32(rec + 28),
                };
            }
            pos += (uint64_t)bytes;
            idx += (uint64_t)take_items;
        }
    }
    if (crc != m->pidx_crc32)
        return TILEFILE_CORRUPT;

    /* Validate strictly ascending tile_keys, zoom ranges, bounds, zoom-descending contiguity, and
     * parent-child consistency. */
    size_t z_start[GEO_MAX_ZOOM + 1];
    size_t z_end[GEO_MAX_ZOOM + 1];
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++) {
        z_start[z] = 0;
        z_end[z] = 0;
    }

    uint64_t *child_sums = sys_calloc((size_t)p, sizeof *child_sums);
    if (child_sums == NULL)
        return TILEFILE_NO_MEMORY;

    enum tilefile_status st = TILEFILE_OK;
    unsigned prev_z = GEO_MAX_ZOOM + 1u;
    uint64_t prev_ul = 0u;
    size_t parent_cur = 0u;
    for (size_t i = 0; i < (size_t)p; i++) {
        const struct gpt2_pentry *e = &g->pidx[i];
        if (i > 0 && e->tile_key <= g->pidx[i - 1u].tile_key) {
            st = TILEFILE_CORRUPT;
            goto done;
        }
        if ((e->tile_key >> 53) != 0u) {
            st = TILEFILE_CORRUPT;
            goto done;
        }
        unsigned z = (unsigned)(e->tile_key >> 48);
        uint64_t prefix = e->tile_key & ((UINT64_C(1) << 48) - 1u);
        if (z > GEO_MAX_ZOOM) {
            st = TILEFILE_CORRUPT;
            goto done;
        }
        if (z < GEO_MAX_ZOOM && (prefix >> (2u * z)) != 0u) {
            st = TILEFILE_CORRUPT;
            goto done;
        }
        if (e->tile_points < m->pyr_thresh || e->tile_points > g->header.count) {
            st = TILEFILE_CORRUPT;
            goto done;
        }
        if (z != prev_z) {
            prev_z = z;
            prev_ul = 0u;
            parent_cur = z > 0u ? z_start[z - 1u] : 0u;
        }
        /* Cross-check tile_points against this tile's Morton interval in first_keys[] (zero I/O).
         * Within each zoom z, tiles are disjoint and sorted ascending, so bl >= prev_ul; galloping
         * from prev_ul keeps open-time validation O(P) cache-local instead of O(P log B). */
        {
            uint64_t low = z == 0u ? 0u : (prefix << (64u - 2u * z));
            uint64_t high = z == 0u ? UINT64_MAX : (low | (UINT64_MAX >> (2u * z)));
            uint64_t nb = g->block_count;
            uint64_t bl = prev_ul;
            if (bl < nb && g->first_keys[bl] < low) {
                uint64_t step = 1u;
                while (bl + step < nb && g->first_keys[bl + step] < low) {
                    bl += step;
                    step <<= 1;
                }
                uint64_t br = bl + step < nb ? bl + step : nb;
                bl++;
                while (bl < br) {
                    uint64_t mid = bl + (br - bl) / 2u;
                    if (g->first_keys[mid] < low)
                        bl = mid + 1u;
                    else
                        br = mid;
                }
            }
            uint64_t ul = bl;
            if (ul < nb && g->first_keys[ul] <= high) {
                uint64_t step = 1u;
                while (ul + step < nb && g->first_keys[ul + step] <= high) {
                    ul += step;
                    step <<= 1;
                }
                uint64_t ur = ul + step < nb ? ul + step : nb;
                ul++;
                while (ul < ur) {
                    uint64_t mid = ul + (ur - ul) / 2u;
                    if (g->first_keys[mid] <= high)
                        ul = mid + 1u;
                    else
                        ur = mid;
                }
            }
            prev_ul = ul;
            if (ul <= bl) {
                st = TILEFILE_CORRUPT; /* m == 0 => <= 4095 points < pyr_thresh */
                goto done;
            }
            uint64_t full_inside = ul - bl;
            uint64_t min_guaranteed = (full_inside - 1u) * FOR64_SUPER + 1u;
            uint64_t end_idx = ul < nb ? ul * FOR64_SUPER : g->header.count;
            uint64_t max_possible = (end_idx - bl * FOR64_SUPER) + (bl > 0u ? (FOR64_SUPER - 1u) : 0u);
            if (e->tile_points < min_guaranteed || e->tile_points > max_possible) {
                st = TILEFILE_CORRUPT;
                goto done;
            }
        }
        if (e->comp_len == 0u || e->comp_len > GPT2_MAX_PYR_BLOB) {
            st = TILEFILE_CORRUPT;
            goto done;
        }

        if (z_end[z] == z_start[z])
            z_start[z] = i;
        z_end[z] = i + 1u;

        if (z > 0u) {
            uint64_t parent_key = ((uint64_t)(z - 1u) << 48) | (prefix >> 2);
            size_t pz_end = z_end[z - 1u];
            while (parent_cur < pz_end && g->pidx[parent_cur].tile_key < parent_key)
                parent_cur++;
            if (parent_cur >= pz_end || g->pidx[parent_cur].tile_key != parent_key || parent_cur >= i ||
                e->tile_points > g->pidx[parent_cur].tile_points - child_sums[parent_cur]) {
                st = TILEFILE_CORRUPT;
                goto done;
            }
            child_sums[parent_cur] += e->tile_points;
        }
    }

    /* Root (z=0, prefix=0) must exist with tile_points == count whenever count >= pyr_thresh. */
    if (g->pidx[0].tile_key != 0u || g->pidx[0].tile_points != g->header.count) {
        st = TILEFILE_CORRUPT;
        goto done;
    }

    /* Check exact zoom-descending contiguity of pyramid blobs across [pyr_off, dir_off). */
    uint64_t cursor = m->pyr_off;
    for (unsigned z = GEO_MAX_ZOOM + 1u; z-- > 0;) {
        for (size_t i = z_start[z]; i < z_end[z]; i++) {
            const struct gpt2_pentry *e = &g->pidx[i];
            if (e->file_off != cursor || e->comp_len > m->dir_off - cursor) {
                st = TILEFILE_CORRUPT;
                goto done;
            }
            cursor += e->comp_len;
        }
    }
    if (cursor != m->dir_off)
        st = TILEFILE_CORRUPT;

done:
    free(child_sums);
    return st;
}

#ifdef GPSTILES_WASM
/* ---- Files on a server: the index page by page ---- */

static uint64_t pages_for(uint64_t n, const struct remote_table *t)
{
    return t->per_page == 0u ? 0u : (n + t->per_page - 1u) / t->per_page;
}

/* No code in the file is larger than the one of its box's corner. */
static uint64_t largest_code(const struct gpt2_file *g)
{
    return geo_code(g->header.max_x, g->header.max_y);
}

/* The tables of a file with a sidecar are as large as ever, but nothing in them is real yet. Of the first keys there are
 * estimates that lie between the starts of the pages around them. */
static enum tilefile_status remote_tables(struct gpt2_file *g)
{
    const struct remote_table *dir = &g->remote->dir, *tiles = &g->remote->tiles;
    const uint64_t nb = g->block_count, np = g->pidx_count;
    if (nb >= SIZE_MAX / sizeof *g->first_keys || np >= SIZE_MAX / sizeof *g->pidx)
        return TILEFILE_NO_MEMORY;
    if (dir->pages != pages_for(nb, dir) || tiles->pages != pages_for(np, tiles) || (nb > 0u && dir->pages == 0u) ||
        (np > 0u && tiles->pages == 0u))
        return TILEFILE_CORRUPT;
    g->first_keys = sys_malloc((size_t)(nb + 1u) * sizeof *g->first_keys);
    g->block_offs = sys_calloc((size_t)(nb + 1u), sizeof *g->block_offs);
    g->block_crcs = sys_calloc((size_t)(nb + 1u), sizeof *g->block_crcs);
    g->pidx = sys_calloc((size_t)(np + 1u), sizeof *g->pidx);
    if (g->first_keys == NULL || g->block_offs == NULL || g->block_crcs == NULL || g->pidx == NULL)
        return TILEFILE_NO_MEMORY;
    g->block_offs[nb] = g->pyr_off;
    for (uint32_t p = 0u; p < dir->pages; p++) {
        const uint64_t at = (uint64_t)p * dir->per_page, n = nb - at < dir->per_page ? nb - at : dir->per_page;
        const uint64_t from = remote_page_start(dir, p);
        const uint64_t to = p + 1u < dir->pages ? remote_page_start(dir, p + 1u) : largest_code(g);
        if (to < from)
            return TILEFILE_CORRUPT;
        for (uint64_t i = 0u; i < n; i++)
            g->first_keys[at + i] = from + (to - from) / n * i;
    }
    for (uint32_t p = 0u; p < tiles->pages; p++) {
        if (p == 0u ? remote_page_start(tiles, 0u) != 0u : remote_page_start(tiles, p) <= remote_page_start(tiles, p - 1u))
            return TILEFILE_CORRUPT;
    }
    return TILEFILE_OK;
}

static void remote_fingerprint(const struct gpt2_file *g, uint64_t *fp1, uint64_t *fp2)
{
    if (fp1 != NULL)
        *fp1 = g->remote->fp1;
    if (fp2 != NULL)
        *fp2 = g->remote->fp2;
}

/* What the directory says of the blocks in this page is real: the page is here, or comes in now. */
static int dir_page_known(const struct gpt2_file *g, uint32_t page)
{
    const struct remote_table *t = &g->remote->dir;
    if (t->pages == 0u || t->here[page])
        return 1;
    const unsigned char *keys = remote_page(g->remote, t, page);
    if (keys == NULL)
        return 0;
    const unsigned char *offs = keys + 8u * (size_t)t->per_page, *crcs = offs + 8u * ((size_t)t->per_page + 1u);
    const uint64_t at = (uint64_t)page * t->per_page, nb = g->block_count;
    const size_t n = nb - at < t->per_page ? (size_t)(nb - at) : t->per_page;
    const int last = page + 1u == t->pages;
    const uint64_t end = load_le64(offs + 8u * n);
    int fits = load_le64(keys) == remote_page_start(t, page) &&
               (page != 0u || load_le64(offs) == GPT2_HEADER_SIZE) && (last ? end == g->pyr_off : end < g->pyr_off) &&
               load_le64(keys + 8u * (n - 1u)) <= (last ? largest_code(g) : remote_page_start(t, page + 1u));
    for (size_t i = 0u; fits && i < n; i++) {
        const uint64_t len = load_le64(offs + 8u * (i + 1u)) - load_le64(offs + 8u * i); /* too large if it ends before it begins */
        const size_t bn = last && i + 1u == n ? (size_t)(g->header.count - (nb - 1u) * FOR64_SUPER) : FOR64_SUPER;
        fits = len >= for64_min_bytes(bn) && len <= for64_max_bytes(bn) &&
               (i == 0u || load_le64(keys + 8u * i) >= load_le64(keys + 8u * (i - 1u)));
    }
    /* Where a neighbour is here, both say the same of the place where they meet. */
    if (!fits || (page > 0u && t->here[page - 1u] && g->block_offs[at] != load_le64(offs)) ||
        (!last && t->here[page + 1u] && g->block_offs[at + n] != end)) {
        remote_bad_page(g->remote, t, page);
        return 0;
    }
    for (size_t i = 0u; i < n; i++) {
        g->first_keys[at + i] = load_le64(keys + 8u * i);
        g->block_offs[at + i] = load_le64(offs + 8u * i);
        g->block_crcs[at + i] = load_le32(crcs + 4u * i);
    }
    g->block_offs[at + n] = end;
    t->here[page] = 1u;
    return 1;
}

/* The tiles' pixels lie in the file from the last zoom to the first, those of one zoom in the index's order, and without gaps. So
 * entry i-1 says where the ones of entry i begin, or, if a new zoom starts with it, before which place they end. */
static int blob_in_order(const struct gpt2_file *g, size_t i)
{
    const struct gpt2_pentry *a = &g->pidx[i - 1u], *b = &g->pidx[i];
    return a->tile_key >> 48 == b->tile_key >> 48 ? b->file_off == a->file_off + a->comp_len : b->file_off + b->comp_len <= a->file_off;
}

/* Narrows a search for a tile in the pyramid's index down to the one page that can have it. 0: the page isn't here. */
static int remote_tile_page(const struct gpt2_file *g, uint64_t tile_key, size_t *lo, size_t *hi)
{
    if (!ON_SERVER(g) || g->remote->tiles.pages == 0u)
        return 1;
    const struct remote_table *t = &g->remote->tiles;
    const uint32_t page = remote_find(t, 0u, t->pages, tile_key);
    *lo = (size_t)page * t->per_page;
    *hi = *hi - *lo < t->per_page ? *hi : *lo + t->per_page;
    if (t->here[page])
        return 1;
    const unsigned char *p = remote_page(g->remote, t, page);
    if (p == NULL)
        return 0;
    const struct gpt2_hdr_meta m = {.pyr_off = g->pyr_off, .dir_off = g->dir_off};
    int fits = load_le64(p) == remote_page_start(t, page) &&
               (page + 1u == t->pages || load_le64(p + 32u * (*hi - *lo - 1u)) < remote_page_start(t, page + 1u));
    for (size_t i = *lo; fits && i < *hi; i++) {
        const unsigned char *rec = p + 32u * (i - *lo);
        const uint64_t before = i == *lo ? (i == 0u ? 0u : load_le64(rec) - 1u) : g->pidx[i - 1u].tile_key;
        g->pidx[i] = (struct gpt2_pentry){.tile_key = load_le64(rec), .file_off = load_le64(rec + 8), .tile_points = load_le64(rec + 16),
                                          .comp_len = load_le32(rec + 24), .crc32 = load_le32(rec + 28)};
        const struct gpt2_pentry *e = &g->pidx[i];
        fits = pidx_rec_basic_ok(g, &m, i, before, e->tile_key, e->file_off, e->tile_points, e->comp_len) &&
               (i == 0u ? e->file_off + e->comp_len == g->dir_off : (i == *lo && !t->here[page - 1u]) || blob_in_order(g, i));
    }
    if (!fits || (page + 1u < t->pages && t->here[page + 1u] && !blob_in_order(g, *hi))) {
        remote_bad_page(g->remote, t, page);
        return 0;
    }
    t->here[page] = 1u;
    return 1;
}

/* A search for `key` among the first keys of the blocks first..last needs the real ones of a single page: of the last that
 * starts at `key` or before. The estimates in all others lie on the right side of `key`. */
static void need_first_keys(const struct gpt2_file *g, uint64_t first, uint64_t last, uint64_t key)
{
    if (!ON_SERVER(g) || g->remote->dir.pages == 0u)
        return;
    const struct remote_table *t = &g->remote->dir;
    const uint32_t page = remote_find(t, 0u, t->pages, key);
    if (page >= first / t->per_page && page <= last / t->per_page && remote_page_start(t, page) <= key)
        (void)dir_page_known(g, page);
}

/* The directory's entries of the blocks with the codes low..high aren't all here. If there are more of them than a sparse tile
 * can have, none are asked for: they aren't needed then, and a file that lacks the dense tile is found out without them. */
static int tile_ends_absent(const struct gpt2_file *g, uint64_t low, uint64_t high)
{
    if (!ON_SERVER(g) || g->remote->dir.pages == 0u)
        return 0;
    const struct remote_table *t = &g->remote->dir;
    const uint32_t a = low == 0u ? 0u : remote_find(t, 0u, t->pages, low - 1u), b = remote_find(t, 0u, t->pages, high);
    const uint64_t most = (g->pyr_thresh - 2u) / FOR64_SUPER + 2u;
    int absent = 0;
    for (uint32_t page = a; page <= b && b - a <= 1u + most / t->per_page; page++)
        absent |= !dir_page_known(g, page);
    return absent;
}

static int block_absent(const struct gpt2_file *g, uint64_t b)
{
    if (!ON_SERVER(g))
        return 0;
    if (g->remote->dir.pages != 0u && !dir_page_known(g, (uint32_t)(b / g->remote->dir.per_page)))
        return 1;
    return !remote_have(g->remote, g->fd, g->block_offs[b], g->block_offs[b + 1u] - g->block_offs[b], 1);
}

/* The bytes of the blocks first..last, whose directory entries are real, aren't all here. */
static int blocks_absent(const struct gpt2_file *g, uint64_t first, uint64_t last)
{
    return ON_SERVER(g) &&
           !remote_have(g->remote, g->fd, g->block_offs[first], g->block_offs[last + 1u] - g->block_offs[first], 1);
}

static int blob_absent(const struct gpt2_file *g, const struct gpt2_pentry *pe)
{
    return ON_SERVER(g) && !remote_have(g->remote, g->fd, pe->file_off, pe->comp_len, 1);
}

/* Without a sidecar all of a file's index is read when it is opened: what lies between the pyramid and the time index's lines, and
 * the tables at its end. Asks for both at once: else each 64 KiB of them would take a round trip. */
static int index_absent(const struct gpt2_file *g, const struct gpt2_hdr_meta *m)
{
    if (!ON_SERVER(g) || g->remote->head != NULL)
        return 0;
    const int timed = (m->flags & GPT2_FLAG_WM_TIME) != 0u;
    const uint64_t end = m->pidx_off + m->pidx_count * GPT2_PENTRY_WIRE_SIZE;
    const uint64_t tables = timed ? wm_tables_bytes(g->header.count, m->wm_bits) : 0u;
    const int first = remote_have(g->remote, g->fd, m->dir_off, end - m->dir_off, 1);
    const int head = !timed || remote_have(g->remote, g->fd, m->before_wm, m->wm_off + WM_HEADER_SIZE - m->before_wm, 1);
    const int last = tables == 0u || remote_have(g->remote, g->fd, g->file_size - tables, tables, 1);
    return !first || !head || !last;
}

/* Without a sidecar there is one CRC-32 for each part of the index, so all of a part that turns out wrong has to come again. Not
 * if something was noted since `before`: then it isn't all here yet, or it is known what is wrong. */
static void index_wrong(const struct remote_index *ix, int fd, enum tilefile_status st, uint64_t before, uint64_t from, uint64_t to)
{
    if (ix != NULL && ix->head == NULL && st == TILEFILE_CORRUPT && remote_noted() == before)
        remote_wrong(fd, from, to - from);
}

static void time_index_wrong(const struct gpt2_file *g, const struct gpt2_hdr_meta *m, enum tilefile_status st, uint64_t before)
{
    if (!ON_SERVER(g) || HAS_SIDECAR(g) || st != TILEFILE_CORRUPT || remote_noted() != before)
        return;
    const uint64_t tables = wm_tables_bytes(g->header.count, m->wm_bits);
    remote_wrong(g->fd, m->wm_off, WM_HEADER_SIZE); /* the two have one CRC-32 */
    remote_wrong(g->fd, g->file_size - tables, tables);
}

static enum tilefile_status header_state(const unsigned char head[GPT2_HEADER_SIZE])
{
    static const unsigned char ZERO[4];
    const uint32_t crc = crc32_chunked(crc32_chunked(crc32_chunked(0u, head, 16u), ZERO, 4u), head + 20, GPT2_HEADER_SIZE - 20u);
    return crc == load_le32(head + 16) ? TILEFILE_OK : TILEFILE_CORRUPT;
}
#else
#define index_absent(g, m) 0
#define index_wrong(ix, fd, st, before, from, to) ((void)0)
#define time_index_wrong(g, m, st, before) ((void)0)
#endif

/* Between two parts of the file lie zeros up to a multiple of 64. */
static SELDOM enum tilefile_status check_padding(const struct gpt2_file *g, uint64_t from, uint64_t to)
{
    unsigned char pad[64] = {0};
    struct gpt2_error err = {0};
    if (to != from && gpt2_read_source(g, pad, (size_t)(to - from), from, &err, 0, "padding read failed") != 0)
        return open_read_status(&err);
    for (size_t i = 0u; i < sizeof pad; i++) {
        if (pad[i] != 0u)
            return TILEFILE_CORRUPT;
    }
    return TILEFILE_OK;
}

static uint64_t bucket_points(const struct time_order *t, uint32_t bucket)
{
    return t->ends[bucket] - (bucket > 0u ? t->ends[bucket - 1u] : 0u);
}

/* Loads what the section says about its blocks. At its end lie their directory and the points up to each bucket; both have one
 * CRC-32. The memory it takes is known to be no more than for the blocks by place and the time index's largest number of buckets.
 * That all of it lies in the section shows at the end: the blocks go from its beginning to the directory, and none is too short. */
static APART SELDOM enum tilefile_status load_time_order(struct gpt2_file *g, const struct gpt2_section *s)
{
    struct time_order *t = &g->times;
    const uint32_t buckets = wm_get_params(g->wm)->max_bucket + 1u;
    const size_t ends_bytes = (size_t)buckets * 8u;
    const uint64_t ends_at = s->off + s->size - ends_bytes;
    struct gpt2_error err = {0};
    if (s->size < ends_bytes)
        return TILEFILE_CORRUPT;
    t->ends = sys_malloc(ends_bytes);
    t->blocks_at = sys_malloc(ends_bytes + 8u + (wm_get_params(g->wm)->seconds ? ends_bytes : 0u));
    if (t->ends == NULL || t->blocks_at == NULL)
        return TILEFILE_NO_MEMORY;
    const unsigned char *raw = (const unsigned char *)t->ends;
    if (gpt2_read_source(g, (unsigned char *)t->ends, ends_bytes, ends_at, &err, 0, "time order read failed") != 0)
        return open_read_status(&err);
    uint64_t blocks = 0u, sum = 0u;
    for (uint32_t k = 0u; k < buckets; k++) {
        const uint64_t points = load_le64(raw + 8u * (size_t)k) - sum; /* far too many if the number goes down */
        if (points > g->header.count - sum)
            return TILEFILE_CORRUPT;
        t->blocks_at[k] = blocks;
        blocks += blocks_for(points);
        sum += points;
    }
    t->blocks_at[buckets] = blocks;
    const uint64_t dir_bytes = blocks * 20u + 8u, blocks_end = ends_at - dir_bytes;
    if (sum != g->header.count || dir_bytes > s->size - ends_bytes)
        return TILEFILE_CORRUPT;
    if (dir_bytes > SIZE_MAX || (t->first_keys = sys_malloc((size_t)dir_bytes)) == NULL)
        return TILEFILE_NO_MEMORY;
    unsigned char *dir = (unsigned char *)t->first_keys;
    if (gpt2_read_source(g, dir, (size_t)dir_bytes, blocks_end, &err, 0, "time order read failed") != 0)
        return open_read_status(&err);
    if (crc32_chunked(crc32_chunked(0u, dir, (size_t)dir_bytes), raw, ends_bytes) != s->crc32)
        return TILEFILE_CORRUPT;

    t->offs = t->first_keys + blocks;
    t->crcs = (uint32_t *)(void *)(t->offs + blocks + 1u);
    for (uint64_t i = 0u; i < 2u * blocks + 1u; i++)
        t->first_keys[i] = load_le64(dir + 8u * (size_t)i); /* in place: changes nothing on a little-endian machine */
    for (uint64_t i = 0u; i < blocks; i++)
        t->crcs[i] = load_le32(dir + 8u * (2u * (size_t)blocks + 1u) + 4u * (size_t)i);
    if (t->offs[0] != s->off || t->offs[blocks] != blocks_end)
        return TILEFILE_CORRUPT;
    sum = 0u;
    for (uint32_t k = 0u; k < buckets; k++) {
        uint64_t points = (t->ends[k] = load_le64(raw + 8u * (size_t)k)) - sum;
        sum += points;
        for (uint64_t i = t->blocks_at[k]; i < t->blocks_at[k + 1u]; i++) {
            const size_t n = points < FOR64_SUPER ? (size_t)points : FOR64_SUPER;
            const uint64_t len = t->offs[i + 1u] - t->offs[i]; /* far too large if it ends before it begins */
            if (len < for64_min_bytes(n) || len > for64_max_bytes(n) || (i > t->blocks_at[k] && t->first_keys[i] < t->first_keys[i - 1u]))
                return TILEFILE_CORRUPT;
            points -= n;
        }
    }
    t->buckets = buckets;
    if (wm_get_params(g->wm)->seconds) {
        t->seconds_at = t->blocks_at + buckets + 1u;
        const uint32_t all = UINT32_C(1) << wm_get_params(g->wm)->wm_bits;
        sum = 0u;
        for (uint32_t i = 0u, k = 0u; i < all; i++) { /* k: the bits of i from the last to the first */
            if (k < buckets) {
                t->seconds_at[k] = sum;
                sum += bucket_points(t, k);
            }
            uint32_t bit = all / 2u;
            for (; (k & bit) != 0u; bit /= 2u)
                k ^= bit;
            k ^= bit;
        }
    }
    return TILEFILE_OK;
}

/* The points' values: which columns there are, and where their blocks lie. */
static APART SELDOM enum tilefile_status load_values(struct gpt2_file *g, const struct gpt2_section *s)
{
    struct values *const vs = &g->values;
    const size_t first = s->size < 8192u ? (size_t)s->size : 8192u; /* few lists are longer: from a server they come in one go */
    struct gpt2_error err = {0};
    if (first < COLUMNS_HEAD)
        return TILEFILE_CORRUPT;
    unsigned char *list = sys_malloc(first), *all = NULL;
    size_t size = 0u;
    enum tilefile_status st = list != NULL ? TILEFILE_CORRUPT : TILEFILE_NO_MEMORY;
    if (list == NULL)
        return st;
    if (gpt2_read_source(g, list, first, s->off, &err, 0, "the values' columns can't be read") != 0)
        st = open_read_status(&err);
    else if ((size = columns_size(list)) == 0u || size > s->size)
        remote_wrong(g->fd, s->off, first);
    else if ((all = sys_realloc(list, size)) == NULL)
        st = TILEFILE_NO_MEMORY;
    list = all != NULL ? all : list;
    if (all == NULL)
        ; /* that's it */
    else if (size > first && gpt2_read_source(g, list + first, size - first, s->off + first, &err, 0, "the values' columns can't be read") != 0)
        st = open_read_status(&err);
    else if (wm_seconds_crc(crc32_chunked(0u, list + 4, size - 4u), s->crc32, 0u) != load_le32(list))
        remote_wrong(g->fd, s->off, size);
    else
        st = columns_decode(list, size, 1, &vs->columns) == -2 ? TILEFILE_NO_MEMORY : vs->columns.n != 0u ? TILEFILE_OK : TILEFILE_CORRUPT;
    if (st != TILEFILE_OK) {
        free(list);
        return st;
    }
    vs->columns.bytes = list;
    vs->crc = s->crc32;
    vs->blocks[0] = g->block_count;
    vs->blocks[1] = g->times.buckets != 0u ? g->times.blocks_at[g->times.buckets] : 0u;
    vs->pages = s->off + size;
    vs->end = s->off + s->size;
    const uint64_t pages = values_pages(vs->blocks[0], vs->columns.n) + values_pages(vs->blocks[1], vs->columns.n);
    if (pages > (s->size - size) / VALUES_PAGE)
        return TILEFILE_CORRUPT;
    vs->data = vs->pages + pages * VALUES_PAGE;
    return columns_sums_fit(&vs->columns, g->header.count) ? TILEFILE_OK : TILEFILE_CORRUPT;
}

/* The points name by name: whose names these are, and where the blocks lie. */
static SELDOM enum tilefile_status load_tracks(struct gpt2_file *g, const struct gpt2_section *s)
{
    struct values *const vs = &g->tracks;
    const struct columns *const cs = &g->values.columns;
    const struct wm_params *const p = wm_get_params(g->wm);
    const int64_t first = g->has_epoch_slot ? g->t_data_min : p->t_epoch;
    struct gpt2_error err = {0};
    unsigned char head[TRACKS_HEAD];
    if (s->size < sizeof head)
        return TILEFILE_CORRUPT;
    if (gpt2_read_source(g, head, sizeof head, s->off, &err, 0, "the tracks can't be read") != 0)
        return open_read_status(&err);
    const uint32_t who = load_le32(head + 4);
    if (wm_seconds_crc((uint32_t)crc32(0u, head + 4, sizeof head - 4u), s->crc32, 0u) != load_le32(head) || who >= cs->n || !cs->c[who].category || load_le64(head + 8) != 0u ||
        (uint64_t)p->t_max - (uint64_t)first > TRACKS_LONGEST)
        return TILEFILE_CORRUPT;
    tracks_columns(cs, who, first, p->t_max, &vs->columns);
    g->track_names = who;
    vs->crc = s->crc32;
    vs->own = tracks_pages(cs->c[who].names);
    vs->blocks[0] = g->block_count;
    vs->pages = s->off + sizeof head + vs->own * VALUES_PAGE;
    vs->end = s->off + s->size;
    const uint64_t pages = values_pages(vs->blocks[0], vs->columns.n);
    if (vs->own + pages > (s->size - sizeof head) / VALUES_PAGE)
        return TILEFILE_CORRUPT;
    vs->data = vs->pages + pages * VALUES_PAGE;
    return TILEFILE_OK;
}

static SELDOM enum tilefile_status gpt2_open_common(int fd, const unsigned char *buf, uint64_t file_size,
                                             struct gpt2_file **out, struct build_header *header_out)
{
    *out = NULL;
    if (file_size < GPT2_HEADER_SIZE) {
        unsigned char probe[16];
        size_t have = (size_t)file_size;
        if (have >= 8u) {
            if (buf != NULL) {
                memcpy(probe, buf, have < 16u ? have : 16u);
            } else {
                int eof = 0, sys_err = 0;
                if (pread_exact_fd(fd, probe, have < 16u ? have : 16u, 0, file_size, &eof, &sys_err) != 0) {
                    if (eof)
                        return TILEFILE_CORRUPT;
                    errno = sys_err != 0 ? sys_err : EIO;
                    return TILEFILE_OPEN_ERROR;
                }
            }
            if (memcmp(probe, GPT2_MAGIC, 8) != 0)
                return TILEFILE_NOT_GPT;
            if (have >= 12u) {
                uint32_t ver = load_le32(probe + 8);
                if (ver == 0u)
                    return TILEFILE_UNFINISHED;
                if (ver != GPT2_VERSION)
                    return TILEFILE_BAD_VERSION;
            }
            return TILEFILE_CUT_SHORT;
        }
        return TILEFILE_NOT_GPT;
    }

    struct remote_index *const remote = buf == NULL ? remote_index_of(fd) : NULL;
    const int has_sidecar = remote != NULL && remote->head != NULL;
    const uint64_t noted_before = remote_noted();
    unsigned char hbuf[GPT2_HEADER_SIZE];
    if (buf != NULL) {
        memcpy(hbuf, buf, GPT2_HEADER_SIZE);
    } else if (has_sidecar) {
        memcpy(hbuf, remote->head, GPT2_HEADER_SIZE);
    } else {
        int eof = 0, sys_err = 0;
        if (pread_exact_fd(fd, hbuf, GPT2_HEADER_SIZE, 0, file_size, &eof, &sys_err) != 0) {
            if (eof)
                return TILEFILE_CORRUPT;
            errno = sys_err != 0 ? sys_err : EIO;
            return TILEFILE_OPEN_ERROR;
        }
    }

    struct build_header hdr;
    struct gpt2_hdr_meta meta;
    enum tilefile_status st = decode_gpt2_header(hbuf, file_size, &hdr, &meta);
    if (st != TILEFILE_OK) {
        index_wrong(remote, fd, header_state(hbuf), noted_before, 0u, GPT2_HEADER_SIZE);
        return st;
    }

    struct gpt2_file *g = sys_calloc(1, sizeof *g);
    if (g == NULL)
        return TILEFILE_NO_MEMORY;
    g->fd = fd;
    g->buf = buf;
    g->file_size = file_size;
    g->header = hdr;
    g->pyr_thresh = meta.pyr_thresh;
    g->block_count = meta.block_count;
    g->pidx_count = meta.pidx_count;
    g->pyr_off = meta.pyr_off;
    g->dir_off = meta.dir_off;
    atomic_store_explicit(&g->dataset_id, blkcache_next_dataset_id(), memory_order_relaxed);
    memcpy(g->open_hdr, hbuf, GPT2_HEADER_SIZE);
    SET_REMOTE(g, remote);

    unsigned char *chunk_buf = NULL;
    int need_stage = !gpt2_use_fast_le_load(g) ||
                     (meta.block_count * 20u + 8u > GPT2_SINGLE_PASS_MAX_BYTES) ||
                     (meta.pidx_count * GPT2_PENTRY_WIRE_SIZE > GPT2_SINGLE_PASS_MAX_BYTES);
    if (need_stage) {
        chunk_buf = sys_malloc(GPT2_STAGE_SIZE);
        if (chunk_buf == NULL) {
            g->fd = -1;
            gpt2_close(g);
            return TILEFILE_NO_MEMORY;
        }
    }

    st = index_absent(g, &meta) ? TILEFILE_OPEN_ERROR : has_sidecar ? remote_tables(g) : load_and_validate_dir(g, &meta, chunk_buf);
    index_wrong(remote, fd, st, noted_before, meta.dir_off, meta.pidx_off);
    if (st == TILEFILE_OK && !has_sidecar) {
        st = load_and_validate_pidx(g, &meta, chunk_buf);
        index_wrong(remote, fd, st, noted_before, meta.pidx_off, meta.pidx_off + meta.pidx_count * GPT2_PENTRY_WIRE_SIZE);
    }
    free(chunk_buf);

    uint64_t at = meta.pidx_off + meta.pidx_count * GPT2_PENTRY_WIRE_SIZE;
    for (size_t i = 0u; st == TILEFILE_OK && i < GPT2_SECTIONS && meta.sections[i].size != 0u; i++) {
        if (!ON_SERVER(g))
            st = check_padding(g, at, meta.sections[i].off);
        at = meta.sections[i].off + meta.sections[i].size;
    }
    if (st == TILEFILE_OK && (meta.flags & GPT2_FLAG_WM_TIME) != 0u) {
        if (!has_sidecar) {
            st = check_padding(g, at, meta.wm_off);
            index_wrong(remote, fd, st, noted_before, at, meta.wm_off);
        }
        if (st == TILEFILE_OK) {
            st = wm_open(fd, buf, file_size, hdr.count, meta.wm_off, meta.wm_bytes, (int64_t)meta.t_epoch_bits,
                         meta.t_step, meta.wm_bits, meta.wm_crc32, &g->wm);
            time_index_wrong(g, &meta, st, noted_before);
            const struct gpt2_section none = {{0}, 0u, 0u, 0u}, *seconds = find_section(&meta, GPT2_SECONDS);
            seconds = seconds != NULL ? seconds : &none;
            if (st == TILEFILE_OK && (meta.flags & GPT2_FLAG_SECONDS) != 0u)
                wm_set_seconds(g->wm, seconds->off, seconds->crc32);
            if (st == TILEFILE_OK && (meta.flags & GPT2_FLAG_EPOCH_SLOT) != 0u) {
                const struct wm_params *wp = wm_get_params(g->wm);
                struct wm_params want;
                if (wp == NULL || meta.t_data_min > wp->t_max ||
                    ((meta.flags & GPT2_FLAG_LOCAL_WM_BASE) != 0u &&
                     (gpt2_slot_wm_params(meta.grid_anchor, meta.t_step, meta.slot_index, meta.t_data_min, wp->t_max, &want) != 0 ||
                      want.t_epoch != wp->t_epoch || want.wm_bits != wp->wm_bits))) {
                    st = TILEFILE_CORRUPT; /* a time index that starts anywhere else would break histograms */
                } else {
                    /* Verify claimed min_bucket via 2 O(log U) WM rank queries so tampered t_data_min
                     * can never silently prune real earlier points during serving or WASM queries.
                     * (A sidecar was made from a file that was verified: tools/site.py.) */
                    uint16_t min_bkt = (uint16_t)((uint64_t)(meta.t_data_min - wp->t_epoch) / wp->t_step);
                    struct wm_cursor *wc = wm_cursor_new(g->wm);
                    if (wc == NULL) {
                        st = TILEFILE_NO_MEMORY;
                    } else {
                        uint64_t below = 0u, at_min = has_sidecar ? 1u : 0u;
                        int rc1 = (min_bkt > 0u && !has_sidecar) ? wm_range_count(wc, 0u, hdr.count, 0u, (uint16_t)(min_bkt - 1u), &below) : 0;
                        int rc2 = has_sidecar ? 0 : (rc1 == 0) ? wm_range_count(wc, 0u, hdr.count, min_bkt, min_bkt, &at_min) : -1;
                        if (rc1 != 0 || rc2 != 0) {
                            enum wm_err we = wm_cursor_error(wc);
                            st = we == WM_E_NOMEM ? TILEFILE_NO_MEMORY : we == WM_E_IO ? TILEFILE_OPEN_ERROR : TILEFILE_CORRUPT;
                        } else if ((below != 0u || at_min == 0u) && remote_noted() == noted_before) {
                            st = TILEFILE_CORRUPT; /* (while something is made up there is no verdict) */
                        } else {
                            g->has_epoch_slot = 1;
                            g->grid_anchor = meta.grid_anchor;
                            g->slot_index = meta.slot_index;
                            g->t_data_min = meta.t_data_min;
                            wm_set_first(g->wm, meta.t_data_min);
                        }
                        wm_cursor_free(wc);
                    }
                }
            }
        }
    }

    const struct gpt2_section *times = find_section(&meta, GPT2_TIME_ORDER);
    if (st == TILEFILE_OK && times != NULL && !ON_SERVER(g)) /* of a file on a server, the blocks by place answer everything */
        st = load_time_order(g, times);
    const struct gpt2_section *values = find_section(&meta, GPT2_VALUES);
    if (st == TILEFILE_OK && values != NULL)
        st = load_values(g, values);
    const struct gpt2_section *tracks = find_section(&meta, GPT2_TRACKS);
    if (st == TILEFILE_OK && tracks != NULL && !ON_SERVER(g))
        st = load_tracks(g, tracks);

    if (st == TILEFILE_OK && g->block_count > 0u) {
        size_t words = (size_t)((g->block_count + 31u) / 32u);
        g->sb_verified = sys_calloc(words, sizeof *g->sb_verified);
        if (g->sb_verified == NULL)
            st = TILEFILE_NO_MEMORY;
    }
    if (st == TILEFILE_OK && g->pidx_count > 0u) {
        size_t words = (size_t)((g->pidx_count + 31u) / 32u);
        g->pidx_verified = sys_calloc(words, sizeof *g->pidx_verified);
        g->pidx_cuts_verified = sys_calloc(words, sizeof *g->pidx_cuts_verified);
        if (g->pidx_verified == NULL || g->pidx_cuts_verified == NULL)
            st = TILEFILE_NO_MEMORY;
    }

    if (st != TILEFILE_OK) {
        g->fd = -1; /* caller still owns fd on failure */
        gpt2_close(g);
        return st;
    }
    if (header_out != NULL)
        *header_out = hdr;
    *out = g;
    return TILEFILE_OK;
}

enum tilefile_status gpt2_open_fd(int fd, uint64_t file_size, struct gpt2_file **out,
                                  struct build_header *header_out)
{
    return gpt2_open_common(fd, NULL, file_size, out, header_out);
}

enum tilefile_status gpt2_open_buf(const unsigned char *data, size_t size, struct gpt2_file **out,
                                   struct build_header *header_out)
{
    return gpt2_open_common(-1, data, (uint64_t)size, out, header_out);
}

void gpt2_drop_time_order(struct gpt2_file *g)
{
    free(g->times.ends);
    free(g->times.blocks_at);
    free(g->times.first_keys);
    g->times = (struct time_order){0};
    g->values.blocks[1] = 0u;
}

void gpt2_use_seconds(struct gpt2_file *g, int use)
{
    if (g->wm != NULL)
        wm_use_seconds(g->wm, use && (load_le32(g->open_hdr + 20) & GPT2_FLAG_SECONDS) != 0u);
}

SELDOM void gpt2_close(struct gpt2_file *g)
{
    if (g == NULL)
        return;
    if (g->cache != NULL) {
        blkcache_purge(g->cache, atomic_load_explicit(&g->dataset_id, memory_order_acquire));
        if (g->wm != NULL)
            wm_set_cache(g->wm, NULL, 0u);
    }
    wm_close(g->wm);
    if (g->fd >= 0)
        sys_close(g->fd);
    if (g->dir_buf != NULL) {
        free(g->dir_buf);
    } else {
        free(g->first_keys);
        free(g->block_offs);
        free(g->block_crcs);
    }
    free(g->pidx);
    gpt2_drop_time_order(g);
    columns_free(&g->values.columns);
    free(g->sb_verified);
    free(g->pidx_verified);
    free(g->pidx_cuts_verified);
    free(g);
}

uint64_t gpt2_block_first_key(const struct gpt2_file *g, uint64_t block)
{
    return g->first_keys[block];
}

uint64_t gpt2_block_count(const struct gpt2_file *g)
{
    return g != NULL ? g->block_count : 0u;
}

uint64_t gpt2_pyr_count(const struct gpt2_file *g)
{
    return g != NULL ? g->pidx_count : 0u;
}

uint64_t gpt2_pyr_thresh(const struct gpt2_file *g)
{
    return g != NULL ? g->pyr_thresh : 0u;
}

const struct wm_index *gpt2_wm(const struct gpt2_file *g)
{
    return g != NULL ? g->wm : NULL;
}

uint64_t gpt2_dataset_id(const struct gpt2_file *g)
{
    return g != NULL ? atomic_load_explicit(&g->dataset_id, memory_order_acquire) : 0u;
}

void gpt2_set_cache(struct gpt2_file *g, struct blkcache *cache)
{
    if (g == NULL)
        return;
    g->cache = cache;
    if (g->wm != NULL)
        wm_set_cache(g->wm, cache, atomic_load_explicit(&g->dataset_id, memory_order_acquire));
}

void gpt2_set_bypass_cache(struct gpt2_file *g, int bypass)
{
    if (g == NULL)
        return;
    atomic_store_explicit(&g->bypass_cache, bypass ? 1 : 0, memory_order_release);
    if (bypass)
        atomic_store_explicit(&g->verified_disabled, 1, memory_order_release);
    if (g->wm != NULL)
        wm_set_bypass_cache(g->wm, bypass);
}

uint64_t gpt2_rotate_cache_epoch(struct gpt2_file *g)
{
    if (g == NULL)
        return 0u;
    uint64_t fresh = blkcache_next_dataset_id();
    atomic_store_explicit(&g->verified_disabled, 1, memory_order_release);
    uint64_t prev = atomic_exchange_explicit(&g->dataset_id, fresh, memory_order_acq_rel);
    if (g->wm != NULL)
        wm_set_dataset_id(g->wm, fresh);
    return prev;
}

void gpt2_purge_cache(const struct gpt2_file *g)
{
    if (g != NULL && g->cache != NULL)
        blkcache_purge(g->cache, atomic_load_explicit(&g->dataset_id, memory_order_acquire));
}

SELDOM int gpt2_verify_open_header(const struct gpt2_file *g)
{
    if (g == NULL)
        return -1;
    if (g->fd < 0)
        return 0; /* buffer-backed handle */
    unsigned char cur[GPT2_HEADER_SIZE];
    struct gpt2_error err = {0};
    if (gpt2_read_source(g, cur, sizeof cur, 0u, &err, 0u, "header revalidation read failed") != 0)
        return -1;
    if (memcmp(cur, g->open_hdr, sizeof cur) != 0) {
        tilefile_record_error("gpt2", "header bytes modified on disk", 0u, 1, 0);
        return -1;
    }
    return 0;
}

int gpt2_fd(const struct gpt2_file *g)
{
    return g != NULL ? g->fd : -1;
}

SELDOM void gpt2_header_fingerprint(const struct gpt2_file *g, uint64_t *fp1, uint64_t *fp2)
{
    if (g == NULL) {
        if (fp1 != NULL)
            *fp1 = 0u;
        if (fp2 != NULL)
            *fp2 = 0u;
        return;
    }
    if (HAS_SIDECAR(g)) {
        remote_fingerprint(g, fp1, fp2);
        return;
    }
    gpt2_compute_fingerprint(g, fp1, fp2);
}

SELDOM int gpt2_epoch_slot_info(const struct gpt2_file *g, struct gpt2_epoch_slot *out)
{
    if (out != NULL)
        memset(out, 0, sizeof *out);
    if (g == NULL || !g->has_epoch_slot || g->wm == NULL)
        return 0;
    const struct wm_params *p = wm_get_params(g->wm);
    if (p == NULL)
        return 0;
    if (out != NULL) {
        uint64_t min_bkt = ((uint64_t)g->t_data_min - (uint64_t)p->t_epoch) / p->t_step;
        out->has_slot = 1;
        out->grid_anchor = g->grid_anchor;
        out->slot_index = g->slot_index;
        (void)gpt2_slot_epoch(g->grid_anchor, p->t_step, g->slot_index, &out->t_epoch); /* checked when opened */
        out->t_data_min = g->t_data_min;
        out->t_data_min_q = (int64_t)((uint64_t)p->t_epoch + min_bkt * (uint64_t)p->t_step);
        out->t_data_max_q = wm_time_max(p);
    }
    return 1;
}

/* ============================================================================
 * Reading: a cursor for each question, and pieces of the file that have been checked
 * ============================================================================ */

struct pixels;
static void drop_few(struct pixels *px);
static void drop_pixels(struct pixels *px);

/* A block of points. */
struct block {
    struct blkcache_entry *entry; /* where its bytes are; NULL: no block */
    const unsigned char *raw;     /* the packed keys, */
    size_t len;                   /* so many bytes, */
    size_t n;                     /* and so many keys */
    uint64_t b;                   /* its number, as in place_of() */
};

#define GPT2_HELD 4u

struct gpt2_cursor {
    const struct gpt2_file *g;
    uint64_t dataset_id;
    struct block held[GPT2_HELD]; /* the blocks that it was asked for last, */
    uint64_t asked[GPT2_HELD];    /* and when: `clock` counts */
    uint64_t clock;
    struct pixels *pixels; /* of the tile in question; kept for the next one */
    struct gpt2_error err; /* first error sticks */
    int tls_pooled;
    int in_use;
    struct wm_work_budget *budget; /* optional borrowed work cap (NULL = unlimited) */
    /* What it is going to read, and the system hasn't heard of: of the blocks from..to-1 all, or those that the box's edge cuts. */
    enum { EXPECTS_NOTHING, EXPECTS_BLOCKS, EXPECTS_BOX } expects;
    struct gpt2_box expected;
    uint64_t expected_from, expected_to;
};

static void drop_blocks(struct gpt2_cursor *c)
{
    for (unsigned i = 0u; i < GPT2_HELD; i++) {
        blkcache_release(c->held[i].entry);
        c->held[i].entry = NULL;
        c->asked[i] = 0u;
    }
}

static void gpt2_cursor_destroy(void *ptr)
{
    gpt2_cursor_free((struct gpt2_cursor *)ptr);
}

struct gpt2_cursor *gpt2_cursor_new(const struct gpt2_file *g)
{
    if (g == NULL)
        return NULL;
    struct gpt2_cursor *c = sys_calloc(1, sizeof *c);
    if (c == NULL) {
        tilefile_record_error("gpt2", "out of memory allocating cursor", 0, 0, ENOMEM);
        return NULL;
    }
    c->g = g;
    c->dataset_id = gpt2_dataset_id(g);
    return c;
}

SMALL void gpt2_cursor_free(struct gpt2_cursor *c)
{
    if (c == NULL)
        return;
    drop_blocks(c);
    drop_pixels(c->pixels);
    free(c);
}

SMALL struct gpt2_cursor *gpt2_cursor_acquire(const struct gpt2_file *g)
{
    if (g == NULL)
        return NULL;
    struct gpt2_cursor *c = threadctx_scratch(THREADCTX_GPT2_CURSOR);
    if (c == NULL) {
        c = gpt2_cursor_new(g);
        if (c != NULL && threadctx_keep(THREADCTX_GPT2_CURSOR, c, gpt2_cursor_destroy) == 0) {
            c->tls_pooled = 1;
            c->in_use = 1;
        }
        return c;
    }
    if (c->in_use)
        return gpt2_cursor_new(g);
    c->g = g;
    c->dataset_id = gpt2_dataset_id(g);
    memset(&c->err, 0, sizeof c->err);
    c->expects = EXPECTS_NOTHING;
    c->in_use = 1;
    return c;
}

SMALL void gpt2_cursor_release(struct gpt2_cursor *c)
{
    if (c == NULL)
        return;
    if (!c->tls_pooled) {
        gpt2_cursor_free(c);
        return;
    }
    drop_blocks(c);
    drop_few(c->pixels);
    c->budget = NULL;
    c->g = NULL;
    c->in_use = 0;
}

void gpt2_cursor_set_budget(struct gpt2_cursor *c, struct wm_work_budget *budget)
{
    if (c != NULL)
        c->budget = budget;
}

const struct gpt2_file *gpt2_cursor_file(const struct gpt2_cursor *c)
{
    return c->g;
}

const struct gpt2_error *gpt2_cursor_error(const struct gpt2_cursor *c)
{
    return c != NULL ? &c->err : NULL;
}

int gpt2_cursor_fail(struct gpt2_cursor *c, enum gpt2_err_code code, int sys_errno, const char *what, uint64_t where)
{
    if (c->err.code == GPT2_OK) {
        c->err = (struct gpt2_error){code, sys_errno, what, where};
        if (code != GPT2_E_LIMIT)
            tilefile_record_error("gpt2", what, where, 1, sys_errno);
    }
    return -1;
}

static int corrupt(struct gpt2_cursor *c, const char *what, uint64_t where)
{
    return gpt2_cursor_fail(c, GPT2_E_CORRUPT, 0, what, where);
}

/* ---- Pieces */

#define ZEROS 8u /* behind the bytes of a piece */

static struct blkcache_key piece_key(uint64_t dataset_id, unsigned section, uint64_t id)
{
    return (struct blkcache_key){.dataset_id = dataset_id, .chunk_id = id, .section = (uint16_t)section, .level = 0u};
}

#ifdef GPSTILES_WASM
int gpt2_absent(const struct gpt2_cursor *c, const struct gpt2_piece *p)
{
    return ON_SERVER(c->g) && !remote_have(c->g->remote, c->g->fd, p->off, p->size, 1);
}
#endif

SMALL struct blkcache_entry *gpt2_fetch(struct gpt2_cursor *c, const struct gpt2_piece *p, int *fresh)
{
    struct blkcache_entry *e = blkcache_get(gpt2_active_cache(c->g), piece_key(c->dataset_id, p->section, p->id));
    *fresh = e == NULL;
    if (e != NULL) {
        tilefile_explain_inc_cache_hits(1u);
        if (blkcache_payload_bytes(e) == p->size + ZEROS)
            return e;
        (void)gpt2_wrong(c, p, e, 0, "a piece in the cache has another length");
        return NULL;
    }
    if (c->budget != NULL) {
        if (p->size > c->budget->payload_bytes_left) {
            (void)gpt2_cursor_fail(c, GPT2_E_LIMIT, 0, "more to read than one question may", p->id);
            return NULL;
        }
        c->budget->payload_bytes_left -= p->size;
    }
    e = blkcache_alloc(p->size + ZEROS);
    if (e == NULL) {
        (void)gpt2_cursor_fail(c, GPT2_E_NOMEM, ENOMEM, "out of memory for a piece of the file", p->id);
        return NULL;
    }
    unsigned char *const bytes = blkcache_data_mut(e);
    memset(bytes + p->size, 0, ZEROS);
    if (gpt2_read_source(c->g, bytes, p->size, p->off, &c->err, p->id, "a piece of the file can't be read") != 0) {
        blkcache_release(e);
        return NULL;
    }
    tilefile_explain_inc_chunk_reads(1u);
    tilefile_explain_inc_bytes_crc(p->size);
    return e;
}

SMALL struct blkcache_entry *gpt2_keep(struct gpt2_cursor *c, const struct gpt2_piece *p, struct blkcache_entry *e)
{
    int admitted = 0;
    e = blkcache_put(gpt2_active_cache(c->g), piece_key(c->dataset_id, p->section, p->id), e, 1, &admitted);
    if (admitted)
        gpt2_fadvise_dontneed(c->g, p->off, p->size);
    return e;
}

SMALL int gpt2_wrong(struct gpt2_cursor *c, const struct gpt2_piece *p, struct blkcache_entry *e, int damaged, const char *what)
{
    if (damaged)
        remote_wrong(c->g->fd, p->off, p->size);
    blkcache_release(e);
    return corrupt(c, what, p->id);
}

/* ---- Blocks of points */

static size_t sb_point_count(const struct gpt2_file *g, uint64_t b)
{
    uint64_t rem = g->header.count - b * FOR64_SUPER;
    return rem < FOR64_SUPER ? (size_t)rem : FOR64_SUPER;
}

/* What the directories say of block b. */
struct block_place {
    uint64_t off, len;
    uint64_t first, last; /* its first key, and one that none of its keys is above */
    uint32_t crc;
    size_t n;
};

static SMALL struct block_place place_of(const struct gpt2_file *g, uint64_t b)
{
    if (b < g->block_count)
        return (struct block_place){g->block_offs[b], g->block_offs[b + 1u] - g->block_offs[b], g->first_keys[b],
                                    b + 1u < g->block_count ? g->first_keys[b + 1u] : UINT64_MAX, g->block_crcs[b], sb_point_count(g, b)};
    const struct time_order *t = &g->times;
    const uint64_t i = b - g->block_count;
    uint32_t lo = 0u, hi = t->buckets; /* its bucket: the last one that begins with it or before */
    while (hi - lo > 1u) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (t->blocks_at[mid] <= i)
            lo = mid;
        else
            hi = mid;
    }
    const int more = i + 1u < t->blocks_at[lo + 1u];
    const uint64_t points = bucket_points(t, lo);
    return (struct block_place){t->offs[i], t->offs[i + 1u] - t->offs[i], t->first_keys[i], more ? t->first_keys[i + 1u] : UINT64_MAX,
                                t->crcs[i], more ? FOR64_SUPER : (size_t)(points - (i - t->blocks_at[lo]) * FOR64_SUPER)};
}

#ifdef GPSTILES_WASM
/* Stands in for block b, which isn't here: as many keys, spread evenly from its first one to the next block's. In one run it is always the same. */
static int make_up_block(struct gpt2_cursor *c, uint64_t b, struct block *k)
{
    const struct gpt2_file *const g = c->g;
    if (remote_enough)
        return gpt2_cursor_fail(c, GPT2_E_IO, EAGAIN, "superblock isn't here yet", b);
    const uint64_t from = g->first_keys[b], next = b + 1u < g->block_count ? g->first_keys[b + 1u] : largest_code(g);
    const size_t n = sb_point_count(g, b);
    uint64_t *const keys = sys_malloc(FOR64_SUPER * sizeof *keys);
    struct blkcache_entry *const e = blkcache_alloc(FOR64_MAX_SUPER_BYTES);
    size_t len = 0u;
    for (size_t i = 0u; keys != NULL && i < n; i++)
        keys[i] = from + (next > from ? (next - from) / n * i : 0u);
    const int made = keys != NULL && e != NULL && for64_encode_super(keys, n, blkcache_data_mut(e), FOR64_MAX_SUPER_BYTES, &len) == 0;
    free(keys);
    if (!made) {
        blkcache_release(e);
        return gpt2_cursor_fail(c, GPT2_E_NOMEM, ENOMEM, "superblock can't be made up", b);
    }
    *k = (struct block){.entry = e, .raw = blkcache_data(e), .len = len, .n = n, .b = b};
    return 0;
}
#endif

static void tell_expected(struct gpt2_cursor *c);

static SMALL int load_block(struct gpt2_cursor *c, uint64_t b, struct block *k)
{
    const struct gpt2_file *const g = c->g;
    if (block_absent(g, b))
        return make_up_block(c, b, k);
    const struct block_place at = place_of(g, b);
    const struct gpt2_piece p = {BLKCACHE_GPT2_SB, b, at.off, (size_t)at.len};
    int fresh = 0;
    struct blkcache_entry *e = gpt2_fetch(c, &p, &fresh);
    if (e == NULL)
        return -1;
    if (fresh) {
        uint64_t first = 0u, last = 0u;
        if (crc32_chunked(0u, blkcache_data(e), p.size) != at.crc)
            return gpt2_wrong(c, &p, e, 1, "superblock CRC-32 mismatch");
        if (for64_validate_super(blkcache_data(e), p.size, at.n, &first, &last) != 0)
            return gpt2_wrong(c, &p, e, 0, "superblock FOR-64 decode failed");
        if (first != at.first || last > at.last)
            return gpt2_wrong(c, &p, e, 0, "superblock directory boundary mismatch");
        if (b < g->block_count)
            bitset_set(g->sb_verified, b);
        e = gpt2_keep(c, &p, e);
        tell_expected(c);
    }
    *k = (struct block){.entry = e, .raw = blkcache_data(e), .len = p.size, .n = at.n, .b = b};
    return 0;
}

/* Block b. Its bytes stay until the cursor has been asked for GPT2_HELD - 1 others, or for longer with blkcache_retain(). */
static SMALL int get_block(struct gpt2_cursor *c, uint64_t b, struct block *k)
{
    unsigned at = 0u;
    for (unsigned i = 0u; i < GPT2_HELD; i++) {
        if (c->held[i].entry != NULL && c->held[i].b == b) {
            at = i;
            break;
        }
        if (c->asked[i] < c->asked[at])
            at = i;
    }
    struct block *const h = &c->held[at];
    if (h->entry == NULL || h->b != b) {
        blkcache_release(h->entry);
        h->entry = NULL;
        if (load_block(c, b, h) != 0)
            return -1;
    }
    c->asked[at] = ++c->clock;
    *k = *h;
    return 0;
}

/* The i-th 64 keys of a block, or fewer if they are its last ones. Returns how many, or 0 and the cursor's error. */
static size_t block_keys(struct gpt2_cursor *c, const struct block *k, size_t i, uint64_t keys[FOR64_BLOCK])
{
    size_t m = 0u;
    if (for64_decode_subblock(k->raw, k->len, k->n, i, keys, &m) == 0)
        return m;
    (void)corrupt(c, "superblock FOR-64 sub-block decode failed", k->b);
    return 0u;
}

/* Makes sure once that what the directory says of the first key of block b, if there is one, is right: else points could be missed. */
static SMALL int know_block(struct gpt2_cursor *c, uint64_t b)
{
    struct block k;
    return b >= c->g->block_count || gpt2_verified_test(c->g, c->g->sb_verified, b) ? 0 : get_block(c, b, &k);
}

/* The first of the ascending keys a..b-1 that is `key` or more, or b. */
static uint64_t first_from(const uint64_t *keys, uint64_t a, uint64_t b, uint64_t key)
{
    while (a < b) {
        const uint64_t mid = a + (b - a) / 2u;
        if (keys[mid] < key)
            a = mid + 1u;
        else
            b = mid;
    }
    return a;
}

SELDOM int gpt2_read_codes(struct gpt2_cursor *c, int by_time, uint64_t from, uint64_t codes[FOR64_BLOCK])
{
    struct block k;
    return get_block(c, from / FOR64_SUPER + (by_time ? c->g->block_count : 0u), &k) != 0 || block_keys(c, &k, from % FOR64_SUPER / FOR64_BLOCK, codes) == 0u ? -1 : 0;
}

SMALL int gpt2_read_code(struct gpt2_cursor *c, uint64_t i, uint64_t *code_out)
{
    if (c == NULL || code_out == NULL || i >= c->g->header.count)
        return c != NULL ? gpt2_cursor_fail(c, GPT2_E_ARG, 0, "point index out of range", i) : -1;
    struct block k;
    uint64_t keys[FOR64_BLOCK];
    if (get_block(c, i / FOR64_SUPER, &k) != 0 || block_keys(c, &k, (size_t)(i % FOR64_SUPER / FOR64_BLOCK), keys) == 0u)
        return -1;
    *code_out = keys[i % FOR64_BLOCK];
    return 0;
}

SMALL int gpt2_lower_bound(struct gpt2_cursor *c, uint64_t lo, uint64_t hi, uint64_t value,
                     uint64_t *out_idx, uint64_t *comparisons)
{
    if (c == NULL || out_idx == NULL)
        return -1;
    const struct gpt2_file *const g = c->g;
    if (hi > g->header.count)
        hi = g->header.count;
    if (lo >= hi) {
        *out_idx = hi;
        return 0;
    }
    const uint64_t a = lo / FOR64_SUPER, end = (hi - 1u) / FOR64_SUPER + 1u;
    if (value > 0u)
        need_first_keys(g, a, end - 1u, value - 1u);
    const uint64_t next = first_from(g->first_keys, a, end, value); /* the first block that begins with `value` or more */
    if (comparisons != NULL)
        *comparisons += 64u - (unsigned)__builtin_clzll(end - a);
    *out_idx = next > a ? next * FOR64_SUPER : lo;
    if (next > a) { /* what is looked for may still lie in the block before it */
        const uint64_t start = (next - 1u) * FOR64_SUPER;
        struct block k;
        if (get_block(c, next - 1u, &k) != 0)
            return -1;
        const size_t from = lo > start ? (size_t)(lo - start) : 0u, to = hi - start < k.n ? (size_t)(hi - start) : k.n;
        size_t at = to;
        if (for64_lower_bound(k.raw, k.len, k.n, from, to, value, &at, comparisons) != 0)
            return corrupt(c, "superblock FOR-64 lower_bound failed", k.b);
        if (at < k.n || next == end) {
            *out_idx = start + at;
            return 0;
        }
    }
    return know_block(c, next);
}

SMALL int gpt2_scan(struct gpt2_cursor *c, uint64_t first, uint64_t end,
              int (*fn)(const uint64_t *keys, size_t n, void *ctx), void *ctx)
{
    if (c == NULL || fn == NULL)
        return -1;
    if (end > c->g->header.count)
        end = c->g->header.count;
    int rc = 0;
    while (first < end && rc == 0) {
        const uint64_t start = first - first % FOR64_SUPER;
        struct block k;
        if (get_block(c, start / FOR64_SUPER, &k) != 0)
            return -1;
        blkcache_retain(k.entry); /* fn() may ask the cursor for others */
        const size_t stop = end - start < k.n ? (size_t)(end - start) : k.n;
        for (size_t in = (size_t)(first - start); in < stop && rc == 0;) {
            uint64_t keys[FOR64_BLOCK];
            const size_t skip = in % FOR64_BLOCK, m = block_keys(c, &k, in / FOR64_BLOCK, keys);
            const size_t left = stop - in, take = m <= skip ? 0u : m - skip < left ? m - skip : left;
            rc = take == 0u ? -1 : fn(keys + skip, take, ctx) != 0;
            in += take;
        }
        blkcache_release(k.entry);
        first = start + stop;
    }
    return rc;
}

SMALL int gpt2_read_block_keys(struct gpt2_cursor *c, uint64_t blk_idx, uint64_t keys_out[FOR64_SUPER], size_t *n_out)
{
    if (c == NULL || c->g == NULL || keys_out == NULL || n_out == NULL || blk_idx >= c->g->block_count)
        return -1;
    c->err = (struct gpt2_error){GPT2_OK, 0, NULL, 0u};
    struct block k;
    if (get_block(c, blk_idx, &k) != 0)
        return -1;
    if (for64_decode_super(k.raw, k.len, k.n, keys_out) != 0)
        return corrupt(c, "superblock FOR-64 decode failed", blk_idx);
    *n_out = k.n;
    return 0;
}

/* 256-byte Morton de-interleave LUT: byte y3 x3 y2 x2 y1 x1 y0 x0 -> (y3..y0 << 4) | (x3..x0). */
static const uint8_t MORTON_UNSPREAD8[256] = {
    0x00, 0x01, 0x10, 0x11, 0x02, 0x03, 0x12, 0x13, 0x20, 0x21, 0x30, 0x31, 0x22, 0x23, 0x32, 0x33,
    0x04, 0x05, 0x14, 0x15, 0x06, 0x07, 0x16, 0x17, 0x24, 0x25, 0x34, 0x35, 0x26, 0x27, 0x36, 0x37,
    0x40, 0x41, 0x50, 0x51, 0x42, 0x43, 0x52, 0x53, 0x60, 0x61, 0x70, 0x71, 0x62, 0x63, 0x72, 0x73,
    0x44, 0x45, 0x54, 0x55, 0x46, 0x47, 0x56, 0x57, 0x64, 0x65, 0x74, 0x75, 0x66, 0x67, 0x76, 0x77,
    0x08, 0x09, 0x18, 0x19, 0x0a, 0x0b, 0x1a, 0x1b, 0x28, 0x29, 0x38, 0x39, 0x2a, 0x2b, 0x3a, 0x3b,
    0x0c, 0x0d, 0x1c, 0x1d, 0x0e, 0x0f, 0x1e, 0x1f, 0x2c, 0x2d, 0x3c, 0x3d, 0x2e, 0x2f, 0x3e, 0x3f,
    0x48, 0x49, 0x58, 0x59, 0x4a, 0x4b, 0x5a, 0x5b, 0x68, 0x69, 0x78, 0x79, 0x6a, 0x6b, 0x7a, 0x7b,
    0x4c, 0x4d, 0x5c, 0x5d, 0x4e, 0x4f, 0x5e, 0x5f, 0x6c, 0x6d, 0x7c, 0x7d, 0x6e, 0x6f, 0x7e, 0x7f,
    0x80, 0x81, 0x90, 0x91, 0x82, 0x83, 0x92, 0x93, 0xa0, 0xa1, 0xb0, 0xb1, 0xa2, 0xa3, 0xb2, 0xb3,
    0x84, 0x85, 0x94, 0x95, 0x86, 0x87, 0x96, 0x97, 0xa4, 0xa5, 0xb4, 0xb5, 0xa6, 0xa7, 0xb6, 0xb7,
    0xc0, 0xc1, 0xd0, 0xd1, 0xc2, 0xc3, 0xd2, 0xd3, 0xe0, 0xe1, 0xf0, 0xf1, 0xe2, 0xe3, 0xf2, 0xf3,
    0xc4, 0xc5, 0xd4, 0xd5, 0xc6, 0xc7, 0xd6, 0xd7, 0xe4, 0xe5, 0xf4, 0xf5, 0xe6, 0xe7, 0xf6, 0xf7,
    0x88, 0x89, 0x98, 0x99, 0x8a, 0x8b, 0x9a, 0x9b, 0xa8, 0xa9, 0xb8, 0xb9, 0xaa, 0xab, 0xba, 0xbb,
    0x8c, 0x8d, 0x9c, 0x9d, 0x8e, 0x8f, 0x9e, 0x9f, 0xac, 0xad, 0xbc, 0xbd, 0xae, 0xaf, 0xbe, 0xbf,
    0xc8, 0xc9, 0xd8, 0xd9, 0xca, 0xcb, 0xda, 0xdb, 0xe8, 0xe9, 0xf8, 0xf9, 0xea, 0xeb, 0xfa, 0xfb,
    0xcc, 0xcd, 0xdc, 0xdd, 0xce, 0xcf, 0xde, 0xdf, 0xec, 0xed, 0xfc, 0xfd, 0xee, 0xef, 0xfe, 0xff,
};

static inline uint16_t morton_cell_to_rowidx(uint16_t cell)
{
    uint32_t lo = MORTON_UNSPREAD8[cell & 0xFFu];
    uint32_t hi = MORTON_UNSPREAD8[cell >> 8];
    uint32_t px = (lo & 0x0Fu) | ((hi & 0x0Fu) << 4);
    uint32_t py = (lo >> 4) | (hi & 0xF0u);
    return (uint16_t)((py << 8) | px);
}

/* ---- Tiles */

/* For a window with few points of a tile: they are looked for in squares of 4 x 4 pixels first, then in the pixels of those that have some. */
struct few {
    uint32_t start[GPT2_TILE_PIXELS / 16u + 1u]; /* square j has the pixels from start[j] to before start[j + 1] */
    uint32_t which[GPT2_TILE_PIXELS];            /* the pixels that are asked for */
    struct wm_interval ask[GPT2_TILE_PIXELS];
    uint64_t found[GPT2_TILE_PIXELS];
};

/* The pixels of a tile that have points at any time, in the order of the keys. */
struct pixels {
    size_t n;
    uint16_t cell[GPT2_TILE_PIXELS];   /* which ones */
    uint64_t points[GPT2_TILE_PIXELS]; /* how many points they have: */
    uint64_t at[GPT2_TILE_PIXELS + 1u]; /* those from at[i] to before at[i + 1] */
    size_t squares;                     /* so many squares of 4 x 4 pixels have some */
    struct few *few; /* or NULL; goes with the question, because few need it */
};

static void drop_few(struct pixels *px)
{
    if (px == NULL)
        return;
    free(px->few);
    px->few = NULL;
}

static void drop_pixels(struct pixels *px)
{
    drop_few(px);
    free(px);
}

/* A tile as keys: it has the points from `low` to `high`. */
struct tile {
    uint64_t low, high;
    uint64_t name;  /* in the pyramid's index */
    unsigned zoom;
    unsigned shift; /* the last 16 bits of key >> shift are the pixel's cell */
};

static int tile_of(unsigned zoom, uint32_t x, uint32_t y, struct tile *t)
{
    if (zoom > GEO_MAX_ZOOM || (uint64_t)x >> zoom != 0u || (uint64_t)y >> zoom != 0u)
        return -1;
    const uint64_t low = zoom == 0u ? 0u : geo_code((uint32_t)((uint64_t)x << (32u - zoom)), (uint32_t)((uint64_t)y << (32u - zoom)));
    *t = (struct tile){.low = low, .high = zoom == 0u ? UINT64_MAX : low | UINT64_MAX >> 2u * zoom, .zoom = zoom, .shift = 48u - 2u * zoom,
                       .name = (uint64_t)zoom << 48 | (zoom == 0u ? 0u : low >> (64u - 2u * zoom))};
    return 0;
}

/* The tile's points are those from *from to before *to. */
static SMALL int tile_ends(struct gpt2_cursor *c, const struct tile *t, uint64_t *from, uint64_t *to)
{
    const uint64_t all = c->g->header.count;
    *from = 0u;
    *to = all;
    if ((t->low > 0u && gpt2_lower_bound(c, 0u, all, t->low, from, NULL) != 0) || (t->high < UINT64_MAX && gpt2_lower_bound(c, *from, all, t->high + 1u, to, NULL) != 0))
        return -1;
    return 0;
}

/* Reads what the pyramid says about a tile, into counts[], row by row, or if that is NULL into *px, but for its at[]. Returns NULL, or what is wrong. */
static HOT const char *decode_tile(const struct gpt2_file *g, const struct tile *t, const struct gpt2_pentry *e, const unsigned char *p,
                               uint64_t *counts, struct pixels *px)
{
    const uint64_t most = g->header.max_pixel_count[t->zoom];
    const unsigned char *const end = p + e->comp_len;
    uint64_t sum = 0u;
    size_t n = 0u;
    int gap = 0;
    for (uint32_t cell = 0u; cell < GPT2_TILE_PIXELS;) {
        uint64_t token = 0u;
        if (decode_leb128(&p, end, &token) != 0 || token < 2u)
            return "pyramid blob corrupt LEB128";
        const uint64_t v = token >> 1;
        if ((token & 1u) != 0u) {
            if (gap || v > GPT2_TILE_PIXELS - cell)
                return "pyramid blob consecutive zero runs or zero run overflow";
            cell += (uint32_t)v;
            gap = 1;
            continue;
        }
        if (v > most || v > e->tile_points - sum)
            return "pyramid blob count out of bounds";
        sum += v;
        if (counts != NULL) {
            counts[morton_cell_to_rowidx((uint16_t)cell)] = v;
        } else {
            px->cell[n] = (uint16_t)cell;
            px->points[n++] = v;
        }
        cell++;
        gap = 0;
    }
    if (p != end || sum != e->tile_points)
        return "pyramid blob size or total mismatch";
    if (counts == NULL)
        px->n = n;
    return NULL;
}

/* The same, wherever it is: entry i of the pyramid's index. */
static SMALL int load_tile(struct gpt2_cursor *c, const struct tile *t, size_t i, uint64_t *counts, struct pixels *px)
{
    const struct gpt2_pentry *const e = &c->g->pidx[i];
    const struct gpt2_piece p = {BLKCACHE_GPT2_PYR, i, e->file_off, e->comp_len};
    int fresh = 0;
    struct blkcache_entry *entry = gpt2_fetch(c, &p, &fresh);
    if (entry == NULL)
        return -1;
    if (fresh && crc32_chunked(0u, blkcache_data(entry), p.size) != e->crc32)
        return gpt2_wrong(c, &p, entry, 1, "pyramid tile CRC-32 mismatch");
    const char *const wrong = decode_tile(c->g, t, e, blkcache_data(entry), counts, px);
    if (wrong != NULL)
        return gpt2_wrong(c, &p, entry, 0, wrong);
    blkcache_release(fresh ? gpt2_keep(c, &p, entry) : entry);
    return 0;
}

struct sparse {
    const struct tile *t;
    uint64_t *counts, total;
};

static HOT int count_pixels(const uint64_t *keys, size_t n, void *ctx)
{
    struct sparse *const s = ctx;
    size_t i = 0u;
    for (; i < n && keys[i] <= s->t->high; i++)
        s->counts[morton_cell_to_rowidx((uint16_t)(keys[i] >> s->t->shift))]++;
    s->total += i;
    return i < n;
}

/* The next to be read are the blocks a..b-1: gpt2_scan(). */
static SMALL int scan_blocks(struct gpt2_cursor *c, uint64_t from, uint64_t to, int (*fn)(const uint64_t *, size_t, void *), void *ctx)
{
    c->expects = EXPECTS_BLOCKS;
    c->expected_from = from / FOR64_SUPER;
    c->expected_to = (to - 1u) / FOR64_SUPER + 1u;
    tell_expected(c); /* the first one has been read already */
    const int rc = gpt2_scan(c, from, to, fn, ctx);
    c->expects = EXPECTS_NOTHING;
    return rc < 0 ? -1 : 0;
}

static SMALL int all_points(struct gpt2_cursor *c, const struct tile *t, uint64_t *counts, uint64_t *points)
{
    const struct gpt2_file *const g = c->g;
    size_t i = 0u;
    uint64_t from = 0u, to = 0u;
    const struct gpt2_pentry *const e = find_pidx(g, t->name, &i);
    if (e != NULL) {
        if (!gpt2_verified_test(g, g->pidx_verified, i)) { /* are there so many points? */
            if (tile_ends(c, t, &from, &to) != 0)
                return -1;
            if (to - from != e->tile_points)
                return corrupt(c, "pyramid tile point count disagrees with superblocks", t->name);
            bitset_set(g->pidx_verified, i);
        }
        if (blob_absent(g, e))
            return 0;
        *points = e->tile_points;
        return load_tile(c, t, i, counts, NULL);
    }

    /* The blocks a..b-1 can have points of it. If they are more than fewer than pyr_thresh points can lie in, the tile should be in the pyramid. */
    if (tile_ends_absent(g, t->low, t->high) || TILE_UNKNOWN(i))
        return 0;
    const uint64_t nb = g->block_count, first = first_from(g->first_keys, 0u, nb, t->low), a = first > 0u ? first - 1u : 0u;
    const uint64_t b = t->high < UINT64_MAX ? first_from(g->first_keys, a, nb, t->high + 1u) : nb;
    if (b == a) /* all points lie behind it */
        return know_block(c, a);
    if (b - a > (g->pyr_thresh - 2u) / FOR64_SUPER + 2u)
        return corrupt(c, "dense tile missing from pyramid", t->name);
    if (blocks_absent(g, a, b - 1u))
        return 0;
    struct sparse s = {.t = t, .counts = counts};
    to = b * FOR64_SUPER;
    if (gpt2_lower_bound(c, a * FOR64_SUPER, to, t->low, &from, NULL) != 0 || scan_blocks(c, from, to, count_pixels, &s) != 0 || know_block(c, b) != 0)
        return -1;
    *points = s.total;
    return s.total < g->pyr_thresh ? 0 : corrupt(c, "dense tile missing from pyramid", t->name);
}

SMALL int gpt2_tile_counts(struct gpt2_cursor *c, unsigned zoom, uint32_t x, uint32_t y,
                     uint64_t counts[GPT2_TILE_PIXELS], uint64_t *points_out)
{
    struct tile t;
    if (c == NULL || counts == NULL || points_out == NULL || tile_of(zoom, x, y, &t) != 0)
        return c != NULL ? gpt2_cursor_fail(c, GPT2_E_ARG, 0, "invalid tile address", zoom) : -1;
    memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
    *points_out = 0u;
    if (c->g->header.count == 0u || all_points(c, &t, counts, points_out) == 0)
        return 0;
    memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
    *points_out = 0u;
    return -1;
}

static int wm_failed(struct gpt2_cursor *c, const struct wm_cursor *w)
{
    const enum wm_err e = wm_cursor_error(w);
    return gpt2_cursor_fail(c, e == WM_E_NOMEM ? GPT2_E_NOMEM : e == WM_E_IO ? GPT2_E_IO : e == WM_E_ARG ? GPT2_E_ARG : GPT2_E_CORRUPT,
                            wm_cursor_errno(w), "a question to the time index failed", 0u);
}

static void tell_blocks(struct ahead *soon, const struct gpt2_file *g, const struct gpt2_box *q, uint64_t base, uint64_t a, uint64_t b, uint64_t last);

/* Says the blocks in which the pixels from i on begin. The one before nearly always ends in the same block. */
static SMALL void tell_cuts(const struct gpt2_file *g, const struct pixels *px, size_t i)
{
    struct ahead soon = {.fd = g->fd};
    uint64_t next = 0u;
    for (; i < px->n; i++) {
        const uint64_t b = px->at[i] / FOR64_SUPER;
        if (b >= next) {
            tell_blocks(&soon, g, NULL, 0u, b, b + 1u, UINT64_MAX);
            next = b + 1u;
        }
    }
    ahead_end(&soon);
}

/* Has each pixel the points that the pyramid gives it? Its first and its last one lie in it, and so do all between them, because the keys are in order. */
static SMALL int check_cuts(struct gpt2_cursor *c, const struct tile *t, const struct pixels *px)
{
    struct block k = {.b = UINT64_MAX};
    uint64_t keys[FOR64_BLOCK], unpacked = UINT64_MAX;
    int told = 0;
    for (size_t i = 0u; i < px->n; i++) {
        for (uint64_t pos = px->at[i], last = px->at[i + 1u] - 1u;; pos = last) {
            if (pos / FOR64_SUPER != k.b) {
                if (get_block(c, pos / FOR64_SUPER, &k) != 0)
                    return -1;
                if (!told && ahead_due()) {
                    tell_cuts(c->g, px, i);
                    told = 1;
                }
            }
            if (pos / FOR64_BLOCK != unpacked) {
                unpacked = pos / FOR64_BLOCK;
                if (block_keys(c, &k, (size_t)(pos % FOR64_SUPER / FOR64_BLOCK), keys) == 0u)
                    return -1;
            }
            const uint64_t key = keys[pos % FOR64_BLOCK];
            if (key < t->low || key > t->high || (uint16_t)(key >> t->shift) != px->cell[i])
                return corrupt(c, "pyramid pixel boundaries disagree with superblocks", pos);
            if (pos == last)
                break;
        }
    }
    return 0;
}

/* ---- Questions about short windows: the points in the order of their times ---- */

/* What the parts of an answer take in nanoseconds when it is asked for the first time: fitted to 1,800 boxes and 1,200 tiles of
 * T-Drive, New York's taxis and five months of ships, both ways (step 47's validator times them). Later all of it takes a fifth. */
#define TIMES_NS_BUCKET 60u   /* by time: to look for a bucket's blocks */
#define TIMES_NS_LOOK 3u      /* to see in memory whether the box's edge cuts a block */
#define TIMES_NS_BLOCK 700u   /* to get a block */
#define TIMES_NS_64 110u      /* and to unpack 64 of its keys and compare them */
#define TIMES_NS_READ 9600u   /* more exactly, on the way: to read a whole block, to check it, and to see of all its 64s whether the edge cuts them */
#define TIMES_NS_TOLD 1000000u /* (after so many the one who asked hears of it) */
#define PLACE_NS_TILE 100000u /* a tile in the pyramid */
#define PLACE_NS_BYTE 15u     /* and a byte of its pixels, */
#define PLACE_NS_CHUNK 300u   /* and a chunk of the time index: its points lie in so many, and no more are read than it has pixels */
#define PLACE_NS_POINT 10u    /* a point of a tile that isn't in the pyramid */

int gpt2_section_known(const unsigned char name[4])
{
    return memcmp(name, GPT2_TIME_ORDER, 4u) == 0 || memcmp(name, GPT2_SECONDS, 4u) == 0 || memcmp(name, GPT2_VALUES, 4u) == 0 || memcmp(name, GPT2_TRACKS, 4u) == 0;
}

/* The header's record of a section, or without a name of the first one that this program doesn't know. NULL: there is none. */
static SELDOM const unsigned char *section_record(const struct gpt2_file *g, const char *name)
{
    for (const unsigned char *rec = g->open_hdr + 408u; rec < g->open_hdr + 504u && rec[0] != 0u; rec += 24u) {
        if (name != NULL ? memcmp(rec, name, 4u) == 0 : !gpt2_section_known(rec))
            return rec;
    }
    return NULL;
}

int gpt2_unknown_section(const struct gpt2_file *g, char name[5])
{
    const unsigned char *rec = section_record(g, NULL);
    if (rec == NULL)
        return 0;
    memcpy(name, rec, 4u);
    name[4] = '\0';
    return 1;
}

uint64_t gpt2_section_bytes(const struct gpt2_file *g, const char *name)
{
    const unsigned char *rec = section_record(g, name);
    return rec != NULL ? load_le64(rec + 16) : 0u;
}

uint64_t gpt2_time_order_bytes(const struct gpt2_file *g)
{
    return gpt2_section_bytes(g, GPT2_TIME_ORDER);
}

const struct values *gpt2_values(const struct gpt2_file *g)
{
    return g->values.columns.n != 0u ? &g->values : NULL;
}

const struct values *gpt2_tracks(const struct gpt2_file *g, const struct column **who)
{
    if (g->tracks.columns.n == 0u)
        return NULL;
    if (who != NULL)
        *who = &g->values.columns.c[g->track_names];
    return &g->tracks;
}

int gpt2_kept(const struct gpt2_file *g, const char *name)
{
    return g->cache != NULL && blkcache_capacity_bytes(g->cache) > gpt2_section_bytes(g, name);
}

SELDOM int gpt2_track_begins(struct gpt2_cursor *c, uint32_t k, uint64_t begin[TRACKS_BEGINS + 1u])
{
    const struct values *const vs = &c->g->tracks;
    const uint64_t points = c->g->header.count;
    const uint32_t names = c->g->values.columns.c[c->g->track_names].names; /* the last one is on the last page */
    const struct gpt2_piece piece = {BLKCACHE_VALUES_PAGE, k * UINT64_C(2) + 1u, vs->pages - (vs->own - k) * VALUES_PAGE, VALUES_PAGE};
    int fresh = 0;
    struct blkcache_entry *const e = gpt2_fetch(c, &piece, &fresh);
    if (e == NULL)
        return -1;
    const unsigned char *const page = blkcache_data(e);
    if (fresh && wm_seconds_crc((uint32_t)crc32(0u, page, VALUES_PAGE - 4u), vs->crc, k + 1u) != load_le32(page + VALUES_PAGE - 4u))
        return gpt2_wrong(c, &piece, e, 1, "a page of the tracks: CRC-32 mismatch");
    int good = load_le32(page + VALUES_PAGE - 8u) == 0u;
    for (uint32_t i = 0u; i <= TRACKS_BEGINS; i++) {
        begin[i] = load_le64(page + 8u * i);
        good &= begin[i] >= (i != 0u ? begin[i - 1u] : 0u) && begin[i] <= points;
    }
    unsigned char before[8] = {0}; /* where the page before this one ends */
    if (fresh && k != 0u && gpt2_read_source(c->g, before, sizeof before, piece.off - VALUES_PAGE + 8u * TRACKS_BEGINS, &c->err, k, "a page of the tracks can't be read") != 0) {
        blkcache_release(e);
        return -1;
    }
    if (!good || (fresh && begin[0] != load_le64(before)) || (k + 1u == vs->own && begin[names % TRACKS_BEGINS + 1u] != points))
        return gpt2_wrong(c, &piece, e, 0, "the tracks' names can't begin so");
    blkcache_release(fresh ? gpt2_keep(c, &piece, e) : e);
    return 0;
}

uint32_t gpt2_block_points(const struct gpt2_file *g, unsigned order, uint64_t b)
{
    return order == 0u ? (uint32_t)sb_point_count(g, b) : (uint32_t)place_of(g, g->block_count + b).n;
}

#define X_BITS UINT64_C(0x5555555555555555)

/* Points whose keys go from `first` to `last` have the bits before the first that differs, so they lie in a square, or in half of one: its corners. */
static uint64_t square_of(uint64_t first, uint64_t last, uint64_t *high)
{
    uint64_t free = first ^ last; /* becomes all bits from the first that differs on */
    for (unsigned s = 1u; s < 64u; s *= 2u)
        free |= free >> s;
    *high = first | free;
    return first & ~free;
}

static enum gpt2_square against_box(const struct gpt2_box *q, uint64_t first, uint64_t last)
{
    uint64_t high;
    const uint64_t low = square_of(first, last, &high);
    if ((high & X_BITS) < q->x0 || (low & X_BITS) > q->x1 || (high & ~X_BITS) < q->y0 || (low & ~X_BITS) > q->y1)
        return GPT2_OUTSIDE;
    return (low & X_BITS) >= q->x0 && (high & X_BITS) <= q->x1 && (low & ~X_BITS) >= q->y0 && (high & ~X_BITS) <= q->y1 ? GPT2_INSIDE : GPT2_CUT;
}

/* How many of the blocks a..b-1 the box's edge cuts, as far as their first keys tell. `last`: no key of the last block is above
 * it. Ends as soon as it is more than `most`. */
static uint64_t cut_blocks(const struct gpt2_box *q, const uint64_t *first_keys, uint64_t a, uint64_t b, uint64_t last, uint64_t most)
{
    if (a >= b || against_box(q, first_keys[a], last) != GPT2_CUT)
        return 0u;
    if (b - a == 1u)
        return 1u;
    const uint64_t mid = a + (b - a) / 2u;
    const uint64_t n = cut_blocks(q, first_keys, a, mid, first_keys[mid], most);
    return n > most ? n : n + cut_blocks(q, first_keys, mid, b, last, most - n);
}

/* And how many aren't outside of it. */
static uint64_t box_blocks(const struct gpt2_box *q, const uint64_t *first_keys, uint64_t a, uint64_t b, uint64_t last)
{
    const enum gpt2_square how = a < b ? against_box(q, first_keys[a], last) : GPT2_OUTSIDE;
    if (how != GPT2_CUT || b - a == 1u)
        return how == GPT2_OUTSIDE ? 0u : b - a;
    const uint64_t mid = a + (b - a) / 2u;
    return box_blocks(q, first_keys, a, mid, first_keys[mid]) + box_blocks(q, first_keys, mid, b, last);
}

/* Those of the blocks a..b-1 will be read that the box's edge cuts, all of them without a box. `last` as above. The blocks are counted
 * from `base`: 0, the first in the order of places, or the first in the order of times. */
static SMALL void tell_blocks(struct ahead *soon, const struct gpt2_file *g, const struct gpt2_box *q, uint64_t base, uint64_t a, uint64_t b, uint64_t last)
{
    const uint64_t *first_keys = base == 0u ? g->first_keys : g->times.first_keys;
    if (a >= b || (q != NULL && against_box(q, first_keys[a], last) != GPT2_CUT))
        return;
    if (b - a > 1u) {
        const uint64_t mid = a + (b - a) / 2u;
        tell_blocks(soon, g, q, base, a, mid, first_keys[mid]);
        tell_blocks(soon, g, q, base, mid, b, last);
        return;
    }
    struct blkcache *cache = gpt2_active_cache(g);
    struct blkcache_entry *here = cache != NULL ? blkcache_get(cache, piece_key(gpt2_dataset_id(g), BLKCACHE_GPT2_SB, base + a)) : NULL;
    if (here == NULL) {
        const uint64_t *offs = base == 0u ? g->block_offs : g->times.offs;
        ahead_add(soon, offs[a], offs[a + 1u] - offs[a]);
    }
    blkcache_release(here);
}

void gpt2_expect_box(struct gpt2_cursor *c, const struct gpt2_box *box)
{
    c->expects = EXPECTS_BOX;
    c->expected = *box;
    c->expected_from = 0u;
    c->expected_to = c->g->block_count;
}

static SMALL void tell_expected(struct gpt2_cursor *c)
{
    if (c->expects == EXPECTS_NOTHING || !ahead_due())
        return;
    struct ahead soon = {.fd = c->g->fd};
    tell_blocks(&soon, c->g, c->expects == EXPECTS_BOX ? &c->expected : NULL, 0u, c->expected_from, c->expected_to, UINT64_MAX);
    ahead_end(&soon);
    c->expects = EXPECTS_NOTHING;
}

/* A question about the points in the order of times: how many are in a box, or in each pixel of a tile, or which ones. */
struct times_query {
    uint32_t lo, hi, from, end; /* the window, as in struct wm_time_filter */
    uint64_t low, high;         /* only keys in low..high matter */
    const struct gpt2_box *box; /* NULL: a tile, whose pixels are the keys >> shift */
    unsigned shift;
    uint64_t *counts;
    uint64_t found;
    struct wm_cursor *wm; /* to read the seconds of the points in the first and the last bucket, if the window has only a part of it */
    struct wm_run *run;   /* there: points that count if their seconds are in the window; NULL in a bucket that counts as a whole */
    size_t runs;
    uint64_t at; /* there: where the seconds begin of the points that are looked at */
    /* which ones: */
    int (*fn)(void *ctx, struct wm_run *run, size_t n, uint64_t ns);
    void *ctx;
    struct wm_run *room;
    const struct gpt2_where *where; /* its shape */
    uint32_t bucket;
    uint64_t ns;
};

/* The question for a window, which may begin before the file's points and end after them. */
static SMALL struct times_query times_in(const struct gpt2_file *g, const struct wm_time_filter *in, uint64_t low, uint64_t high)
{
    const uint32_t last = g->times.buckets - 1u, first = wm_first_bucket(wm_get_params(g->wm));
    return (struct times_query){.lo = in->lo < first && first <= in->hi ? first : in->lo, .hi = in->hi < last ? in->hi : last, .from = in->from, .end = in->hi <= last ? in->end : 0u,
                                .low = low, .high = high};
}

/* The blocks of a bucket that can have keys in low..high: from *a to before *b. */
static SMALL void times_blocks(const struct time_order *t, uint32_t bucket, uint64_t low, uint64_t high, uint64_t *a, uint64_t *b)
{
    const uint64_t begin = t->blocks_at[bucket], end = t->blocks_at[bucket + 1u];
    const uint64_t first = first_from(t->first_keys, begin, end, low); /* starts at `low` or after */
    *a = first > begin ? first - 1u : first;
    *b = high < UINT64_MAX ? first_from(t->first_keys, first, end, high + 1u) : end;
}

/* The points at..at+n-1 of those that are looked at, at most 4,096, are in the box or have this key and so its pixel. */
static void times_note(struct times_query *q, size_t at, uint32_t n, uint64_t key)
{
    const uint32_t group = q->box == NULL ? morton_cell_to_rowidx((uint16_t)(key >> q->shift)) : q->bucket;
    if (q->run != NULL) {
        struct wm_run *r = q->run + q->runs;
        if (q->runs > 0u && r[-1].prefix == group && r[-1].pos + r[-1].n == q->at + at && r[-1].n < UINT32_MAX / 2u) {
            r[-1].n += n;
        } else {
            *r = (struct wm_run){.pos = q->at + at, .n = n, .prefix = group};
            q->runs++;
        }
        return;
    }
    if (q->box == NULL)
        q->counts[group] += n;
    q->found += n;
}

/* n points have keys from `first` to `last`. If that says all there is to know about them it is noted, and 0 returned; 1: the
 * keys are needed. */
static HOT int times_look(struct times_query *q, uint64_t first, uint64_t last, uint32_t n)
{
    enum gpt2_square how = q->box != NULL ? against_box(q->box, first, last)
                         : first < q->low || last > q->high || first >> q->shift != last >> q->shift ? GPT2_CUT : GPT2_INSIDE;
    if (q->where != NULL && how != GPT2_OUTSIDE) {
        uint64_t high;
        const uint64_t low = square_of(first, last, &high);
        const enum gpt2_square in_shape = q->where->shape(q->where->ctx, low, high);
        how = in_shape < how ? in_shape : how;
    }
    if (how == GPT2_INSIDE)
        times_note(q, 0u, n, first);
    return how == GPT2_CUT;
}

static int in_box(const struct gpt2_box *q, uint64_t key)
{
    const uint64_t x = key & X_BITS, y = key & ~X_BITS;
    return (x >= q->x0) & (x <= q->x1) & (y >= q->y0) & (y <= q->y1);
}

static HOT void times_take(struct times_query *q, const uint64_t *keys, size_t n)
{
    if (q->box != NULL && q->run == NULL) {
        const struct gpt2_box box = *q->box;
        for (size_t i = 0u; i < n; i++)
            q->found += (uint64_t)in_box(&box, keys[i]);
        return;
    }
    for (size_t i = 0u; i < n; i++) {
        if ((q->box != NULL ? in_box(q->box, keys[i]) : keys[i] >= q->low && keys[i] <= q->high) &&
            (q->where == NULL || q->where->shape(q->where->ctx, keys[i], keys[i]) != GPT2_OUTSIDE))
            times_note(q, i, 1u, keys[i]);
    }
}

/* Somebody wants to know the points in the runs; or else reads their seconds: those from `first` to `last` count. */
static SMALL int times_flush(struct gpt2_cursor *c, struct times_query *q, uint32_t first, uint32_t last)
{
    const size_t n = q->runs;
    const uint64_t ns = q->ns;
    q->runs = 0u;
    q->ns = 0u;
    if (q->fn != NULL)
        return q->fn(q->ctx, q->room, n, ns) != 0 ? -1 : 0;
    return wm_runs_count(q->wm, n, first, last, q->counts, &q->found) == 0 ? 0 : wm_failed(c, q->wm);
}

/* The blocks of the buckets from k on that the walk will read. */
static SMALL void times_tell(const struct gpt2_file *g, const struct times_query *q, uint32_t k)
{
    struct ahead soon = {.fd = g->fd};
    for (; k <= q->hi; k++) {
        uint64_t a, b;
        times_blocks(&g->times, k, q->low, q->high, &a, &b);
        tell_blocks(&soon, g, q->box, g->block_count, a, b, b < g->times.blocks_at[k + 1u] ? g->times.first_keys[b] : UINT64_MAX);
    }
    ahead_end(&soon);
}

/* Answers the question. Returns 0 or -1. */
static SMALL int times_walk(struct gpt2_cursor *c, struct times_query *q)
{
    tilefile_explain_inc_by_time();
    int told = 0;
    const struct gpt2_file *g = c->g;
    const struct time_order *t = &g->times;
    if (q->fn == NULL && (q->from != 0u || q->end != 0u) && (q->room = wm_runs(q->wm, GPT2_RUNS)) == NULL)
        return gpt2_cursor_fail(c, GPT2_E_NOMEM, ENOMEM, "out of memory for the points' seconds", 0u);
    for (uint32_t k = q->lo; k <= q->hi; k++) {
        const uint32_t first_second = k == q->lo ? q->from : 0u, last_second = (k == q->hi ? q->end : 0u) - 1u; /* none: the largest number */
        q->run = q->fn != NULL || first_second != 0u || last_second != UINT32_MAX ? q->room : NULL;
        q->bucket = q->fn != NULL ? k : 0u;
        const uint64_t runs_at = q->fn != NULL ? t->blocks_at[k] * FOR64_SUPER : q->run != NULL ? t->seconds_at[k] : 0u;
        uint64_t b, end;
        times_blocks(t, k, q->low, q->high, &b, &end);
        for (; b < end; b++) {
            const uint64_t block = g->block_count + b;
            const uint64_t last = b + 1u < t->blocks_at[k + 1u] ? t->first_keys[b + 1u] : UINT64_MAX;
            const uint64_t before = (b - t->blocks_at[k]) * FOR64_SUPER, points = bucket_points(t, k) - before;
            if ((q->runs > GPT2_RUNS - FOR64_SUPER || (q->fn != NULL && q->ns > TIMES_NS_TOLD)) && times_flush(c, q, first_second, last_second) != 0)
                return -1;
            q->at = runs_at + before;
            if (!times_look(q, t->first_keys[b], last, points < FOR64_SUPER ? (uint32_t)points : FOR64_SUPER))
                continue;
            struct block here;
            if (get_block(c, block, &here) != 0)
                return -1;
            if (!told && ahead_due()) {
                times_tell(g, q, k);
                told = 1;
            }
            uint64_t first = for64_subblock_base(here.raw, 0u);
            q->ns += TIMES_NS_BLOCK + (TIMES_NS_READ - TIMES_NS_BLOCK) * (uint64_t)here.n / FOR64_SUPER;
            for (size_t i = 0u; i < here.n && first <= q->high; i += FOR64_BLOCK) {
                const uint64_t next = i + FOR64_BLOCK < here.n ? for64_subblock_base(here.raw, i / FOR64_BLOCK + 1u) : last;
                uint64_t keys[FOR64_BLOCK];
                const size_t m = here.n - i < FOR64_BLOCK ? here.n - i : FOR64_BLOCK;
                q->at = runs_at + before + i;
                if (next >= q->low && times_look(q, first, next, (uint32_t)m)) {
                    q->ns += TIMES_NS_64;
                    if (block_keys(c, &here, i / FOR64_BLOCK, keys) != m)
                        return -1;
                    times_take(q, keys, m);
                }
                first = next;
            }
        }
        if (q->runs > 0u && q->fn == NULL && times_flush(c, q, first_second, last_second) != 0)
            return -1;
    }
    return q->fn != NULL ? times_flush(c, q, 0u, 0u) : 0;
}

/* The i-th of 16 that are chosen from a..b-1: at distances that no day or week repeats, multiples of the golden ratio. */
static APART uint64_t chosen(uint64_t a, uint64_t b, uint32_t i)
{
    return a + (uint64_t)(int64_t)((double)(int64_t)(b - a) * ((i + 1u) * UINT32_C(2654435769)) / 4294967296.0);
}

/* What a walk takes, in nanoseconds, as far as the directory tells: judged from at most 16 of its buckets. Half of them are those of 8 blocks: so the large ones are seen, and there may be
 * many empty ones (one point with a wrong date is enough). The others are chosen by the clock: else nobody would see that there are many small ones beside the large ones.
 * share: of all points so many may lie in the box. */
static SMALL uint64_t times_cost(const struct gpt2_file *g, const struct times_query *q, double share)
{
    const struct time_order *t = &g->times;
    const uint32_t all = q->hi - q->lo + 1u, looks = all < GPT2_CHOSEN ? all : GPT2_CHOSEN;
    const uint64_t begin = t->blocks_at[q->lo], end = t->blocks_at[q->hi + 1u];
    double cost = all * (double)TIMES_NS_BUCKET;
    for (uint32_t i = 0u; i < looks && begin < end; i++) {
        uint32_t k = q->lo + i;
        uint64_t a, b;
        double many = 1.0; /* it stands for so many */
        if (all > GPT2_CHOSEN) {
            k = (uint32_t)(i % 2u != 0u ? q->lo + chosen(0u, all, i / 2u) : first_from(t->blocks_at, q->lo + 1u, q->hi + 1u, chosen(begin, end, i / 2u) + 1u) - 1u);
            many = 2.0 / GPT2_CHOSEN / ((double)(int64_t)(t->blocks_at[k + 1u] - t->blocks_at[k]) / (double)(int64_t)(end - begin) + 1.0 / all);
        }
        times_blocks(t, k, q->low, q->high, &a, &b);
        const uint64_t points = bucket_points(t, k);
        const uint64_t last = b < t->blocks_at[k + 1u] ? t->first_keys[b] : UINT64_MAX;
        const uint64_t blocks = q->box == NULL ? b - a : cut_blocks(q->box, t->first_keys, a, b, last, UINT64_MAX);
        double its = (double)(int64_t)((b - a) * TIMES_NS_LOOK + blocks * (TIMES_NS_BLOCK + (points < FOR64_SUPER ? points : FOR64_SUPER) * TIMES_NS_64 / 64u));
        if (q->where != NULL) { /* a shape's edge goes through all groups of 64 points if they are few, and else through 4 times as many as lie side by side */
            const double in = (double)(int64_t)points * share;
            its += (2.0 * (double)(int64_t)(b - a) + (in < 1024.0 ? in : 32.0 * sqrt(in))) * q->where->ns;
        }
        cost += its * many;
    }
    return (uint64_t)(int64_t)cost;
}

static SMALL struct times_query times_box(const struct gpt2_file *g, const struct wm_time_filter *in, const struct gpt2_box *box)
{
    struct times_query q = times_in(g, in, box->x0 | box->y0, box->x1 | box->y1);
    q.box = box;
    return q;
}

static int way_for_test;

void gpt2_set_way_for_test(int way)
{
    way_for_test = way;
}

int gpt2_way_for_test(void)
{
    return way_for_test;
}

SELDOM int gpt2_time_order_faster(const struct gpt2_file *g, const struct wm_time_filter *in, const struct gpt2_box *box)
{
    if (g->times.buckets == 0u || in->lo >= g->times.buckets || way_for_test != 0)
        return g->times.buckets != 0u && way_for_test == 2;
    const struct times_query q = times_box(g, in, box); /* that a cut bucket's seconds are needed, too, is so by place as well */
    const uint64_t most = times_cost(g, &q, 0.0) / PLACE_NS_BLOCK;
    return cut_blocks(box, g->first_keys, 0u, g->block_count, UINT64_MAX, most) > most;
}

SMALL int gpt2_time_order_count(struct gpt2_cursor *c, const struct wm_time_filter *in, const struct gpt2_box *box, uint64_t *count_out)
{
    const int cut = in->from != 0u || in->end != 0u;
    if (c->g->times.buckets == 0u || (cut && (c->g->times.seconds_at == NULL || !wm_get_params(c->g->wm)->seconds)))
        return gpt2_cursor_fail(c, GPT2_E_ARG, 0, "no points in the order of times, or none with their seconds", 0u);
    struct times_query q = times_box(c->g, in, box);
    if (cut) {
        q.wm = wm_cursor_acquire(c->g->wm);
        if (q.wm == NULL)
            return gpt2_cursor_fail(c, GPT2_E_NOMEM, ENOMEM, "out of memory for the points' seconds", 0u);
    }
    const int rc = times_walk(c, &q);
    wm_cursor_release(q.wm);
    if (rc == 0)
        *count_out = q.found;
    return rc;
}

/* The question which points of a window lie somewhere. Returns -1 if there is none that the points by time can answer. */
static SMALL int times_which(const struct gpt2_file *g, const struct wm_time_filter *in, const struct gpt2_where *where, struct times_query *q)
{
    struct tile t = {0};
    if ((where->box == NULL && tile_of(where->zoom, where->x, where->y, &t) != 0) || g->times.buckets == 0u || in->lo >= g->times.buckets)
        return -1;
    *q = where->box != NULL ? times_box(g, in, where->box) : times_in(g, in, t.low, t.high);
    q->shift = t.shift;
    q->where = where->shape != NULL ? where : NULL;
    return q->from != 0u || q->end != 0u ? -1 : 0;
}

SMALL uint64_t gpt2_time_order_cost(const struct gpt2_file *g, const struct wm_time_filter *in, const struct gpt2_where *where, uint64_t *points, uint64_t *find)
{
    struct times_query q;
    struct tile t = {0};
    uint64_t blocks = 0u;
    *find = 0u;
    if (where->box != NULL) {
        blocks = box_blocks(where->box, g->first_keys, 0u, g->block_count, UINT64_MAX);
        *find = cut_blocks(where->box, g->first_keys, 0u, g->block_count, UINT64_MAX, UINT64_MAX) * PLACE_NS_BLOCK;
    } else if (tile_of(where->zoom, where->x, where->y, &t) == 0) {
        const uint64_t first = first_from(g->first_keys, 0u, g->block_count, t.low);
        const uint64_t end = t.high < UINT64_MAX ? first_from(g->first_keys, first, g->block_count, t.high + 1u) : g->block_count;
        blocks = end - first + (first > 0u);
    }
    *points = blocks * FOR64_SUPER < g->header.count ? blocks * FOR64_SUPER : g->header.count;
    if (times_which(g, in, where, &q) != 0 || way_for_test == 1)
        return UINT64_MAX;
    return way_for_test == 2 ? 0u : times_cost(g, &q, (double)*points / (double)g->header.count);
}

SELDOM uint64_t gpt2_chosen_points(const struct gpt2_file *g, const struct wm_time_filter *in, struct wm_interval group[GPT2_CHOSEN], uint64_t *steps)
{
    const struct time_order *const t = &g->times;
    const uint32_t hi = in->hi < t->buckets ? in->hi : t->buckets - 1u;
    uint32_t first = UINT32_MAX, last = 0u;
    if (t->buckets == 0u || in->lo > hi)
        return UINT64_MAX;
    const uint64_t before = in->lo > 0u ? t->ends[in->lo - 1u] : 0u, inside = t->ends[hi] - before;
    for (uint32_t i = 0u; i < GPT2_CHOSEN && inside != 0u; i++) {
        const uint64_t point = chosen(before, before + inside, i);
        const uint32_t k = (uint32_t)first_from(t->ends, in->lo, hi, point + 1u);
        const uint64_t begin = t->blocks_at[k] * FOR64_SUPER, end = begin + bucket_points(t, k);
        group[i].a = begin + (point - (k > 0u ? t->ends[k - 1u] : 0u)) / 64u * 64u;
        group[i].b = end - group[i].a < 64u ? end : group[i].a + 64u;
        first = k < first ? k : first;
        last = k > last ? k : last;
    }
    if (inside == 0u)
        return 0u;
    *steps = last - first + 1u + (last - first) / 8u; /* nine tenths of the points lie between the first and the last one */
    return inside;
}

SMALL int gpt2_time_order_runs(struct gpt2_cursor *c, const struct wm_time_filter *in, const struct gpt2_where *where, struct wm_run room[GPT2_RUNS],
                         int (*fn)(void *ctx, struct wm_run *run, size_t n, uint64_t ns), void *ctx)
{
    struct times_query q;
    if (times_which(c->g, in, where, &q) != 0)
        return gpt2_cursor_fail(c, GPT2_E_ARG, 0, "no points in the order of times, or a window that cuts one", 0u);
    q.room = room;
    q.fn = fn;
    q.ctx = ctx;
    return times_walk(c, &q);
}

/* A tile that isn't in the pyramid: its keys tell which pixels it has. */
struct collect {
    unsigned shift;
    struct pixels *px;
};

static HOT int collect_pixels(const uint64_t *keys, size_t n, void *ctx)
{
    const struct collect *const q = ctx;
    struct pixels *const px = q->px;
    for (size_t i = 0u; i < n; i++) {
        const uint16_t cell = (uint16_t)(keys[i] >> q->shift);
        if (px->n > 0u && px->cell[px->n - 1u] == cell) {
            px->points[px->n - 1u]++;
            continue;
        }
        if (px->n == GPT2_TILE_PIXELS)
            return 1; /* never, because the keys are in order */
        px->cell[px->n] = cell;
        px->points[px->n++] = 1u;
    }
    return 0;
}

/* 1 if a tile's pixels are counted faster in the order of times. By place, the time index is asked for each pixel that has points
 * at any time: the tile has `points` of them, and the entry `pe` in the pyramid, or NULL. */
static SMALL int tile_by_time(const struct gpt2_file *g, const struct times_query *q, uint64_t points, const struct gpt2_pentry *pe)
{
    if (g->times.buckets == 0u || way_for_test != 0)
        return g->times.buckets != 0u && way_for_test == 2;
    uint64_t place = PLACE_NS_TILE / 2u + points * PLACE_NS_POINT;
    if (pe != NULL) {
        const uint64_t chunks = points / (WM_LINE_BITS * WM_CHUNK_LINES), pixels = pe->comp_len / 4u;
        place = PLACE_NS_TILE + (uint64_t)pe->comp_len * PLACE_NS_BYTE + (chunks < pixels ? chunks : pixels) * PLACE_NS_CHUNK;
    }
    return times_cost(g, q, 0.0) < place;
}

/* The pixels' points in a window that has few of them. *sum: of all pixels. */
static SMALL int count_few(struct gpt2_cursor *c, struct wm_cursor *w, const struct wm_time_filter *in, struct pixels *px, uint64_t *counts, uint64_t *sum)
{
    if (px->few == NULL && (px->few = sys_malloc(sizeof *px->few)) == NULL)
        return gpt2_cursor_fail(c, GPT2_E_NOMEM, ENOMEM, "out of memory for a tile's few points", 0u);
    struct few *const f = px->few;
    size_t squares = 0u, asked = 0u;
    for (size_t i = 0u; i < px->n; i++) {
        if (i == 0u || px->cell[i] >> 4 != px->cell[i - 1u] >> 4)
            f->start[squares++] = (uint32_t)i;
    }
    f->start[squares] = (uint32_t)px->n;
    for (size_t j = 0u; j < squares; j++)
        f->ask[j] = (struct wm_interval){px->at[f->start[j]], px->at[f->start[j + 1u]]};
    if (wm_window_count_many(w, f->ask, squares, in, f->found) != 0)
        return wm_failed(c, w);
    for (size_t j = 0u; j < squares; j++) {
        for (uint32_t i = f->start[j]; f->found[j] != 0u && i < f->start[j + 1u]; i++) {
            f->which[asked] = i;
            f->ask[asked++] = (struct wm_interval){px->at[i], px->at[i + 1u]};
        }
    }
    if (wm_window_count_many(w, f->ask, asked, in, f->found) != 0)
        return wm_failed(c, w);
    for (size_t k = 0u; k < asked; k++) {
        counts[morton_cell_to_rowidx(px->cell[f->which[k]])] = f->found[k];
        *sum += f->found[k];
    }
    return 0;
}

/* A tile's points are those from `from` to before `to`; e: what the pyramid's index says about it, or NULL, and that is entry `entry`. */
struct range {
    uint64_t from, to;
    const struct gpt2_pentry *e;
    size_t entry;
};

static SMALL int range_of(struct gpt2_cursor *c, const struct tile *t, struct range *r)
{
    const struct gpt2_file *const g = c->g;
    if (tile_ends(c, t, &r->from, &r->to) != 0)
        return -1;
    const struct gpt2_pentry *const e = r->e = find_pidx(g, t->name, &r->entry);
    if (remote_missing != 0u && e != NULL) { /* made-up ends: at least as far apart as they are to be */
        const uint64_t last = g->header.count - e->tile_points;
        r->from = r->from < last ? r->from : last;
        r->to = r->from + e->tile_points;
    }
    const uint64_t all = r->to - r->from;
    if (e != NULL && all != e->tile_points)
        return corrupt(c, "pyramid tile point count disagrees with superblocks", t->name);
    if (e == NULL && all >= g->pyr_thresh && remote_missing == 0u)
        return corrupt(c, "dense tile missing from pyramid", t->name);
    if (e != NULL && remote_missing == 0u && !bitset_test(g->pidx_verified, r->entry))
        bitset_set(g->pidx_verified, r->entry);
    return 0;
}

/* 1: the tile's pixels aren't here, and can't be made up. */
#ifdef GPSTILES_WASM
static SMALL int pixels_absent(const struct gpt2_file *g, const struct range *r)
{
    return r->e != NULL ? blob_absent(g, r->e) : remote_missing != 0u && (r->to - r->from >= g->pyr_thresh || TILE_UNKNOWN(r->entry));
}
#else
#define pixels_absent(g, r) 0
#endif

/* The pixels of a tile with points, and where each one's begin. NULL: the cursor has the error. */
static SMALL struct pixels *pixels_of(struct gpt2_cursor *c, const struct tile *t, const struct range *r)
{
    struct pixels *px = c->pixels;
    if (px == NULL) {
        px = c->pixels = sys_malloc(sizeof *px);
        if (px == NULL) {
            (void)gpt2_cursor_fail(c, GPT2_E_NOMEM, ENOMEM, "out of memory for a tile's pixels", 0u);
            return NULL;
        }
        px->few = NULL;
    }
    px->n = 0u;
    px->squares = 0u;
    struct collect found = {t->shift, px};
    if (r->e != NULL ? load_tile(c, t, r->entry, NULL, px) != 0
                     : scan_blocks(c, r->from, r->to, collect_pixels, &found) != 0 || know_block(c, (r->to - 1u) / FOR64_SUPER + 1u) != 0)
        return NULL;
    uint64_t at = r->from;
    for (size_t i = 0u; i < px->n; i++) {
        px->at[i] = at;
        at += px->points[i];
        px->squares += i == 0u || px->cell[i] >> 4 != px->cell[i - 1u] >> 4;
    }
    px->at[px->n] = at;
    if (at != r->to) {
        (void)corrupt(c, "a tile's pixels don't have all of its points", t->name);
        return NULL;
    }
    if (r->e != NULL && !gpt2_verified_test(c->g, c->g->pidx_cuts_verified, r->entry)) {
        if (check_cuts(c, t, px) != 0)
            return NULL;
        bitset_set(c->g->pidx_cuts_verified, r->entry);
    }
    return px;
}

SMALL int gpt2_tile_range(struct gpt2_cursor *c, unsigned zoom, uint32_t x, uint32_t y, uint64_t *from, uint64_t *to)
{
    struct tile t;
    struct range r = {0};
    if (tile_of(zoom, x, y, &t) != 0)
        return gpt2_cursor_fail(c, GPT2_E_ARG, 0, "invalid tile address", zoom);
    if (c->g->header.count != 0u && range_of(c, &t, &r) != 0)
        return -1;
    *from = r.from;
    *to = r.to;
    return 0;
}

SMALL int gpt2_tile_pixels(struct gpt2_cursor *c, unsigned zoom, uint32_t x, uint32_t y, int (*fn)(void *ctx, uint64_t a, uint64_t b, uint32_t pixel), void *ctx)
{
    struct tile t;
    struct range r = {0};
    if (tile_of(zoom, x, y, &t) != 0)
        return gpt2_cursor_fail(c, GPT2_E_ARG, 0, "invalid tile address", zoom);
    if (c->g->header.count == 0u)
        return 0;
    if (range_of(c, &t, &r) != 0)
        return -1;
    if (r.from == r.to || pixels_absent(c->g, &r))
        return 0;
    const struct pixels *const px = pixels_of(c, &t, &r);
    int rc = px != NULL ? 0 : -1;
    for (size_t i = 0u; rc == 0 && i < px->n; i++)
        rc = fn(ctx, px->at[i], px->at[i + 1u], morton_cell_to_rowidx(px->cell[i]));
    return rc;
}

static SMALL int points_in_window(struct gpt2_cursor *c, struct wm_cursor *w, const struct tile *t, const struct wm_time_filter *in, uint64_t *counts, uint64_t *points)
{
    const struct gpt2_file *const g = c->g;
    struct range r = {0};
    if (range_of(c, t, &r) != 0)
        return -1;
    const uint64_t from = r.from, to = r.to, all = to - from;
    if (all == 0u || in->empty)
        return 0;
    uint64_t inside = all;
    if (in->active && wm_window_count(w, from, to, in, &inside) != 0)
        return wm_failed(c, w);
    if (inside == 0u && remote_missing == 0u)
        return 0;
    if (pixels_absent(g, &r))
        return 0;
    *points = inside;

    struct times_query q = times_in(g, in, t->low, t->high);
    q.shift = t->shift;
    q.counts = counts;
    q.wm = w;
    if (inside < all && tile_by_time(g, &q, all, r.e)) {
        if (times_walk(c, &q) != 0)
            return -1;
        return q.found == inside ? 0 : corrupt(c, "the points by place and by time disagree", t->name);
    }

    struct pixels *const px = pixels_of(c, t, &r);
    if (px == NULL)
        return -1;
    uint64_t sum = 0u;
    if (inside == all || px->n == 1u) {
        px->points[0] = px->n == 1u ? inside : px->points[0];
        sum = inside;
    } else if (inside < 2u * (uint64_t)px->squares && px->n > 256u) {
        if (count_few(c, w, in, px, counts, &sum) != 0)
            return -1;
        px->n = 0u;
    } else if (wm_window_count_partition(w, px->at, px->n, in, px->points, &sum) != 0) {
        return wm_failed(c, w);
    }
    for (size_t i = 0u; i < px->n; i++)
        counts[morton_cell_to_rowidx(px->cell[i])] = px->points[i];
    return sum == inside ? 0 : corrupt(c, "timed tile pixel total mismatch", t->name);
}

SMALL int gpt2_tile_counts_time(const struct gpt2_file *g, unsigned zoom, uint32_t x, uint32_t y,
                          const struct wm_time_filter *flt, uint64_t counts[GPT2_TILE_PIXELS],
                          uint64_t *points_out, enum gpt2_err_code *err_out)
{
    enum gpt2_err_code err = GPT2_E_ARG;
    int rc = -1;
    struct tile t;
    if (g != NULL && flt != NULL && counts != NULL && points_out != NULL && tile_of(zoom, x, y, &t) == 0 &&
        (!flt->active || g->wm != NULL || g->header.count == 0u)) {
        const int plain = g->header.count == 0u || (!flt->active && (g->wm == NULL || ON_SERVER(g))); /* on a server the timed way needs more pieces */
        const int asks = !plain && flt->active && !flt->empty;
        struct gpt2_cursor *const c = gpt2_cursor_acquire(g);
        struct wm_cursor *const w = asks ? wm_cursor_acquire(g->wm) : NULL;
        memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
        *points_out = 0u;
        err = GPT2_E_NOMEM;
        if (c != NULL && (w != NULL || !asks)) {
            rc = plain ? gpt2_tile_counts(c, zoom, x, y, counts, points_out) : points_in_window(c, w, &t, flt, counts, points_out);
            err = c->err.code;
        }
        if (rc != 0) {
            memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
            *points_out = 0u;
        }
        wm_cursor_release(w);
        gpt2_cursor_release(c);
    }
    if (err_out != NULL)
        *err_out = err;
    return rc;
}
