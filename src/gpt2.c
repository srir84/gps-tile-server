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
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>

#include "cache.h"
#include "geo.h"
#include "import.h"
#include "read_batch.h"
#include "remote.h"
#include "sys.h"
#include "threadctx.h"

#define GPT2_CRC_CHUNK (16u * 1024u * 1024u)
#ifndef GPT2_STAGE_SIZE
#define GPT2_STAGE_SIZE (256u * 1024u)
#endif
#define GPT2_IO_MIN_CAP (256u * 1024u)
#define GPT2_CACHE_SLOTS 4u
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

/* ---- Exact Positioned pread() Helper ---- */

static int pread_exact_fd(int fd, unsigned char *dst, size_t len, uint64_t off, uint64_t file_size,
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
        ssize_t got = sys_pread(fd, dst + done, chunk, (off_t)(off + done));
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
};

int gpt2_slot_epoch(int64_t anchor, uint32_t step, int64_t slot, int64_t *t_epoch_out)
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

int gpt2_compute_epoch_slot(int64_t anchor, uint32_t step, int64_t ts, int64_t *slot_out, int64_t *t_epoch_out)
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

int gpt2_slot_wm_params(int64_t anchor, uint32_t step, int64_t slot, int64_t t_min, int64_t t_max, struct wm_params *out)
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

static void encode_gpt2_header(const struct build_header *h, const struct gpt2_hdr_meta *m,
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
    if (m->version != 0u) {
        uint32_t hcrc = crc32_chunked(0, out, GPT2_HEADER_SIZE);
        store_le32(out + 16, hcrc);
    }
}

static enum tilefile_status decode_gpt2_header(const unsigned char in[GPT2_HEADER_SIZE], uint64_t actual_size,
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
    if ((flags & ~(GPT2_FLAG_WM_TIME | GPT2_FLAG_EPOCH_SLOT | GPT2_FLAG_LOCAL_WM_BASE)) != 0u)
        return TILEFILE_BAD_HEADER;
    if (((flags & GPT2_FLAG_EPOCH_SLOT) != 0u && (flags & GPT2_FLAG_WM_TIME) == 0u) ||
        ((flags & GPT2_FLAG_LOCAL_WM_BASE) != 0u && (flags & GPT2_FLAG_EPOCH_SLOT) == 0u))
        return TILEFILE_BAD_HEADER;
    size_t res_start = (flags & GPT2_FLAG_EPOCH_SLOT) != 0u ? 404u : 380u;
    for (size_t i = res_start; i < GPT2_HEADER_SIZE; i++) {
        if (in[i] != 0u)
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
    uint64_t end_pidx = m->pidx_off + pidx_bytes;

    if ((flags & GPT2_FLAG_WM_TIME) == 0u) {
        if (m->wm_off != 0u || m->wm_bytes != 0u || m->t_epoch_bits != 0u || m->t_step != 0u ||
            m->wm_crc32 != 0u || m->wm_bits != 0u)
            return TILEFILE_BAD_HEADER;
        if (end_pidx != m->file_size)
            return TILEFILE_SIZE_MISMATCH;
    } else {
        if (m->wm_bits == 0u || m->wm_bits > WM_MAX_BITS || m->t_step == 0u)
            return TILEFILE_BAD_HEADER;
        if (h->count == 0u)
            return TILEFILE_CORRUPT;
        if (end_pidx > UINT64_MAX - 63u)
            return TILEFILE_CORRUPT;
        uint64_t want_wm_off = (end_pidx + 63u) & ~UINT64_C(63);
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

struct gpt2_writer {
    FILE *out;
    uint64_t total_points;
    uint64_t pyr_thresh;
    uint64_t block_count;
    uint64_t pushed;
    uint64_t prev_code;
    uint64_t out_pos;
    uint64_t blocks_written;

    uint64_t *first_keys; /* [block_count] */
    uint64_t *block_offs; /* [block_count + 1] */
    uint32_t *block_crcs; /* [block_count] */

    uint64_t *sb_keys;    /* [FOR64_SUPER] */
    unsigned char *sb_buf; /* [FOR64_MAX_SUPER_BYTES] */
    size_t sb_len;

    /* Per-zoom active tile tracker during Phase 1 merge. */
    uint64_t cur_pref[GEO_MAX_ZOOM + 1];
    uint64_t cur_first[GEO_MAX_ZOOM + 1];
    uint64_t cur_cnt[GEO_MAX_ZOOM + 1];
    int have_tile[GEO_MAX_ZOOM + 1];
    struct dense_list dense[GEO_MAX_ZOOM + 1];

    /* Optional Step 21 Wavelet Matrix time index spool & params. */
    int has_wm;
    struct wm_params wm_params;
    struct wm_tmp_factory wm_tmp;
    uint64_t wm_mem_budget;
    FILE *wm_spool;
    unsigned char *wm_spool_buf;
    size_t wm_spool_used;
    uint64_t wm_spool_sum; /* of all buckets */
    int has_epoch_slot;
    int64_t grid_anchor;
    int64_t slot_index;
    int64_t t_data_min;
    uint16_t prev_bucket;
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

uint64_t gpt2_writer_meta_bytes_timed(uint64_t total_points, uint64_t pyr_thresh, uint32_t wm_bits)
{
    return gpt2_writer_meta_bytes(total_points, pyr_thresh) + wm_meta_bytes(total_points, wm_bits) + GPT2_STAGE_SIZE;
}

enum build_status gpt2_writer_start_timed(FILE *out, uint64_t total_points, uint64_t pyr_thresh,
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
    errno = 0;
    w->wm_spool = tmp->open(tmp->ctx);
    int open_err = errno;
    w->wm_spool_buf = sys_malloc(GPT2_STAGE_SIZE);
    if (w->wm_spool == NULL || w->wm_spool_buf == NULL) {
        enum build_status err = w->wm_spool_buf == NULL ? BUILD_NO_MEMORY : BUILD_TEMP_ERROR;
        gpt2_writer_free(w);
        *w_out = NULL;
        if (err == BUILD_TEMP_ERROR && open_err != 0)
            errno = open_err;
        return err;
    }
    w->has_wm = 1;
    w->wm_params = *wm_p;
    w->wm_tmp = *tmp;
    w->wm_mem_budget = mem_budget;
    return BUILD_OK;
}

enum build_status gpt2_writer_start(FILE *out, uint64_t total_points, uint64_t pyr_thresh,
                                    struct gpt2_writer **w_out)
{
    *w_out = NULL;
    if (pyr_thresh == 0)
        pyr_thresh = GPT2_DEFAULT_PYR_THRESH;
    if (out == NULL || pyr_thresh < GPT2_MIN_PYR_THRESH || pyr_thresh > GPT2_MAX_PYR_THRESH)
        return BUILD_WRITE_ERROR;

    uint64_t b = total_points / FOR64_SUPER + (total_points % FOR64_SUPER != 0u ? 1u : 0u);
    if (b > (UINT64_MAX - 8u) / 20u || b >= SIZE_MAX / sizeof(uint64_t))
        return BUILD_NO_MEMORY;

    struct gpt2_writer *w = sys_calloc(1, sizeof *w);
    if (w == NULL)
        return BUILD_NO_MEMORY;
    w->out = out;
    w->total_points = total_points;
    w->pyr_thresh = pyr_thresh;
    w->block_count = b;

    if (b > 0) {
        w->first_keys = sys_malloc((size_t)b * sizeof *w->first_keys);
        w->block_crcs = sys_malloc((size_t)b * sizeof *w->block_crcs);
    }
    w->block_offs = sys_malloc((size_t)(b + 1u) * sizeof *w->block_offs);
    w->sb_keys = sys_malloc(FOR64_SUPER * sizeof *w->sb_keys);
    w->sb_buf = sys_malloc(FOR64_MAX_SUPER_BYTES);
    if ((b > 0 && (w->first_keys == NULL || w->block_crcs == NULL)) || w->block_offs == NULL ||
        w->sb_keys == NULL || w->sb_buf == NULL) {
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
    w->block_offs[0] = GPT2_HEADER_SIZE;
    *w_out = w;
    return BUILD_OK;
}

static enum build_status writer_flush_sb(struct gpt2_writer *w)
{
    if (w->sb_len == 0)
        return BUILD_OK;
    if (w->blocks_written >= w->block_count)
        return BUILD_WRITE_ERROR;
    size_t clen = 0;
    if (for64_encode_super(w->sb_keys, w->sb_len, w->sb_buf, FOR64_MAX_SUPER_BYTES, &clen) != 0)
        return BUILD_WRITE_ERROR;
    if (sys_fwrite(w->sb_buf, 1, clen, w->out) != clen)
        return BUILD_WRITE_ERROR;
    uint64_t b = w->blocks_written++;
    w->first_keys[b] = w->sb_keys[0];
    w->block_offs[b] = w->out_pos;
    w->block_crcs[b] = crc32_chunked(0, w->sb_buf, clen);
    w->out_pos += (uint64_t)clen;
    w->block_offs[b + 1u] = w->out_pos;
    w->sb_len = 0;
    return BUILD_OK;
}

enum build_status gpt2_writer_push(struct gpt2_writer *w, uint64_t code)
{
    if (w->pushed >= w->total_points)
        return BUILD_WRITE_ERROR;
    if (w->pushed > 0 && code < w->prev_code)
        return BUILD_WRITE_ERROR;

    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++) {
        uint64_t pref = z == 0u ? 0u : (code >> (64u - 2u * z));
        if (!w->have_tile[z]) {
            w->have_tile[z] = 1;
            w->cur_pref[z] = pref;
            w->cur_first[z] = w->pushed;
            w->cur_cnt[z] = 1u;
        } else if (pref == w->cur_pref[z]) {
            w->cur_cnt[z]++;
        } else {
            if (w->cur_cnt[z] >= w->pyr_thresh &&
                dense_push(&w->dense[z], w->cur_pref[z], w->cur_first[z], w->cur_cnt[z]) != 0)
                return BUILD_NO_MEMORY;
            w->cur_pref[z] = pref;
            w->cur_first[z] = w->pushed;
            w->cur_cnt[z] = 1u;
        }
    }

    w->sb_keys[w->sb_len++] = code;
    w->prev_code = code;
    w->pushed++;
    if (w->sb_len == FOR64_SUPER)
        return writer_flush_sb(w);
    return BUILD_OK;
}

enum build_status gpt2_writer_push_timed(struct gpt2_writer *w, uint64_t code, uint16_t bucket)
{
    if (w != NULL && w->has_wm && bucket > w->wm_params.max_bucket)
        return BUILD_BAD_TIME;
    if (w != NULL && w->has_wm && w->pushed > 0u && code == w->prev_code && bucket < w->prev_bucket)
        return BUILD_WRITE_ERROR;
    enum build_status st = gpt2_writer_push(w, code);
    if (st != BUILD_OK || !w->has_wm)
        return st;
    w->prev_bucket = bucket;
    if (w->wm_spool_used + 2u > GPT2_STAGE_SIZE) {
        if (sys_fwrite(w->wm_spool_buf, 1, w->wm_spool_used, w->wm_spool) != w->wm_spool_used)
            return BUILD_TEMP_ERROR;
        w->wm_spool_used = 0;
    }
    w->wm_spool_sum += bucket;
    w->wm_spool_buf[w->wm_spool_used++] = (unsigned char)bucket;
    w->wm_spool_buf[w->wm_spool_used++] = (unsigned char)(bucket >> 8);
    return BUILD_OK;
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
    if (b >= w->block_count)
        return -1;
    uint64_t off = w->block_offs[b];
    uint64_t clen = w->block_offs[b + 1u] - off;
    size_t bn = (size_t)(w->total_points - b * FOR64_SUPER < FOR64_SUPER ? w->total_points - b * FOR64_SUPER
                                                                         : FOR64_SUPER);
    if (clen == 0 || clen > FOR64_MAX_SUPER_BYTES)
        return -1;
    memo->blk_id = UINT64_MAX;
    if (pread_exact_fd(memo->fd, memo->raw, (size_t)clen, off, memo->file_limit, NULL, NULL) != 0)
        return -1;
    if (crc32_chunked(0, memo->raw, (size_t)clen) != w->block_crcs[b])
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
static int build_add_child(int fd, uint64_t file_limit, const struct dense_rec *child, uint64_t child_max_pixel,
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

enum build_status gpt2_writer_finish(struct gpt2_writer *w, const struct build_header *stats)
{
    if (w == NULL || stats == NULL || w->pushed != w->total_points || stats->count != w->total_points)
        return BUILD_WRITE_ERROR;

    enum build_status status = writer_flush_sb(w);
    if (status != BUILD_OK)
        return status;
    if (w->blocks_written != w->block_count)
        return BUILD_WRITE_ERROR;

    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++) {
        if (w->have_tile[z] && w->cur_cnt[z] >= w->pyr_thresh &&
            dense_push(&w->dense[z], w->cur_pref[z], w->cur_first[z], w->cur_cnt[z]) != 0)
            return BUILD_NO_MEMORY;
    }

    uint64_t pyr_off = w->out_pos;
    if (sys_fflush(w->out) != 0)
        return BUILD_WRITE_ERROR;

    unsigned char *stage_buf = sys_malloc(GPT2_STAGE_SIZE);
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
    unsigned char tmp8[8];
    for (uint64_t b = 0; b < w->block_count; b++) {
        store_le64(tmp8, w->first_keys[b]);
        if (stage_write(&dir_out, tmp8, 8) != 0) {
            status = BUILD_WRITE_ERROR;
            goto done;
        }
    }
    for (uint64_t b = 0; b <= w->block_count; b++) {
        store_le64(tmp8, w->block_offs[b]);
        if (stage_write(&dir_out, tmp8, 8) != 0) {
            status = BUILD_WRITE_ERROR;
            goto done;
        }
    }
    for (uint64_t b = 0; b < w->block_count; b++) {
        store_le32(tmp8, w->block_crcs[b]);
        if (stage_write(&dir_out, tmp8, 4) != 0) {
            status = BUILD_WRITE_ERROR;
            goto done;
        }
    }
    if (stage_flush(&dir_out) != 0) {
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

    /* Phase 4 (optional Step 21): append Wavelet Matrix time index after pidx. */
    uint32_t hdr_flags = 0u;
    uint64_t wm_off = 0u, wm_bytes = 0u, t_epoch_bits = 0u;
    uint32_t t_step = 0u, wm_crc32 = 0u, wm_bits = 0u;
    if (w->has_wm && w->total_points > 0u) {
        if (w->wm_spool_used > 0u) {
            if (sys_fwrite(w->wm_spool_buf, 1, w->wm_spool_used, w->wm_spool) != w->wm_spool_used) {
                status = BUILD_TEMP_ERROR;
                goto done;
            }
            w->wm_spool_used = 0;
        }
        free(w->wm_spool_buf);
        w->wm_spool_buf = NULL;
        free(blob_buf);
        blob_buf = NULL;
        free(stage_buf);
        stage_buf = NULL;

        /* Align WM section start to a 64-byte cache-line boundary with zero padding. */
        size_t pad = (size_t)((64u - (w->out_pos & 63u)) & 63u);
        if (pad > 0u) {
            unsigned char zeros_pad[64];
            memset(zeros_pad, 0, pad);
            if (sys_fwrite(zeros_pad, 1, pad, w->out) != pad) {
                status = BUILD_WRITE_ERROR;
                goto done;
            }
            w->out_pos += (uint64_t)pad;
        }
        wm_off = w->out_pos;
        uint64_t meta_used = gpt2_writer_meta_bytes_timed(w->total_points, w->pyr_thresh, w->wm_params.wm_bits);
        uint64_t wm_budget = w->wm_mem_budget > meta_used ? w->wm_mem_budget - meta_used : 0u;
        status = wm_write_section(w->out, w->wm_spool, w->total_points, &w->wm_params, &w->wm_tmp, wm_budget,
                                  &w->wm_spool_sum, &wm_bytes, &wm_crc32);
        int wm_errno = errno;
        sys_fclose(w->wm_spool);
        w->wm_spool = NULL;
        if (status != BUILD_OK) {
            errno = wm_errno;
            goto done;
        }
        w->out_pos += wm_bytes;
        int64_t slot_ep = w->wm_params.t_epoch;
        if (w->has_epoch_slot)
            (void)gpt2_slot_epoch(w->grid_anchor, w->wm_params.t_step, w->slot_index, &slot_ep);
        hdr_flags = GPT2_FLAG_WM_TIME | (w->has_epoch_slot ? GPT2_FLAG_EPOCH_SLOT : 0u) |
                    (slot_ep != w->wm_params.t_epoch ? GPT2_FLAG_LOCAL_WM_BASE : 0u);
        t_epoch_bits = (uint64_t)w->wm_params.t_epoch;
        t_step = w->wm_params.t_step;
        wm_bits = w->wm_params.wm_bits;
    }

    /* Phase 3c: seek to 0 and write finalized 512-byte header with header_crc32. */
    struct gpt2_hdr_meta meta = {
        .version = GPT2_VERSION,
        .flags = hdr_flags,
        .pyr_thresh = w->pyr_thresh,
        .block_count = w->block_count,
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

void gpt2_writer_free(struct gpt2_writer *w)
{
    if (w == NULL)
        return;
    free(w->first_keys);
    free(w->block_offs);
    free(w->block_crcs);
    free(w->sb_keys);
    free(w->sb_buf);
    if (w->wm_spool != NULL)
        sys_fclose(w->wm_spool);
    free(w->wm_spool_buf);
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
    uint32_t max_comp;

    unsigned char *dir_buf;      /* single contiguous backing allocation when loaded via fast LE path */
    uint64_t *first_keys;        /* [block_count] */
    uint64_t *block_offs;        /* [block_count + 1] */
    uint32_t *block_crcs;        /* [block_count] */
    struct gpt2_pentry *pidx;    /* [pidx_count], sorted ascending by tile_key */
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
static int make_up_block(struct gpt2_cursor *c, uint64_t b, size_t bn, const unsigned char **raw_out, size_t *len_out, size_t *bn_out);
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
#define make_up_block(c, b, bn, raw_out, len_out, bn_out) (-1)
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

static void gpt2_fp_u64(uint64_t *a, uint64_t *b, uint64_t v)
{
    *a = gpt2_mix64(*a ^ v);
    *b = gpt2_mix64(*b + v + UINT64_C(0x9e3779b97f4a7c15));
}

/* Computes a 128-bit content fingerprint over the validated 512-byte header, every superblock CRC,
 * every pyramid tile CRC/key/len, and every WM chunk CRC/popcount already loaded in RAM (Step 27).
 * Computed on demand in gpt2_header_fingerprint() (called once per dataset at server startup) so
 * single-shot CLI opens (render/count/info) on billion-point datasets pay zero open-time hashing cost. */
static void gpt2_compute_fingerprint(const struct gpt2_file *g, uint64_t *fp1, uint64_t *fp2)
{
    uint64_t a = UINT64_C(14695981039346656037);
    uint64_t b = UINT64_C(0x243f6a8885a308d3);
    for (size_t i = 0; i < GPT2_HEADER_SIZE; i += 8u) {
        uint64_t w = load_le64(g->open_hdr + i);
        gpt2_fp_u64(&a, &b, w);
    }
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
    if (fp1 != NULL)
        *fp1 = gpt2_mix64(a ^ (b >> 13));
    if (fp2 != NULL)
        *fp2 = gpt2_mix64(b ^ (a << 7));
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

static int gpt2_read_source(const struct gpt2_file *g, unsigned char *dst, size_t len, uint64_t off,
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

static const struct gpt2_pentry *find_pidx(const struct gpt2_file *g, uint64_t tile_key, size_t *idx_out)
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
static enum tilefile_status prevalidate_dir_streaming(const struct gpt2_file *g, const struct gpt2_hdr_meta *m,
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
        if (e->comp_len > g->max_comp)
            g->max_comp = e->comp_len;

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
    g->max_comp = GPT2_MAX_PYR_BLOB;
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
    const uint64_t end = timed ? m->wm_off + WM_HEADER_SIZE : g->file_size;
    const uint64_t tables = timed ? wm_tables_bytes(g->header.count, m->wm_bits) : 0u;
    const int first = remote_have(g->remote, g->fd, m->dir_off, end - m->dir_off, 1);
    const int last = tables == 0u || remote_have(g->remote, g->fd, g->file_size - tables, tables, 1);
    return !first || !last;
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

static enum tilefile_status gpt2_open_common(int fd, const unsigned char *buf, uint64_t file_size,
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
    g->max_comp = 0;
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

    if (st == TILEFILE_OK && (meta.flags & GPT2_FLAG_WM_TIME) != 0u) {
        uint64_t end_pidx = meta.pidx_off + meta.pidx_count * GPT2_PENTRY_WIRE_SIZE;
        size_t pad = (size_t)(meta.wm_off - end_pidx);
        if (pad > 0u && !has_sidecar) {
            unsigned char pbuf[64];
            struct gpt2_error io_err = {0};
            if (gpt2_read_source(g, pbuf, pad, end_pidx, &io_err, 0, "wm padding read failed") != 0) {
                st = open_read_status(&io_err);
            } else {
                for (size_t pi = 0; pi < pad; pi++) {
                    if (pbuf[pi] != 0u) {
                        st = TILEFILE_CORRUPT;
                        break;
                    }
                }
                index_wrong(remote, fd, st, noted_before, end_pidx, meta.wm_off);
            }
        }
        if (st == TILEFILE_OK) {
            st = wm_open(fd, buf, file_size, hdr.count, meta.wm_off, meta.wm_bytes, (int64_t)meta.t_epoch_bits,
                         meta.t_step, meta.wm_bits, meta.wm_crc32, &g->wm);
            time_index_wrong(g, &meta, st, noted_before);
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
                        }
                        wm_cursor_free(wc);
                    }
                }
            }
        }
    }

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

void gpt2_close(struct gpt2_file *g)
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

void gpt2_purge_cache_id(const struct gpt2_file *g, uint64_t dataset_id)
{
    if (g != NULL && g->cache != NULL && dataset_id != 0u)
        blkcache_purge(g->cache, dataset_id);
}

int gpt2_verify_open_header(const struct gpt2_file *g)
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

void gpt2_header_fingerprint(const struct gpt2_file *g, uint64_t *fp1, uint64_t *fp2)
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

int gpt2_epoch_slot_info(const struct gpt2_file *g, struct gpt2_epoch_slot *out)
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
 * Per-Query Heap Cursor & Pure-pread() Query Engine
 * ============================================================================ */

struct time_tile_scratch;
static void time_sc_free_sparse(struct time_tile_scratch *sc);

struct sb_slot {
    uint64_t blk_id;
    uint64_t stamp;
    uint32_t n;
    uint32_t raw_len;
    unsigned char *raw; /* validated canonical compressed FOR-64 superblock */
};

#define GPT2_CURSOR_PINS 2u
#define GPT2_PIN_MIN_CACHE (2u * 1024u * 1024u)

struct gpt2_cursor {
    const struct gpt2_file *g;
    uint64_t dataset_id;
    struct sb_slot slot[GPT2_CACHE_SLOTS];
    /* Per-request pinned superblock handles (up to 2, only when cache >= 2 MiB); ALWAYS released
     * in gpt2_cursor_release / gpt2_cursor_free so zero cache pins ever outlive a query. */
    struct blkcache_entry *pin_ent[GPT2_CURSOR_PINS];
    uint64_t pin_blk[GPT2_CURSOR_PINS];
    uint64_t pin_stamp[GPT2_CURSOR_PINS];
    unsigned char *raw_pool;           /* lazily allocated when g->cache == NULL */
    uint64_t *tmp_keys;                /* lazily allocated FOR64_SUPER keys for sparse tile decode */
    struct time_tile_scratch *time_sc; /* lazily allocated whole-tile scratch for timed tile render */
    unsigned char *io;                 /* max(GPT2_IO_MIN_CAP, g->max_comp) bytes on heap */
    size_t io_cap;
    uint64_t clock;
    struct gpt2_error err; /* first error sticks */
    int tls_pooled;
    int in_use;
    struct wm_work_budget *budget; /* optional borrowed work cap (NULL = unlimited) */
};

static void gpt2_cursor_unpin_all(struct gpt2_cursor *c)
{
    for (unsigned i = 0; i < GPT2_CURSOR_PINS; i++) {
        if (c->pin_ent[i] != NULL) {
            blkcache_release(c->pin_ent[i]);
            c->pin_ent[i] = NULL;
            c->pin_blk[i] = UINT64_MAX;
            c->pin_stamp[i] = 0u;
        }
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
    c->dataset_id = atomic_load_explicit(&g->dataset_id, memory_order_acquire);
    c->io_cap = 0u;
    c->io = NULL;
    for (unsigned i = 0; i < GPT2_CACHE_SLOTS; i++) {
        c->slot[i].blk_id = UINT64_MAX;
        c->slot[i].stamp = 0;
        c->slot[i].n = 0;
        c->slot[i].raw_len = 0;
        c->slot[i].raw = NULL;
    }
    for (unsigned i = 0; i < GPT2_CURSOR_PINS; i++)
        c->pin_blk[i] = UINT64_MAX;
    return c;
}

static void time_sc_free(struct time_tile_scratch *sc);

void gpt2_cursor_free(struct gpt2_cursor *c)
{
    if (c == NULL)
        return;
    gpt2_cursor_unpin_all(c);
    free(c->raw_pool);
    free(c->tmp_keys);
    time_sc_free(c->time_sc);
    free(c->io);
    free(c);
}

struct gpt2_cursor *gpt2_cursor_acquire(const struct gpt2_file *g)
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
    c->dataset_id = atomic_load_explicit(&g->dataset_id, memory_order_acquire);
    memset(&c->err, 0, sizeof c->err);
    c->clock = 0;
    for (unsigned i = 0; i < GPT2_CACHE_SLOTS; i++) {
        c->slot[i].blk_id = UINT64_MAX;
        c->slot[i].stamp = 0;
        c->slot[i].n = 0;
        c->slot[i].raw_len = 0;
    }
    c->budget = NULL;
    c->in_use = 1;
    return c;
}

void gpt2_cursor_release(struct gpt2_cursor *c)
{
    if (c == NULL)
        return;
    c->budget = NULL;
    gpt2_cursor_unpin_all(c);
    if (c->tls_pooled) {
        time_sc_free_sparse(c->time_sc);
        c->g = NULL;
        c->dataset_id = 0u;
        c->in_use = 0;
        return;
    }
    gpt2_cursor_free(c);
}

void gpt2_cursor_set_budget(struct gpt2_cursor *c, struct wm_work_budget *budget)
{
    if (c != NULL)
        c->budget = budget;
}

const struct gpt2_error *gpt2_cursor_error(const struct gpt2_cursor *c)
{
    return c != NULL ? &c->err : NULL;
}

static void cursor_set_err(struct gpt2_cursor *c, enum gpt2_err_code code, int sys_errno, const char *what,
                           uint64_t where)
{
    if (c->err.code == GPT2_OK) {
        c->err = (struct gpt2_error){code, sys_errno, what, where};
        if (code != GPT2_E_LIMIT)
            tilefile_record_error("gpt2", what, where, 1, sys_errno);
    }
}

static int gpt2_charge_payload(struct gpt2_cursor *c, uint64_t bytes, uint64_t where)
{
    if (c->budget == NULL)
        return 0;
    if (bytes > c->budget->payload_bytes_left) {
        cursor_set_err(c, GPT2_E_LIMIT, 0, "superblock payload read budget exceeded", where);
        return -1;
    }
    c->budget->payload_bytes_left -= bytes;
    return 0;
}

static int cursor_ensure_raw_pool(struct gpt2_cursor *c)
{
    if (c->raw_pool != NULL)
        return 0;
    c->raw_pool = sys_malloc((size_t)GPT2_CACHE_SLOTS * FOR64_MAX_SUPER_BYTES);
    if (c->raw_pool == NULL) {
        cursor_set_err(c, GPT2_E_NOMEM, ENOMEM, "out of memory allocating superblock slot buffer", 0);
        return -1;
    }
    for (unsigned i = 0; i < GPT2_CACHE_SLOTS; i++)
        c->slot[i].raw = c->raw_pool + (size_t)i * FOR64_MAX_SUPER_BYTES;
    return 0;
}

static int cursor_ensure_io(struct gpt2_cursor *c)
{
    size_t want = c->g->max_comp > GPT2_IO_MIN_CAP ? (size_t)c->g->max_comp : GPT2_IO_MIN_CAP;
    if (c->io != NULL && c->io_cap >= want)
        return 0;
    unsigned char *nio = sys_realloc(c->io, want);
    if (nio == NULL) {
        cursor_set_err(c, GPT2_E_NOMEM, ENOMEM, "out of memory allocating cursor I/O buffer", 0);
        return -1;
    }
    c->io = nio;
    c->io_cap = want;
    return 0;
}

static int cursor_ensure_tmp_keys(struct gpt2_cursor *c)
{
    if (c->tmp_keys != NULL)
        return 0;
    c->tmp_keys = sys_malloc(FOR64_SUPER * sizeof *c->tmp_keys);
    if (c->tmp_keys == NULL) {
        cursor_set_err(c, GPT2_E_NOMEM, ENOMEM, "out of memory allocating superblock decode buffer", 0);
        return -1;
    }
    return 0;
}

static size_t sb_point_count(const struct gpt2_file *g, uint64_t b)
{
    uint64_t rem = g->header.count - b * FOR64_SUPER;
    return rem < FOR64_SUPER ? (size_t)rem : FOR64_SUPER;
}

static unsigned pick_lru_slot(const struct gpt2_cursor *c)
{
    unsigned victim = 0;
    for (unsigned i = 0; i < GPT2_CACHE_SLOTS; i++) {
        if (c->slot[i].blk_id == UINT64_MAX)
            return i;
        if (c->slot[i].stamp < c->slot[victim].stamp)
            victim = i;
    }
    return victim;
}

static struct blkcache_key sb_cache_key_id(uint64_t dataset_id, uint64_t b)
{
    return (struct blkcache_key){
        .dataset_id = dataset_id,
        .chunk_id = b,
        .section = BLKCACHE_GPT2_SB,
        .level = 0u,
    };
}

static struct blkcache_key sb_cache_key(const struct gpt2_file *g, uint64_t b)
{
    return sb_cache_key_id(atomic_load_explicit(&g->dataset_id, memory_order_acquire), b);
}

static struct blkcache_key pyr_cache_key(const struct gpt2_file *g, size_t pe_idx)
{
    return (struct blkcache_key){
        .dataset_id = atomic_load_explicit(&g->dataset_id, memory_order_acquire),
        .chunk_id = (uint64_t)pe_idx,
        .section = BLKCACHE_GPT2_PYR,
        .level = 0u,
    };
}

#ifdef GPSTILES_WASM
/* Stands in for superblock b, which isn't here: as many keys, spread evenly from its first one to the next block's. It stays in
 * its slot until the cursor is given back, so in one run a block is always the same one. */
static int make_up_block(struct gpt2_cursor *c, uint64_t b, size_t bn, const unsigned char **raw_out, size_t *len_out, size_t *bn_out)
{
    const struct gpt2_file *g = c->g;
    if (remote_enough) {
        cursor_set_err(c, GPT2_E_IO, EAGAIN, "superblock isn't here yet", b);
        return -1;
    }
    struct sb_slot *s = NULL;
    for (unsigned i = 0; i < GPT2_CACHE_SLOTS; i++) {
        if (c->slot[i].blk_id == b)
            s = &c->slot[i];
    }
    if (s == NULL) {
        if (cursor_ensure_raw_pool(c) != 0 || cursor_ensure_tmp_keys(c) != 0)
            return -1;
        const uint64_t from = g->first_keys[b], next = b + 1u < g->block_count ? g->first_keys[b + 1u] : largest_code(g);
        for (size_t i = 0u; i < bn; i++)
            c->tmp_keys[i] = from + (next > from ? (next - from) / bn * i : 0u);
        s = &c->slot[pick_lru_slot(c)];
        s->blk_id = UINT64_MAX;
        size_t len = 0u;
        if (for64_encode_super(c->tmp_keys, bn, s->raw, FOR64_MAX_SUPER_BYTES, &len) != 0) {
            cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock can't be made up", b);
            return -1;
        }
        s->blk_id = b;
        s->n = (uint32_t)bn;
        s->raw_len = (uint32_t)len;
    }
    s->stamp = ++c->clock;
    if (raw_out != NULL)
        *raw_out = s->raw;
    if (len_out != NULL)
        *len_out = s->raw_len;
    if (bn_out != NULL)
        *bn_out = bn;
    return 0;
}
#endif

/* Fetches verified canonical compressed FOR-64 bytes for superblock `b`.
 * Lifetime contract:
 * - When `allow_cursor_pin != 0` and `g->cache != NULL` (>= 2 MiB), `*raw_out` may be borrowed
 *   from `c->pin_ent[]` (`*pin_out == NULL`); it stays valid ONLY until the next
 *   `sb_fetch_verified()` or `gpt2_cursor_release()` on `c`.
 * - When `allow_cursor_pin == 0` and `g->cache != NULL`, `*pin_out` ALWAYS returns an independent
 *   refcounted cache handle safe across arbitrary re-entrant callbacks until `blkcache_release()`.
 * - When `g->cache == NULL`, `*raw_out` points into `c->slot[]` and is invalidated if another
 *   `sb_fetch_verified()` on `c` displaces that slot. */
static int sb_fetch_verified(struct gpt2_cursor *c, uint64_t b, int allow_cursor_pin,
                             const unsigned char **raw_out, size_t *len_out, size_t *bn_out,
                             struct blkcache_entry **pin_out)
{
    *pin_out = NULL;
    const struct gpt2_file *g = c->g;
    if (b >= g->block_count) {
        cursor_set_err(c, GPT2_E_ARG, 0, "superblock index out of range", b);
        return -1;
    }
    size_t bn = sb_point_count(g, b);
    if (block_absent(g, b))
        return make_up_block(c, b, bn, raw_out, len_out, bn_out);
    uint64_t off = g->block_offs[b];
    uint64_t clen = g->block_offs[b + 1u] - off;

    struct blkcache *cache = gpt2_active_cache(g);
    if (cache != NULL) {
        int use_pins = allow_cursor_pin && blkcache_capacity_bytes(cache) >= GPT2_PIN_MIN_CACHE;
        if (use_pins) {
            for (unsigned i = 0; i < GPT2_CURSOR_PINS; i++) {
                if (c->pin_ent[i] != NULL && c->pin_blk[i] == b) {
                    if (blkcache_payload_bytes(c->pin_ent[i]) != (size_t)clen) {
                        cursor_set_err(c, GPT2_E_CORRUPT, 0, "cached superblock length mismatch", b);
                        return -1;
                    }
                    c->pin_stamp[i] = ++c->clock;
                    tilefile_explain_inc_cache_hits(1u);
                    if (raw_out != NULL)
                        *raw_out = (const unsigned char *)blkcache_data(c->pin_ent[i]);
                    if (len_out != NULL)
                        *len_out = blkcache_payload_bytes(c->pin_ent[i]);
                    if (bn_out != NULL)
                        *bn_out = bn;
                    *pin_out = NULL; /* borrowed from cursor's request pin slot */
                    return 0;
                }
            }
        }
        struct blkcache_key key = sb_cache_key(g, b);
        struct blkcache_entry *ent = blkcache_get(cache, key);
        if (ent != NULL) {
            if (blkcache_payload_bytes(ent) != (size_t)clen) {
                blkcache_release(ent);
                cursor_set_err(c, GPT2_E_CORRUPT, 0, "cached superblock length mismatch", b);
                return -1;
            }
            tilefile_explain_inc_cache_hits(1u);
            if (raw_out != NULL)
                *raw_out = (const unsigned char *)blkcache_data(ent);
            if (len_out != NULL)
                *len_out = blkcache_payload_bytes(ent);
            if (bn_out != NULL)
                *bn_out = bn;
            if (use_pins) {
                unsigned victim = (c->pin_ent[0] == NULL || c->pin_stamp[0] <= c->pin_stamp[1]) ? 0u : 1u;
                blkcache_release(c->pin_ent[victim]);
                c->pin_ent[victim] = ent;
                c->pin_blk[victim] = b;
                c->pin_stamp[victim] = ++c->clock;
                *pin_out = NULL;
            } else {
                *pin_out = ent;
            }
            return 0;
        }
        if (clen == 0u || clen > FOR64_MAX_SUPER_BYTES) {
            cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock length out of bounds", b);
            return -1;
        }
        if (gpt2_charge_payload(c, clen, b) != 0)
            return -1;
        ent = blkcache_alloc((size_t)clen);
        if (ent == NULL) {
            cursor_set_err(c, GPT2_E_NOMEM, ENOMEM, "out of memory allocating superblock cache entry", b);
            return -1;
        }
        unsigned char *dst = (unsigned char *)blkcache_data_mut(ent);
        if (gpt2_read_source(g, dst, (size_t)clen, off, &c->err, b, "superblock read failed") != 0) {
            blkcache_release(ent);
            return -1;
        }
        tilefile_explain_inc_chunk_reads(1u);
        tilefile_explain_inc_bytes_crc(clen);
        if (crc32_chunked(0, dst, (size_t)clen) != g->block_crcs[b]) {
            remote_wrong(g->fd, off, clen);
            blkcache_release(ent);
            cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock CRC-32 mismatch", b);
            return -1;
        }
        uint64_t first_k = 0, last_k = 0;
        if (for64_validate_super(dst, (size_t)clen, bn, &first_k, &last_k) != 0) {
            blkcache_release(ent);
            cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock FOR-64 decode failed", b);
            return -1;
        }
        if (first_k != g->first_keys[b] ||
            (b + 1u < g->block_count && last_k > g->first_keys[b + 1u])) {
            blkcache_release(ent);
            cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock directory boundary mismatch", b);
            return -1;
        }
        bitset_set(g->sb_verified, b);
        int admitted = 0;
        ent = blkcache_put(cache, key, ent, 1, &admitted);
        if (admitted)
            gpt2_fadvise_dontneed(g, off, (size_t)clen);
        if (raw_out != NULL)
            *raw_out = (const unsigned char *)blkcache_data(ent);
        if (len_out != NULL)
            *len_out = blkcache_payload_bytes(ent);
        if (bn_out != NULL)
            *bn_out = bn;
        if (use_pins) {
            unsigned victim = (c->pin_ent[0] == NULL || c->pin_stamp[0] <= c->pin_stamp[1]) ? 0u : 1u;
            blkcache_release(c->pin_ent[victim]);
            c->pin_ent[victim] = ent;
            c->pin_blk[victim] = b;
            c->pin_stamp[victim] = ++c->clock;
            *pin_out = NULL;
        } else {
            *pin_out = ent;
        }
        return 0;
    }

    for (unsigned i = 0; i < GPT2_CACHE_SLOTS; i++) {
        if (c->slot[i].blk_id == b) {
            c->slot[i].stamp = ++c->clock;
            if (raw_out != NULL)
                *raw_out = c->slot[i].raw;
            if (len_out != NULL)
                *len_out = c->slot[i].raw_len;
            if (bn_out != NULL)
                *bn_out = c->slot[i].n;
            return 0;
        }
    }
    if (clen == 0u || clen > FOR64_MAX_SUPER_BYTES) {
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock length out of bounds", b);
        return -1;
    }
    if (gpt2_charge_payload(c, clen, b) != 0)
        return -1;
    if (cursor_ensure_raw_pool(c) != 0)
        return -1;
    unsigned victim = pick_lru_slot(c);
    struct sb_slot *s = &c->slot[victim];
    ++c->clock; /* bump before clobbering slot so re-entrant gpt2_scan detects even a failed fetch */
    s->blk_id = UINT64_MAX;
    if (gpt2_read_source(g, s->raw, (size_t)clen, off, &c->err, b, "superblock read failed") != 0)
        return -1;
    tilefile_explain_inc_chunk_reads(1u);
    tilefile_explain_inc_bytes_crc(clen);
    if (crc32_chunked(0, s->raw, (size_t)clen) != g->block_crcs[b]) {
        remote_wrong(g->fd, off, clen);
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock CRC-32 mismatch", b);
        return -1;
    }
    uint64_t first_k = 0, last_k = 0;
    if (for64_validate_super(s->raw, (size_t)clen, bn, &first_k, &last_k) != 0) {
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock FOR-64 decode failed", b);
        return -1;
    }
    if (first_k != g->first_keys[b] ||
        (b + 1u < g->block_count && last_k > g->first_keys[b + 1u])) {
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock directory boundary mismatch", b);
        return -1;
    }
    bitset_set(g->sb_verified, b);
    s->blk_id = b;
    s->n = (uint32_t)bn;
    s->raw_len = (uint32_t)clen;
    s->stamp = ++c->clock;
    if (raw_out != NULL)
        *raw_out = s->raw;
    if (len_out != NULL)
        *len_out = (size_t)clen;
    if (bn_out != NULL)
        *bn_out = bn;
    return 0;
}

int gpt2_read_code(struct gpt2_cursor *c, uint64_t i, uint64_t *code_out)
{
    if (c == NULL || code_out == NULL || i >= c->g->header.count) {
        if (c != NULL)
            cursor_set_err(c, GPT2_E_ARG, 0, "point index out of range", i);
        return -1;
    }
    uint64_t b = i / FOR64_SUPER;
    const unsigned char *raw = NULL;
    size_t clen = 0, bn = 0;
    struct blkcache_entry *pin = NULL;
    if (sb_fetch_verified(c, b, 1, &raw, &clen, &bn, &pin) != 0)
        return -1;
    size_t off = (size_t)(i - b * FOR64_SUPER);
    if (off >= bn) {
        blkcache_release(pin);
        return -1;
    }
    uint64_t sb_keys[FOR64_BLOCK];
    size_t m = 0;
    int rc = for64_decode_subblock(raw, clen, bn, off / FOR64_BLOCK, sb_keys, &m);
    blkcache_release(pin);
    if (rc != 0 || (off % FOR64_BLOCK) >= m) {
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock FOR-64 sub-block decode failed", b);
        return -1;
    }
    *code_out = sb_keys[off % FOR64_BLOCK];
    return 0;
}

int gpt2_lower_bound(struct gpt2_cursor *c, uint64_t lo, uint64_t hi, uint64_t value,
                     uint64_t *out_idx, uint64_t *comparisons)
{
    if (c == NULL || out_idx == NULL)
        return -1;
    const struct gpt2_file *g = c->g;
    if (hi > g->header.count)
        hi = g->header.count;
    if (lo >= hi) {
        *out_idx = hi;
        return 0;
    }

    uint64_t probes = 0;
    uint64_t s_lo = lo / FOR64_SUPER;
    uint64_t s_hi = (hi - 1u) / FOR64_SUPER;

    if (value > 0u)
        need_first_keys(g, s_lo, s_hi, value - 1u);

    /* Find first superblock j in [s_lo, s_hi] with first_keys[j] >= value (pure RAM, 0 I/O). */
    uint64_t sl = s_lo, sr = s_hi + 1u;
    while (sl < sr) {
        uint64_t mid = sl + (sr - sl) / 2u;
        probes++;
        if (g->first_keys[mid] < value)
            sl = mid + 1u;
        else
            sr = mid;
    }
    if (sl == s_lo) {
        /* Verify first_keys[s_lo] against superblock s_lo once (cached in sb_verified) so a
         * forged directory key cannot silently hide points strictly below first_keys[s_lo]. */
        if (!gpt2_verified_test(g, g->sb_verified, s_lo)) {
            struct blkcache_entry *pin = NULL;
            if (sb_fetch_verified(c, s_lo, 1, NULL, NULL, NULL, &pin) != 0)
                return -1;
            blkcache_release(pin);
        }
        if (comparisons != NULL)
            *comparisons += probes;
        *out_idx = lo;
        return 0;
    }

    /* Candidate lies in superblock b = sl - 1 (handles duplicate runs crossing boundary). */
    uint64_t b = sl - 1u;
    const unsigned char *raw = NULL;
    size_t clen = 0, bn = 0;
    struct blkcache_entry *pin = NULL;
    if (sb_fetch_verified(c, b, 1, &raw, &clen, &bn, &pin) != 0)
        return -1;

    uint64_t b_start = b * FOR64_SUPER;
    uint64_t b_end = b_start + bn;
    size_t l = lo > b_start ? (size_t)(lo - b_start) : 0u;
    size_t r = hi < b_end ? (size_t)(hi - b_start) : bn;
    size_t local_idx = r;
    int rc = for64_lower_bound(raw, clen, bn, l, r, value, &local_idx, &probes);
    blkcache_release(pin);
    if (rc != 0) {
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock FOR-64 lower_bound failed", b);
        return -1;
    }
    if (comparisons != NULL)
        *comparisons += probes;
    if (b_start + local_idx < b_end) {
        *out_idx = b_start + local_idx;
    } else {
        if (sl <= s_hi && !gpt2_verified_test(g, g->sb_verified, sl)) {
            struct blkcache_entry *spin = NULL;
            if (sb_fetch_verified(c, sl, 1, NULL, NULL, NULL, &spin) != 0)
                return -1;
            blkcache_release(spin);
        }
        *out_idx = sl <= s_hi ? sl * FOR64_SUPER : hi;
    }
    return 0;
}

int gpt2_scan(struct gpt2_cursor *c, uint64_t first, uint64_t end,
              int (*fn)(const uint64_t *keys, size_t n, void *ctx), void *ctx)
{
    if (c == NULL || fn == NULL)
        return -1;
    const struct gpt2_file *g = c->g;
    if (end > g->header.count)
        end = g->header.count;
    if (first >= end)
        return 0;

    uint64_t pos = first;
    while (pos < end) {
        uint64_t b = pos / FOR64_SUPER;
        const unsigned char *raw = NULL;
        size_t clen = 0, bn = 0;
        struct blkcache_entry *pin = NULL;
        /* allow_cursor_pin=0: always hold an independent refcounted cache pin across fn(). */
        if (sb_fetch_verified(c, b, 0, &raw, &clen, &bn, &pin) != 0)
            return -1;
        uint64_t sb_start = b * FOR64_SUPER;
        size_t off = (size_t)(pos - sb_start);
        size_t avail = bn - off;
        uint64_t rem = end - pos;
        size_t take = rem < avail ? (size_t)rem : avail;
        size_t end_off = off + take;

        /* Decode ONLY the 64-key sub-blocks overlapping [off, end_off) on the stack. */
        size_t cur_off = off;
        while (cur_off < end_off) {
            size_t sub_idx = cur_off / FOR64_BLOCK;
            size_t in_sub = cur_off % FOR64_BLOCK;
            uint64_t sb_keys[FOR64_BLOCK];
            size_t m = 0;
            if (for64_decode_subblock(raw, clen, bn, sub_idx, sb_keys, &m) != 0 || in_sub >= m) {
                blkcache_release(pin);
                cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock FOR-64 sub-block decode failed", b);
                return -1;
            }
            size_t sub_avail = m - in_sub;
            size_t sub_take = (end_off - cur_off) < sub_avail ? (end_off - cur_off) : sub_avail;
            uint64_t clk_before = c->clock;
            if (fn(sb_keys + in_sub, sub_take, ctx) != 0) {
                blkcache_release(pin);
                return 1;
            }
            cur_off += sub_take;
            /* On uncached mode (or cache bypass), if a re-entrant callback used this cursor, re-acquire slot `b`. */
            if (cur_off < end_off && pin == NULL && c->clock != clk_before) {
                if (sb_fetch_verified(c, b, 0, &raw, &clen, &bn, &pin) != 0)
                    return -1;
            }
        }
        blkcache_release(pin);
        pos += (uint64_t)take;
    }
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

/* Lazily allocated ONLY if an ultra-sparse tile (tile_total < 2 * nb4) runs 4x4 -> 1x1 pruning. */
struct time_tile_sparse {
    struct wm_interval iv[GPT2_TILE_PIXELS];
    uint64_t wm_cnt[GPT2_TILE_PIXELS];
    struct wm_interval b4_iv[4096];
    uint64_t b4_cnt[4096];
    uint32_t b4_start[4096];
    uint32_t b4_end[4096];
};

struct time_tile_scratch {
    uint16_t cells[GPT2_TILE_PIXELS];            /* non-empty Morton cells [0..ne) */
    uint16_t row_idx[GPT2_TILE_PIXELS];          /* row-major (py << 8) | px per occupied cell */
    uint64_t raw_cnt[GPT2_TILE_PIXELS];          /* unfiltered point counts per occupied cell */
    uint64_t pts[GPT2_TILE_PIXELS + 1u];         /* contiguous partition endpoints (direct 1x1 path) */
    struct time_tile_sparse *sparse;             /* NULL until first ultra-sparse 4x4 -> 1x1 tile */
};

static void time_sc_free_sparse(struct time_tile_scratch *sc)
{
    if (sc == NULL)
        return;
    free(sc->sparse);
    sc->sparse = NULL;
}

static void time_sc_free(struct time_tile_scratch *sc)
{
    if (sc == NULL)
        return;
    free(sc->sparse);
    free(sc);
}

/* Shared canonical pyramid blob decoder (preserves all 7 structural & CRC-32 invariants).
 * - When row_counts != NULL: scatters directly into row-major counts[256*256] (untimed render).
 * - When row_counts == NULL: populates compact Morton pairs, row_idx, prefix pts[], and nb4 in 1 pass. */
static int decode_pyr_blob(struct gpt2_cursor *c, unsigned zoom, const struct gpt2_pentry *e,
                           const unsigned char *blob, uint64_t *row_counts, struct time_tile_scratch *sc,
                           uint64_t tile_lo, size_t *ne_out, size_t *nb4_out, int check_crc)
{
    if (check_crc) {
        tilefile_explain_inc_bytes_crc((uint64_t)e->comp_len);
        if (crc32_chunked(0, blob, e->comp_len) != e->crc32) {
            remote_wrong(c->g->fd, e->file_off, e->comp_len);
            cursor_set_err(c, GPT2_E_CORRUPT, 0, "pyramid tile CRC-32 mismatch", e->tile_key);
            return -1;
        }
    }
    uint64_t max_pix = c->g->header.max_pixel_count[zoom];
    const unsigned char *p = blob;
    const unsigned char *end = blob + e->comp_len;
    uint32_t cell = 0;
    uint64_t sum = 0;
    size_t ne = 0;
    size_t nb4 = 0;
    uint16_t prev_b4 = UINT16_MAX;
    int prev_zero = 0;
    if (sc != NULL)
        sc->pts[0] = tile_lo;

    while (cell < GPT2_TILE_PIXELS) {
        uint64_t tok = 0;
        if (decode_leb128(&p, end, &tok) != 0 || tok < 2u) {
            cursor_set_err(c, GPT2_E_CORRUPT, 0, "pyramid blob corrupt LEB128", e->tile_key);
            return -1;
        }
        if (tok & 1u) {
            if (prev_zero) {
                cursor_set_err(c, GPT2_E_CORRUPT, 0, "pyramid blob consecutive zero runs", e->tile_key);
                return -1;
            }
            uint64_t run = tok >> 1;
            if (run == 0 || run > (uint64_t)(GPT2_TILE_PIXELS - cell)) {
                cursor_set_err(c, GPT2_E_CORRUPT, 0, "pyramid blob zero run overflow", e->tile_key);
                return -1;
            }
            cell += (uint32_t)run;
            prev_zero = 1;
        } else {
            uint64_t val = tok >> 1;
            if (val == 0 || val > max_pix || val > e->tile_points - sum) {
                cursor_set_err(c, GPT2_E_CORRUPT, 0, "pyramid blob count out of bounds", e->tile_key);
                return -1;
            }
            sum += val;
            if (row_counts != NULL) {
                row_counts[morton_cell_to_rowidx((uint16_t)cell)] = val;
            } else {
                uint16_t c16 = (uint16_t)cell;
                sc->cells[ne] = c16;
                sc->row_idx[ne] = morton_cell_to_rowidx(c16);
                sc->raw_cnt[ne] = val;
                sc->pts[ne + 1u] = tile_lo + sum;
                ne++;
                uint16_t b4 = (uint16_t)(c16 >> 4);
                if (b4 != prev_b4) {
                    nb4++;
                    prev_b4 = b4;
                }
            }
            cell++;
            prev_zero = 0;
        }
    }
    if (p != end || sum != e->tile_points) {
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "pyramid blob size or total mismatch", e->tile_key);
        return -1;
    }
    if (ne_out != NULL)
        *ne_out = ne;
    if (nb4_out != NULL)
        *nb4_out = nb4;
    return 0;
}

/* Shared checked-data cache / pread() pyramid blob loader used by both untimed and timed renders. */
static int gpt2_load_pyr_blob(struct gpt2_cursor *c, unsigned zoom, size_t pe_idx, const struct gpt2_pentry *pe,
                              uint64_t tile_key, uint64_t *row_counts, struct time_tile_scratch *sc,
                              uint64_t tile_lo, size_t *ne_out, size_t *nb4_out)
{
    const struct gpt2_file *g = c->g;
    struct blkcache *cache = gpt2_active_cache(g);
    if (cache != NULL && blkcache_entry_bytes(pe->comp_len) <= blkcache_shard_cap_bytes(cache)) {
        struct blkcache_key pkey = pyr_cache_key(g, pe_idx);
        struct blkcache_entry *ent = blkcache_get(cache, pkey);
        if (ent != NULL) {
            if (blkcache_payload_bytes(ent) != pe->comp_len) {
                blkcache_release(ent);
                cursor_set_err(c, GPT2_E_CORRUPT, 0, "cached pyramid blob length mismatch", tile_key);
                return -1;
            }
            tilefile_explain_inc_cache_hits(1u);
            int drc = decode_pyr_blob(c, zoom, pe, (const unsigned char *)blkcache_data(ent), row_counts, sc,
                                      tile_lo, ne_out, nb4_out, 0);
            blkcache_release(ent);
            return drc;
        }
        ent = blkcache_alloc(pe->comp_len);
        if (ent == NULL) {
            cursor_set_err(c, GPT2_E_NOMEM, ENOMEM, "out of memory allocating pyramid cache entry", tile_key);
            return -1;
        }
        unsigned char *dst = (unsigned char *)blkcache_data_mut(ent);
        if (gpt2_read_source(g, dst, pe->comp_len, pe->file_off, &c->err, tile_key,
                             "pyramid tile read failed") != 0) {
            blkcache_release(ent);
            return -1;
        }
        tilefile_explain_inc_chunk_reads(1u);
        if (decode_pyr_blob(c, zoom, pe, dst, row_counts, sc, tile_lo, ne_out, nb4_out, 1) != 0) {
            blkcache_release(ent);
            return -1;
        }
        int admitted = 0;
        (void)blkcache_put(cache, pkey, ent, 0, &admitted);
        if (admitted)
            gpt2_fadvise_dontneed(g, pe->file_off, pe->comp_len);
        return 0;
    }
    if (cursor_ensure_io(c) != 0)
        return -1;
    if (pe->comp_len > c->io_cap) {
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "pyramid blob exceeds cursor capacity", tile_key);
        return -1;
    }
    if (gpt2_read_source(g, c->io, pe->comp_len, pe->file_off, &c->err, tile_key,
                         "pyramid tile read failed") != 0)
        return -1;
    tilefile_explain_inc_chunk_reads(1u);
    return decode_pyr_blob(c, zoom, pe, c->io, row_counts, sc, tile_lo, ne_out, nb4_out, 1);
}

static int verify_and_decode_sb_keys(struct gpt2_cursor *c, uint64_t k, const unsigned char *raw, size_t clen,
                                     size_t *bn_out)
{
    const struct gpt2_file *g = c->g;
    size_t bn = sb_point_count(g, k);
    tilefile_explain_inc_bytes_crc((uint64_t)clen);
    if (crc32_chunked(0, raw, clen) != g->block_crcs[k]) {
        remote_wrong(g->fd, g->block_offs[k], clen);
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock CRC-32 mismatch", k);
        return -1;
    }
    if (for64_decode_super(raw, clen, bn, c->tmp_keys) != 0) {
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock FOR-64 decode failed", k);
        return -1;
    }
    if (c->tmp_keys[0] != g->first_keys[k] ||
        (k + 1u < g->block_count && c->tmp_keys[bn - 1u] > g->first_keys[k + 1u])) {
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock directory boundary mismatch", k);
        return -1;
    }
    bitset_set(g->sb_verified, k);
    *bn_out = bn;
    return 0;
}

int gpt2_tile_counts(struct gpt2_cursor *c, unsigned zoom, uint32_t x, uint32_t y,
                     uint64_t counts[GPT2_TILE_PIXELS], uint64_t *points_out)
{
    if (c == NULL || counts == NULL || points_out == NULL || zoom > GEO_MAX_ZOOM ||
        ((uint64_t)x >> zoom) != 0u || ((uint64_t)y >> zoom) != 0u) {
        if (c != NULL)
            cursor_set_err(c, GPT2_E_ARG, 0, "invalid tile address", zoom);
        return -1;
    }
    memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
    *points_out = 0;
    const struct gpt2_file *g = c->g;
    if (g->header.count == 0)
        return 0;

    uint64_t low = zoom == 0u ? 0u : geo_code((uint32_t)((uint64_t)x << (32u - zoom)),
                                              (uint32_t)((uint64_t)y << (32u - zoom)));
    uint64_t high = zoom == 0u ? UINT64_MAX : (low | (UINT64_MAX >> (2u * zoom)));
    uint64_t prefix = zoom == 0u ? 0u : (low >> (64u - 2u * zoom));
    uint64_t tile_key = ((uint64_t)zoom << 48) | prefix;

    /* Fast path 1: dense tile hit in sparse pyramid -> exact boundary count verified & cached on
     * first use (so render X-Points can never disagree with count), then cache hit or 1 pread(). */
    size_t pe_idx = 0;
    const struct gpt2_pentry *pe = find_pidx(g, tile_key, &pe_idx);
    if (pe != NULL) {
        if (!gpt2_verified_test(g, g->pidx_verified, pe_idx)) {
            uint64_t exact = g->header.count;
            if (zoom > 0u) {
                uint64_t idx_lo = 0, idx_hi = g->header.count;
                if (gpt2_lower_bound(c, 0u, g->header.count, low, &idx_lo, NULL) != 0)
                    return -1;
                if (high < UINT64_MAX &&
                    gpt2_lower_bound(c, idx_lo, g->header.count, high + 1u, &idx_hi, NULL) != 0)
                    return -1;
                exact = idx_hi - idx_lo;
            }
            if (exact != pe->tile_points) {
                cursor_set_err(c, GPT2_E_CORRUPT, 0, "pyramid tile point count disagrees with superblocks",
                               tile_key);
                return -1;
            }
            bitset_set(g->pidx_verified, pe_idx);
        }
        if (blob_absent(g, pe))
            return 0;
        if (gpt2_load_pyr_blob(c, zoom, pe_idx, pe, tile_key, counts, NULL, 0u, NULL, NULL) != 0) {
            memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
            return -1;
        }
        *points_out = pe->tile_points;
        return 0;
    }

    /* Fast path 2: sparse tile (< pyr_thresh pts) -> find overlapping superblocks via first_keys[]. */
    if (tile_ends_absent(g, low, high) || TILE_UNKNOWN(pe_idx))
        return 0;
    uint64_t nb = g->block_count;
    uint64_t bl = 0, br = nb;
    while (bl < br) {
        uint64_t mid = bl + (br - bl) / 2u;
        if (g->first_keys[mid] < low)
            bl = mid + 1u;
        else
            br = mid;
    }
    uint64_t s_lo = bl > 0 ? bl - 1u : 0u;

    uint64_t ul = s_lo, ur = nb;
    while (ul < ur) {
        uint64_t mid = ul + (ur - ul) / 2u;
        if (g->first_keys[mid] <= high)
            ul = mid + 1u;
        else
            ur = mid;
    }
    if (ul == 0u) {
        if (!gpt2_verified_test(g, g->sb_verified, 0u)) {
            struct blkcache_entry *pin = NULL;
            if (sb_fetch_verified(c, 0u, 1, NULL, NULL, NULL, &pin) != 0)
                return -1;
            blkcache_release(pin);
        }
        return 0; /* all points lie strictly after this tile */
    }
    uint64_t s_hi = ul - 1u;
    if (s_hi < s_lo) {
        if (!gpt2_verified_test(g, g->sb_verified, s_lo)) {
            struct blkcache_entry *pin = NULL;
            if (sb_fetch_verified(c, s_lo, 1, NULL, NULL, NULL, &pin) != 0)
                return -1;
            blkcache_release(pin);
        }
        return 0;
    }

    /* Theorem: a tile with < T points overlaps at most floor((T - 2) / 4096) + 2 superblocks
     * including a predecessor block for duplicate-boundary safety. More proves a missing pyramid
     * entry and prevents an unbounded scan on a crafted file. */
    uint64_t max_sbs = (g->pyr_thresh - 2u) / FOR64_SUPER + 2u;
    if (s_hi - s_lo + 1u > max_sbs) {
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "dense tile missing from pyramid", tile_key);
        return -1;
    }
    if (blocks_absent(g, s_lo, s_hi))
        return 0;

    unsigned shift = 24u - zoom;
    uint64_t total = 0;
    struct blkcache *cache = gpt2_active_cache(g);
    if (cache != NULL) {
        uint64_t snap_ds_id = atomic_load_explicit(&g->dataset_id, memory_order_acquire);
        struct blkcache_entry *prefetched = NULL;
        uint64_t prefetched_b = UINT64_MAX;
        uint64_t b = s_lo;
        while (b <= s_hi) {
            struct blkcache_entry *ent = NULL;
            if (prefetched != NULL && prefetched_b == b) {
                ent = prefetched;
                prefetched = NULL;
                prefetched_b = UINT64_MAX;
            } else if (gpt2_active_cache(g) == cache &&
                       atomic_load_explicit(&g->dataset_id, memory_order_acquire) == snap_ds_id) {
                ent = blkcache_get(cache, sb_cache_key_id(snap_ds_id, b));
            }
            if (ent != NULL) {
                size_t want_clen = (size_t)(g->block_offs[b + 1u] - g->block_offs[b]);
                if (blkcache_payload_bytes(ent) != want_clen) {
                    blkcache_release(ent);
                    blkcache_release(prefetched);
                    memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
                    cursor_set_err(c, GPT2_E_CORRUPT, 0, "cached superblock length mismatch", b);
                    return -1;
                }
                tilefile_explain_inc_cache_hits(1u);
                const unsigned char *raw = (const unsigned char *)blkcache_data(ent);
                size_t clen = want_clen;
                size_t bn = sb_point_count(g, b);
                size_t first_idx = bn;
                if (for64_lower_bound(raw, clen, bn, 0u, bn, low, &first_idx, NULL) != 0) {
                    blkcache_release(ent);
                    blkcache_release(prefetched);
                    memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
                    cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock FOR-64 lower_bound failed", b);
                    return -1;
                }
                size_t nsb = (bn + FOR64_BLOCK - 1u) / FOR64_BLOCK;
                int done_block = 0;
                for (size_t sub = first_idx / FOR64_BLOCK; sub < nsb && !done_block; sub++) {
                    uint64_t sb_keys[FOR64_BLOCK];
                    size_t m = 0;
                    if (for64_decode_subblock(raw, clen, bn, sub, sb_keys, &m) != 0) {
                        blkcache_release(ent);
                        blkcache_release(prefetched);
                        memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
                        cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock FOR-64 sub-block decode failed", b);
                        return -1;
                    }
                    if (sb_keys[0] > high)
                        break;
                    size_t i0 = (sub == first_idx / FOR64_BLOCK) ? (first_idx % FOR64_BLOCK) : 0u;
                    for (size_t i = i0; i < m; i++) {
                        uint64_t code = sb_keys[i];
                        if (code > high) {
                            done_block = 1;
                            break;
                        }
                        uint32_t wx = 0, wy = 0;
                        geo_split(code, &wx, &wy);
                        counts[(((wy >> shift) & 0xFFu) << 8) | ((wx >> shift) & 0xFFu)]++;
                        total++;
                    }
                }
                blkcache_release(ent);
                b++;
                continue;
            }

            if (cursor_ensure_tmp_keys(c) != 0 || cursor_ensure_io(c) != 0) {
                blkcache_release(prefetched);
                memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
                return -1;
            }
            uint64_t batch_off = g->block_offs[b];
            uint64_t b_end = b + 1u;
            while (b_end <= s_hi && b_end - b < (uint64_t)UINT32_MAX &&
                   g->block_offs[b_end + 1u] - batch_off <= c->io_cap) {
                if (gpt2_active_cache(g) == cache &&
                    atomic_load_explicit(&g->dataset_id, memory_order_acquire) == snap_ds_id) {
                    struct blkcache_entry *probe = blkcache_get(cache, sb_cache_key_id(snap_ds_id, b_end));
                    if (probe != NULL) {
                        blkcache_release(prefetched);
                        prefetched = probe;
                        prefetched_b = b_end;
                        break;
                    }
                }
                b_end++;
            }
            ReadBatch rb = {0};
            uint64_t batch_len = g->block_offs[b_end] - batch_off;
            if (
#if SIZE_MAX > UINT32_MAX
                c->io_cap > (size_t)UINT32_MAX ||
#endif
                rb_push(&rb, g->file_size, (uint32_t)c->io_cap, batch_off, batch_len, (uint32_t)(b_end - b)) !=
                    RB_OK) {
                blkcache_release(prefetched);
                memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
                cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock batch length invalid", b);
                return -1;
            }
            if (gpt2_read_source(g, c->io, rb.v[0].len, rb.v[0].off, &c->err, b, "sparse tile read failed") != 0) {
                blkcache_release(prefetched);
                memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
                return -1;
            }
            tilefile_explain_inc_chunk_reads(1u);

            uint64_t adv_off = 0u, adv_end = 0u;
            for (uint64_t k = b; k < b_end; k++) {
                uint64_t rel = g->block_offs[k] - batch_off;
                uint64_t clen = g->block_offs[k + 1u] - g->block_offs[k];
                if (rel > batch_len || clen > batch_len - rel) {
                    blkcache_release(prefetched);
                    memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
                    cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock slice out of batch bounds", k);
                    return -1;
                }
                size_t bn = 0;
                const unsigned char *raw_k = c->io + (size_t)rel;
                if (verify_and_decode_sb_keys(c, k, raw_k, (size_t)clen, &bn) != 0) {
                    blkcache_release(prefetched);
                    memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
                    return -1;
                }
                int admitted = 0;
                if (gpt2_active_cache(g) == cache &&
                    atomic_load_explicit(&g->dataset_id, memory_order_acquire) == snap_ds_id) {
                    struct blkcache_entry *ce = blkcache_alloc((size_t)clen);
                    if (ce != NULL) {
                        memcpy(blkcache_data_mut(ce), raw_k, (size_t)clen);
                        (void)blkcache_put(cache, sb_cache_key_id(snap_ds_id, k), ce, 0, &admitted);
                    }
                }
                if (admitted) {
                    uint64_t s_off = g->block_offs[k];
                    uint64_t s_end = g->block_offs[k + 1u];
                    if (adv_end == s_off && adv_end > adv_off) {
                        adv_end = s_end;
                    } else {
                        if (adv_end > adv_off)
                            gpt2_fadvise_dontneed(g, adv_off, (size_t)(adv_end - adv_off));
                        adv_off = s_off;
                        adv_end = s_end;
                    }
                } else if (adv_end > adv_off) {
                    gpt2_fadvise_dontneed(g, adv_off, (size_t)(adv_end - adv_off));
                    adv_off = 0u;
                    adv_end = 0u;
                }
                for (size_t i = 0; i < bn; i++) {
                    uint64_t code = c->tmp_keys[i];
                    if (code < low)
                        continue;
                    if (code > high)
                        break;
                    uint32_t wx = 0, wy = 0;
                    geo_split(code, &wx, &wy);
                    counts[(((wy >> shift) & 0xFFu) << 8) | ((wx >> shift) & 0xFFu)]++;
                    total++;
                }
            }
            if (adv_end > adv_off)
                gpt2_fadvise_dontneed(g, adv_off, (size_t)(adv_end - adv_off));
            b = b_end;
        }
        blkcache_release(prefetched);
    } else {
        if (cursor_ensure_tmp_keys(c) != 0 || cursor_ensure_io(c) != 0)
            return -1;
        /* Coalesced bounded pread() batches (each <= c->io_cap) across [s_lo .. s_hi]. */
        uint64_t b = s_lo;
        while (b <= s_hi) {
            uint64_t batch_off = g->block_offs[b];
            uint64_t b_end = b + 1u;
            while (b_end <= s_hi && b_end - b < (uint64_t)UINT32_MAX &&
                   g->block_offs[b_end + 1u] - batch_off <= c->io_cap)
                b_end++;
            ReadBatch rb = {0};
            uint64_t batch_len = g->block_offs[b_end] - batch_off;
            if (
#if SIZE_MAX > UINT32_MAX
                c->io_cap > (size_t)UINT32_MAX ||
#endif
                rb_push(&rb, g->file_size, (uint32_t)c->io_cap, batch_off, batch_len, (uint32_t)(b_end - b)) !=
                    RB_OK) {
                cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock batch length invalid", b);
                return -1;
            }
            if (gpt2_read_source(g, c->io, rb.v[0].len, rb.v[0].off, &c->err, b, "sparse tile read failed") != 0)
                return -1;
            tilefile_explain_inc_chunk_reads(1u);

            for (uint64_t k = b; k < b_end; k++) {
                uint64_t rel = g->block_offs[k] - batch_off;
                uint64_t clen = g->block_offs[k + 1u] - g->block_offs[k];
                if (rel > batch_len || clen > batch_len - rel) {
                    cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock slice out of batch bounds", k);
                    return -1;
                }
                size_t bn = 0;
                if (verify_and_decode_sb_keys(c, k, c->io + (size_t)rel, (size_t)clen, &bn) != 0) {
                    memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
                    return -1;
                }
                for (size_t i = 0; i < bn; i++) {
                    uint64_t code = c->tmp_keys[i];
                    if (code < low)
                        continue;
                    if (code > high)
                        break;
                    uint32_t wx = 0, wy = 0;
                    geo_split(code, &wx, &wy);
                    counts[(((wy >> shift) & 0xFFu) << 8) | ((wx >> shift) & 0xFFu)]++;
                    total++;
                }
            }
            b = b_end;
        }
    }

    if (s_hi + 1u < nb && !gpt2_verified_test(g, g->sb_verified, s_hi + 1u)) {
        struct blkcache_entry *pin = NULL;
        if (sb_fetch_verified(c, s_hi + 1u, 1, NULL, NULL, NULL, &pin) != 0) {
            memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
            return -1;
        }
        blkcache_release(pin);
    }

    if (total >= g->pyr_thresh) {
        memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "dense tile missing from pyramid", tile_key);
        return -1;
    }
    *points_out = total;
    return 0;
}

/* ============================================================================
 * Step 26: Whole-Tile Timed Render from Pyramid Prefix Sums (Zero Quadrant Threads)
 * ============================================================================ */

static enum gpt2_err_code map_wm_err(enum wm_err we)
{
    return we == WM_E_NOMEM ? GPT2_E_NOMEM : we == WM_E_IO ? GPT2_E_IO : we == WM_E_ARG ? GPT2_E_ARG : GPT2_E_CORRUPT;
}

static void gpt2_fail_err(enum gpt2_err_code *err_out, enum gpt2_err_code code, const char *what, uint64_t where,
                          int has_where, int sys_errno)
{
    *err_out = code;
    tilefile_record_error("gpt2", what, where, has_where, sys_errno);
}

static struct time_tile_scratch *cursor_ensure_time_sc(struct gpt2_cursor *c)
{
    if (c->time_sc == NULL) {
        c->time_sc = sys_malloc(sizeof *c->time_sc);
        if (c->time_sc != NULL)
            c->time_sc->sparse = NULL;
    }
    return c->time_sc;
}

/* Zero-I/O cross-check: every superblock start first_keys[b] in [low, high] at exact global index
 * b * FOR64_SUPER must land inside the decoded pyramid cell matching its Morton pixel bits. */
static int verify_pyr_against_dir(const struct gpt2_file *g, unsigned zoom, uint64_t low, uint64_t high,
                                  uint64_t tile_lo, uint64_t tile_hi, const uint16_t *cells,
                                  const uint64_t *raw_cnt, size_t ne)
{
    uint64_t nb = g->block_count;
    uint64_t lo = 0u, hi = nb;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2u;
        if (g->first_keys[mid] < low)
            lo = mid + 1u;
        else
            hi = mid;
    }
    unsigned pshift = 48u - 2u * zoom;
    size_t ci = 0u;
    uint64_t cell_end = raw_cnt[0];
    for (uint64_t b = lo; b < nb && g->first_keys[b] <= high; b++) {
        uint64_t sb_pos = b * (uint64_t)FOR64_SUPER;
        if (sb_pos < tile_lo || sb_pos >= tile_hi)
            return -1;
        uint64_t rel = sb_pos - tile_lo;
        while (ci + 1u < ne && cell_end <= rel) {
            ci++;
            cell_end += raw_cnt[ci];
        }
        if (rel >= cell_end)
            return -1;
        uint16_t want = (uint16_t)((g->first_keys[b] >> pshift) & 0xFFFFu);
        if (cells[ci] != want)
            return -1;
    }
    return 0;
}

/* First-use exact boundary proof: verifies that both the first key (start_i) and last key
 * (end_i - 1) of EVERY occupied pixel slice belong to [low, high] and to cells[i]. Because sorted
 * FOR-64 keys are monotonically non-decreasing, cells[i] are strictly increasing, and the slices
 * partition [tile_lo, tile_hi), proving start_i and end_i - 1 proves EVERY key in every slice! */
static int verify_pyr_pixel_cuts(struct gpt2_cursor *c, unsigned zoom, uint64_t low, uint64_t high,
                                 uint64_t tile_lo, uint64_t tile_hi, const uint16_t *cells,
                                 const uint64_t *raw_cnt, size_t ne)
{
    unsigned pshift = 48u - 2u * zoom;
    uint64_t cur_sb = UINT64_MAX;
    size_t cur_sub = SIZE_MAX;
    const unsigned char *sb_raw = NULL;
    size_t sb_clen = 0u, sb_bn = 0u;
    struct blkcache_entry *sb_pin = NULL;
    uint64_t sub_keys[FOR64_BLOCK];
    size_t sub_m = 0u;

    uint64_t pos = tile_lo;
    for (size_t i = 0u; i < ne; i++) {
        uint64_t cnt = raw_cnt[i];
        if (cnt == 0u || cnt > tile_hi - pos) {
            blkcache_release(sb_pin);
            cursor_set_err(c, GPT2_E_CORRUPT, 0, "pyramid pixel slice out of tile bounds", pos);
            return -1;
        }
        uint64_t endpoints[2] = {pos, pos + cnt - 1u};
        unsigned n_ep = cnt > 1u ? 2u : 1u;
        for (unsigned e = 0u; e < n_ep; e++) {
            uint64_t p = endpoints[e];
            uint64_t sb = p / FOR64_SUPER;
            size_t in_sb = (size_t)(p - sb * FOR64_SUPER);
            size_t sub = in_sb / FOR64_BLOCK;
            size_t in_sub = in_sb - sub * FOR64_BLOCK;
            if (sb != cur_sb) {
                blkcache_release(sb_pin);
                sb_pin = NULL;
                if (sb_fetch_verified(c, sb, 1, &sb_raw, &sb_clen, &sb_bn, &sb_pin) != 0)
                    return -1;
                cur_sb = sb;
                cur_sub = SIZE_MAX;
            }
            if (sub != cur_sub) {
                if (for64_decode_subblock(sb_raw, sb_clen, sb_bn, sub, sub_keys, &sub_m) != 0) {
                    blkcache_release(sb_pin);
                    cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock FOR-64 sub-block decode failed", sb);
                    return -1;
                }
                cur_sub = sub;
            }
            if (in_sub >= sub_m) {
                blkcache_release(sb_pin);
                cursor_set_err(c, GPT2_E_CORRUPT, 0, "pyramid cut index out of sub-block bounds", p);
                return -1;
            }
            uint64_t code = sub_keys[in_sub];
            if (code < low || code > high || (uint16_t)((code >> pshift) & 0xFFFFu) != cells[i]) {
                blkcache_release(sb_pin);
                cursor_set_err(c, GPT2_E_CORRUPT, 0, "pyramid pixel boundaries disagree with superblocks", p);
                return -1;
            }
        }
        pos += cnt;
    }
    blkcache_release(sb_pin);
    if (pos != tile_hi) {
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "pyramid pixel slice total mismatch", tile_lo);
        return -1;
    }
    return 0;
}

struct sparse_morton_ctx {
    uint64_t low;
    uint64_t high;
    unsigned pshift;
    uint16_t *cells;
    uint64_t *raw_cnt;
    size_t ne;
    uint64_t total;
    int corrupt;
};

static int sparse_morton_scan_cb(const uint64_t *keys, size_t n, void *uctx)
{
    struct sparse_morton_ctx *ctx = uctx;
    uint64_t low = ctx->low, high = ctx->high;
    unsigned pshift = ctx->pshift;
    for (size_t i = 0u; i < n; i++) {
        uint64_t code = keys[i];
        if (code < low || code > high) {
            ctx->corrupt = 1;
            return 1;
        }
        uint16_t cell = (uint16_t)((code >> pshift) & 0xFFFFu);
        if (ctx->ne > 0u) {
            uint16_t prev = ctx->cells[ctx->ne - 1u];
            if (cell < prev) {
                ctx->corrupt = 1;
                return 1;
            }
            if (cell == prev) {
                ctx->raw_cnt[ctx->ne - 1u]++;
                ctx->total++;
                continue;
            }
        }
        if (ctx->ne >= GPT2_TILE_PIXELS) {
            ctx->corrupt = 1;
            return 1;
        }
        ctx->cells[ctx->ne] = cell;
        ctx->raw_cnt[ctx->ne] = 1u;
        ctx->ne++;
        ctx->total++;
    }
    return 0;
}

int gpt2_tile_counts_time(const struct gpt2_file *g, unsigned zoom, uint32_t x, uint32_t y,
                          const struct wm_time_filter *flt, uint64_t counts[GPT2_TILE_PIXELS],
                          uint64_t *points_out, enum gpt2_err_code *err_out)
{
    enum gpt2_err_code local_err = GPT2_OK;
    if (err_out == NULL)
        err_out = &local_err;
    *err_out = GPT2_OK;

    if (g == NULL || flt == NULL || counts == NULL || points_out == NULL || zoom > GEO_MAX_ZOOM ||
        ((uint64_t)x >> zoom) != 0u || ((uint64_t)y >> zoom) != 0u) {
        *err_out = GPT2_E_ARG;
        return -1;
    }
    memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
    *points_out = 0;

    if (g->header.count == 0u)
        return 0;
    if (g->wm == NULL || (ON_SERVER(g) && !flt->active && !flt->empty)) { /* all points: the timed way below needs more pieces */
        if (!flt->active) {
            struct gpt2_cursor *cur = gpt2_cursor_acquire(g);
            if (cur == NULL) {
                gpt2_fail_err(err_out, GPT2_E_NOMEM, "out of memory allocating cursor", 0, 0, ENOMEM);
                return -1;
            }
            int rc = gpt2_tile_counts(cur, zoom, x, y, counts, points_out);
            if (rc != 0)
                *err_out = gpt2_cursor_error(cur)->code;
            gpt2_cursor_release(cur);
            return rc;
        }
        *err_out = GPT2_E_ARG;
        return -1;
    }

    struct gpt2_cursor *cur = gpt2_cursor_acquire(g);
    struct wm_cursor *wcur = (flt->active && !flt->empty) ? wm_cursor_acquire(g->wm) : NULL;
    struct time_tile_scratch *sc = cur != NULL ? cursor_ensure_time_sc(cur) : NULL;
    if (cur == NULL || ((flt->active && !flt->empty) && wcur == NULL) || sc == NULL) {
        wm_cursor_release(wcur);
        gpt2_cursor_release(cur);
        gpt2_fail_err(err_out, GPT2_E_NOMEM, "out of memory allocating timed tile state", 0, 0, ENOMEM);
        return -1;
    }

    uint64_t low = zoom == 0u ? 0u : geo_code((uint32_t)((uint64_t)x << (32u - zoom)),
                                              (uint32_t)((uint64_t)y << (32u - zoom)));
    uint64_t high = zoom == 0u ? UINT64_MAX : (low | (UINT64_MAX >> (2u * zoom)));
    uint64_t prefix = zoom == 0u ? 0u : (low >> (64u - 2u * zoom));
    uint64_t tile_key = ((uint64_t)zoom << 48) | prefix;

    uint64_t tile_lo = 0u, tile_hi = g->header.count;
    int rc = 0;
    if (zoom > 0u) {
        if (gpt2_lower_bound(cur, 0u, g->header.count, low, &tile_lo, NULL) != 0 ||
            (high < UINT64_MAX && gpt2_lower_bound(cur, tile_lo, g->header.count, high + 1u, &tile_hi, NULL) != 0)) {
            *err_out = gpt2_cursor_error(cur)->code;
            rc = -1;
            goto cleanup;
        }
    }

    /* Validate spatial pyramid presence/total BEFORE any empty-window or empty-tile return. */
    uint64_t raw_total = tile_hi - tile_lo;
    size_t pe_idx = 0u;
    const struct gpt2_pentry *pe = find_pidx(g, tile_key, &pe_idx);
    if (remote_missing != 0u && pe != NULL) { /* made-up ends: at least as far apart as they are to be */
        const uint64_t last_lo = g->header.count - pe->tile_points;
        tile_lo = tile_lo < last_lo ? tile_lo : last_lo;
        tile_hi = tile_lo + pe->tile_points;
        raw_total = pe->tile_points;
    }
    if (pe != NULL) {
        if (raw_total != pe->tile_points) {
            gpt2_fail_err(err_out, GPT2_E_CORRUPT, "pyramid tile point count disagrees with superblocks", tile_key,
                          1, 0);
            rc = -1;
            goto cleanup;
        }
        if (!bitset_test(g->pidx_verified, pe_idx) && remote_missing == 0u)
            bitset_set(g->pidx_verified, pe_idx);
    } else if (raw_total >= g->pyr_thresh && remote_missing == 0u) {
        gpt2_fail_err(err_out, GPT2_E_CORRUPT, "dense tile missing from pyramid", tile_key, 1, 0);
        rc = -1;
        goto cleanup;
    }
    if (raw_total == 0u || flt->empty)
        goto cleanup;

    uint64_t tile_total = raw_total;
    if (flt->active) {
        if (wm_range_count(wcur, tile_lo, tile_hi, flt->lo, flt->hi, &tile_total) != 0) {
            *err_out = map_wm_err(wm_cursor_error(wcur));
            rc = -1;
            goto cleanup;
        }
        if (tile_total > raw_total) {
            gpt2_fail_err(err_out, GPT2_E_CORRUPT, "timed tile total exceeds raw point count", tile_lo, 1, 0);
            rc = -1;
            goto cleanup;
        }
        if (tile_total == 0u && remote_missing == 0u)
            goto cleanup;
    }
    if (pe != NULL ? blob_absent(g, pe) : remote_missing != 0u && (raw_total >= g->pyr_thresh || TILE_UNKNOWN(pe_idx)))
        goto cleanup; /* the pixels can't be made up */

    /* Populate compact sorted Morton pixel counts (cells, row_idx, raw_cnt, pts[], nb4). */
    size_t ne = 0u, nb4 = 0u;
    if (pe != NULL) {
        if (gpt2_load_pyr_blob(cur, zoom, pe_idx, pe, tile_key, NULL, sc, tile_lo, &ne, &nb4) != 0) {
            *err_out = gpt2_cursor_error(cur)->code;
            rc = -1;
            goto cleanup;
        }
        if (ne == 0u) {
            gpt2_fail_err(err_out, GPT2_E_CORRUPT, "dense pyramid tile has zero occupied pixels", tile_key, 1, 0);
            rc = -1;
            goto cleanup;
        }
        if (sc->pts[ne] != tile_hi) {
            gpt2_fail_err(err_out, GPT2_E_CORRUPT, "pyramid prefix sum disagrees with tile bounds", tile_key, 1, 0);
            rc = -1;
            goto cleanup;
        }
        if (!gpt2_verified_test(g, g->pidx_cuts_verified, pe_idx)) {
            if (verify_pyr_against_dir(g, zoom, low, high, tile_lo, tile_hi, sc->cells, sc->raw_cnt, ne) != 0) {
                gpt2_fail_err(err_out, GPT2_E_CORRUPT, "pyramid pixel boundaries disagree with directory", tile_key,
                              1, 0);
                rc = -1;
                goto cleanup;
            }
            if (verify_pyr_pixel_cuts(cur, zoom, low, high, tile_lo, tile_hi, sc->cells, sc->raw_cnt, ne) != 0) {
                *err_out = gpt2_cursor_error(cur)->code;
                rc = -1;
                goto cleanup;
            }
            bitset_set(g->pidx_cuts_verified, pe_idx);
        }
    } else {
        struct sparse_morton_ctx sctx = {
            .low = low,
            .high = high,
            .pshift = 48u - 2u * zoom,
            .cells = sc->cells,
            .raw_cnt = sc->raw_cnt,
            .ne = 0u,
            .total = 0u,
            .corrupt = 0,
        };
        if (gpt2_scan(cur, tile_lo, tile_hi, sparse_morton_scan_cb, &sctx) < 0) {
            *err_out = gpt2_cursor_error(cur)->code;
            rc = -1;
            goto cleanup;
        }
        if (sctx.corrupt || sctx.total != raw_total || sctx.ne == 0u) {
            gpt2_fail_err(err_out, GPT2_E_CORRUPT, "sparse timed tile scan mismatch", tile_lo, 1, 0);
            rc = -1;
            goto cleanup;
        }
        /* Match untimed sparse-tile safety: verify the bounding successor superblock if not yet verified. */
        uint64_t next_sb = (tile_hi - 1u) / FOR64_SUPER + 1u;
        if (next_sb < g->block_count && !gpt2_verified_test(g, g->sb_verified, next_sb)) {
            struct blkcache_entry *pin = NULL;
            if (sb_fetch_verified(cur, next_sb, 1, NULL, NULL, NULL, &pin) != 0) {
                *err_out = gpt2_cursor_error(cur)->code;
                rc = -1;
                goto cleanup;
            }
            blkcache_release(pin);
        }
        ne = sctx.ne;
        uint64_t pos = tile_lo;
        sc->pts[0] = pos;
        uint16_t prev_b4 = UINT16_MAX;
        for (size_t i = 0u; i < ne; i++) {
            uint16_t c16 = sc->cells[i];
            sc->row_idx[i] = morton_cell_to_rowidx(c16);
            pos += sc->raw_cnt[i];
            sc->pts[i + 1u] = pos;
            uint16_t b4 = (uint16_t)(c16 >> 4);
            if (b4 != prev_b4) {
                nb4++;
                prev_b4 = b4;
            }
        }
    }

    /* Fast path 1: every point in the tile matches [t0, t1] -> copy unfiltered counts directly. */
    if (tile_total == raw_total) {
        for (size_t i = 0u; i < ne; i++)
            counts[sc->row_idx[i]] = sc->raw_cnt[i];
        *points_out = tile_total;
        goto cleanup;
    }

    /* Fast path 2: entire tile lives in 1 occupied pixel -> assign tile_total directly. */
    if (ne == 1u) {
        counts[sc->row_idx[0]] = tile_total;
        *points_out = tile_total;
        goto cleanup;
    }

    /* Adaptive 2-shape solver: direct 1x1 partition (1 WM call into sequential sc->raw_cnt, then
     * single scatter into row-major counts[]) when tile_total >= 2*nb4 or ne <= 256, else 4x4 -> 1x1. */
    if (tile_total >= 2u * (uint64_t)nb4 || ne <= 256u) {
        uint64_t sum = 0u;
        if (wm_range_count_partition(wcur, sc->pts, ne, flt->lo, flt->hi, sc->raw_cnt, &sum) != 0) {
            *err_out = map_wm_err(wm_cursor_error(wcur));
            rc = -1;
            goto cleanup;
        }
        if (sum != tile_total) {
            gpt2_fail_err(err_out, GPT2_E_CORRUPT, "timed tile pixel total mismatch", tile_lo, 1, 0);
            rc = -1;
            goto cleanup;
        }
        for (size_t i = 0u; i < ne; i++)
            counts[sc->row_idx[i]] = sc->raw_cnt[i];
        *points_out = sum;
        goto cleanup;
    }

    /* Ultra-sparse path (tile_total < 2 * nb4): Stage 1 = 4x4 blocks, Stage 2 = surviving 1x1 pixels. */
    if (sc->sparse == NULL) {
        sc->sparse = sys_malloc(sizeof *sc->sparse);
        if (sc->sparse == NULL) {
            gpt2_fail_err(err_out, GPT2_E_NOMEM, "out of memory allocating sparse timed tile scratch", 0, 0, ENOMEM);
            rc = -1;
            goto cleanup;
        }
    }
    struct time_tile_sparse *sp = sc->sparse;
    size_t bi = 0u;
    uint64_t pos = tile_lo;
    for (size_t i = 0u; i < ne; ) {
        uint16_t b4 = (uint16_t)(sc->cells[i] >> 4);
        uint32_t s = (uint32_t)i;
        uint64_t b_lo = pos;
        while (i < ne && (uint16_t)(sc->cells[i] >> 4) == b4) {
            pos += sc->raw_cnt[i];
            i++;
        }
        sp->b4_iv[bi] = (struct wm_interval){b_lo, pos};
        sp->b4_start[bi] = s;
        sp->b4_end[bi] = (uint32_t)i;
        bi++;
    }
    if (pos != tile_hi || bi != nb4) {
        gpt2_fail_err(err_out, GPT2_E_CORRUPT, "timed 4x4 block partition mismatch", tile_lo, 1, 0);
        rc = -1;
        goto cleanup;
    }
    if (wm_range_count_many(wcur, sp->b4_iv, nb4, flt->lo, flt->hi, sp->b4_cnt) != 0) {
        *err_out = map_wm_err(wm_cursor_error(wcur));
        rc = -1;
        goto cleanup;
    }

    uint64_t b4_total = 0u;
    uint64_t direct_sum = 0u;
    size_t s2_n = 0u;
    for (size_t j = 0u; j < nb4; j++) {
        uint64_t cnt4 = sp->b4_cnt[j];
        uint64_t raw4 = sp->b4_iv[j].b - sp->b4_iv[j].a;
        if (cnt4 > raw4) {
            gpt2_fail_err(err_out, GPT2_E_CORRUPT, "timed 4x4 block count exceeds raw count", tile_lo, 1, 0);
            rc = -1;
            goto cleanup;
        }
        b4_total += cnt4;
        if (cnt4 == 0u)
            continue;
        uint32_t s = sp->b4_start[j], e = sp->b4_end[j];
        if (e - s == 1u) {
            counts[sc->row_idx[s]] = cnt4;
            direct_sum += cnt4;
        } else if (cnt4 == raw4) {
            for (uint32_t idx = s; idx < e; idx++)
                counts[sc->row_idx[idx]] = sc->raw_cnt[idx];
            direct_sum += cnt4;
        } else {
            uint64_t p = sp->b4_iv[j].a;
            for (uint32_t idx = s; idx < e; idx++) {
                uint64_t np = p + sc->raw_cnt[idx];
                sp->iv[s2_n++] = (struct wm_interval){p, np};
                p = np;
            }
        }
    }
    if (b4_total != tile_total) {
        gpt2_fail_err(err_out, GPT2_E_CORRUPT, "timed 4x4 block sum mismatch", tile_lo, 1, 0);
        rc = -1;
        goto cleanup;
    }

    uint64_t s2_sum = 0u;
    if (s2_n > 0u) {
        if (wm_range_count_many(wcur, sp->iv, s2_n, flt->lo, flt->hi, sp->wm_cnt) != 0) {
            *err_out = map_wm_err(wm_cursor_error(wcur));
            rc = -1;
            goto cleanup;
        }
        size_t k = 0u;
        for (size_t j = 0u; j < nb4; j++) {
            uint64_t cnt4 = sp->b4_cnt[j];
            uint64_t raw4 = sp->b4_iv[j].b - sp->b4_iv[j].a;
            uint32_t s = sp->b4_start[j], e = sp->b4_end[j];
            if (cnt4 == 0u || e - s == 1u || cnt4 == raw4)
                continue;
            uint64_t blk_sum = 0u;
            for (uint32_t idx = s; idx < e; idx++) {
                uint64_t c_px = sp->wm_cnt[k++];
                if (c_px > sc->raw_cnt[idx]) {
                    gpt2_fail_err(err_out, GPT2_E_CORRUPT, "timed pixel count exceeds raw count", tile_lo, 1, 0);
                    rc = -1;
                    goto cleanup;
                }
                if (c_px > 0u) {
                    counts[sc->row_idx[idx]] = c_px;
                    blk_sum += c_px;
                }
            }
            if (blk_sum != cnt4) {
                gpt2_fail_err(err_out, GPT2_E_CORRUPT, "timed block child count mismatch", tile_lo, 1, 0);
                rc = -1;
                goto cleanup;
            }
            s2_sum += blk_sum;
        }
    }

    if (direct_sum + s2_sum != tile_total) {
        gpt2_fail_err(err_out, GPT2_E_CORRUPT, "timed tile pixel total mismatch", tile_lo, 1, 0);
        rc = -1;
        goto cleanup;
    }
    *points_out = direct_sum + s2_sum;

cleanup:
    if (rc != 0)
        memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
    wm_cursor_release(wcur);
    gpt2_cursor_release(cur);
    return rc;
}

int gpt2_read_block_keys(struct gpt2_cursor *c, uint64_t blk_idx, uint64_t keys_out[FOR64_SUPER], size_t *n_out)
{
    if (c == NULL || c->g == NULL || keys_out == NULL || n_out == NULL || blk_idx >= c->g->block_count)
        return -1;
    c->err = (struct gpt2_error){GPT2_OK, 0, NULL, 0u};
    const unsigned char *raw = NULL;
    size_t raw_len = 0u, bn = 0u;
    struct blkcache_entry *pin = NULL;
    if (sb_fetch_verified(c, blk_idx, 1, &raw, &raw_len, &bn, &pin) != 0)
        return -1;
    int drc = for64_decode_super(raw, raw_len, bn, keys_out);
    if (pin != NULL)
        blkcache_release(pin);
    if (drc != 0) {
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock FOR-64 decode failed", blk_idx);
        return -1;
    }
    *n_out = bn;
    return 0;
}
