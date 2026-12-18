/* gpt2.c: v2 out-of-RAM compressed tile file (.gpt2) builder and pure-pread() reader declared in
 * gpt2.h (DESIGN §9.3, step 20). Zero mmap; all on-disk tables are explicit little-endian and
 * protected by zlib CRC-32. */
#define _POSIX_C_SOURCE 200809L /* pread, fileno, fseeko with -std=c11 */

#include "gpt2.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>

#include "geo.h"

#define GPT2_CRC_CHUNK (16u * 1024u * 1024u)
#define GPT2_STAGE_SIZE 65536u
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

static size_t encode_leb128(uint64_t v, unsigned char out[10])
{
    size_t n = 0;
    while (v >= 0x80u) {
        out[n++] = (unsigned char)((v & 0x7Fu) | 0x80u);
        v >>= 7;
    }
    out[n++] = (unsigned char)v;
    return n;
}

static int decode_leb128(const unsigned char **pp, const unsigned char *end, uint64_t *out)
{
    const unsigned char *p = *pp;
    uint64_t v = 0;
    unsigned shift = 0;
    size_t bytes = 0;
    for (;;) {
        if (p >= end || bytes >= 10u)
            return -1;
        unsigned char b = *p++;
        bytes++;
        if (bytes == 10u && b > 1u)
            return -1;
        if (bytes > 1u && b == 0u)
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
        ssize_t got = pread(fd, dst + done, chunk, (off_t)(off + done));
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
};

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
    if (load_le32(in + 12) != GPT2_HEADER_SIZE)
        return TILEFILE_BAD_HEADER;

    unsigned char copy[GPT2_HEADER_SIZE];
    memcpy(copy, in, GPT2_HEADER_SIZE);
    memset(copy + 16, 0, 4);
    uint32_t want_crc = crc32_chunked(0, copy, GPT2_HEADER_SIZE);
    if (want_crc != load_le32(in + 16))
        return TILEFILE_CORRUPT;

    uint32_t flags = load_le32(in + 20);
    if ((flags & ~GPT2_FLAG_WM_TIME) != 0u)
        return TILEFILE_BAD_HEADER; /* only bit 0 (WM time index) is defined */
    for (size_t i = 380u; i < GPT2_HEADER_SIZE; i++) {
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
};

static int dense_push(struct dense_list *list, uint64_t prefix, uint64_t first, uint64_t count)
{
    if (list->len == list->cap) {
        size_t ncap = list->cap == 0 ? 64u : (list->cap <= SIZE_MAX / 2u ? list->cap * 2u : 0);
        if (ncap == 0 || ncap > SIZE_MAX / sizeof *list->items)
            return -1;
        struct dense_rec *next = realloc(list->items, ncap * sizeof *next);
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
    w->wm_spool_buf = malloc(GPT2_STAGE_SIZE);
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

    struct gpt2_writer *w = calloc(1, sizeof *w);
    if (w == NULL)
        return BUILD_NO_MEMORY;
    w->out = out;
    w->total_points = total_points;
    w->pyr_thresh = pyr_thresh;
    w->block_count = b;

    if (b > 0) {
        w->first_keys = malloc((size_t)b * sizeof *w->first_keys);
        w->block_crcs = malloc((size_t)b * sizeof *w->block_crcs);
    }
    w->block_offs = malloc((size_t)(b + 1u) * sizeof *w->block_offs);
    w->sb_keys = malloc(FOR64_SUPER * sizeof *w->sb_keys);
    w->sb_buf = malloc(FOR64_MAX_SUPER_BYTES);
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
    if (fwrite(hbuf, 1, sizeof hbuf, out) != sizeof hbuf) {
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
    if (fwrite(w->sb_buf, 1, clen, w->out) != clen)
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
    enum build_status st = gpt2_writer_push(w, code);
    if (st != BUILD_OK || !w->has_wm)
        return st;
    if (w->wm_spool_used + 2u > GPT2_STAGE_SIZE) {
        if (fwrite(w->wm_spool_buf, 1, w->wm_spool_used, w->wm_spool) != w->wm_spool_used)
            return BUILD_TEMP_ERROR;
        w->wm_spool_used = 0;
    }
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
    if (fwrite(s->buf, 1, s->used, s->out) != s->used)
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
    size_t n = encode_leb128(token, tmp);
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
        unsigned char *next = realloc(*blob_buf, child->comp_len);
        if (next == NULL)
            return -1;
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
    if (fflush(w->out) != 0)
        return BUILD_WRITE_ERROR;

    unsigned char *stage_buf = malloc(GPT2_STAGE_SIZE);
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
                        if (build_add_child(memo.fd, readable_limit, c, stats->max_pixel_count[z + 1u],
                                            &blob_buf, &blob_cap, &enc) != 0) {
                            status = BUILD_WRITE_ERROR;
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
            if (fflush(w->out) != 0) {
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
            if (fwrite(w->wm_spool_buf, 1, w->wm_spool_used, w->wm_spool) != w->wm_spool_used) {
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
            if (fwrite(zeros_pad, 1, pad, w->out) != pad) {
                status = BUILD_WRITE_ERROR;
                goto done;
            }
            w->out_pos += (uint64_t)pad;
        }
        wm_off = w->out_pos;
        uint64_t meta_used = gpt2_writer_meta_bytes_timed(w->total_points, w->pyr_thresh, w->wm_params.wm_bits);
        uint64_t wm_budget = w->wm_mem_budget > meta_used ? w->wm_mem_budget - meta_used : 0u;
        status = wm_write_section(w->out, w->wm_spool, w->total_points, &w->wm_params, &w->wm_tmp, wm_budget,
                                  &wm_bytes, &wm_crc32);
        int wm_errno = errno;
        fclose(w->wm_spool);
        w->wm_spool = NULL;
        if (status != BUILD_OK) {
            errno = wm_errno;
            goto done;
        }
        w->out_pos += wm_bytes;
        hdr_flags = GPT2_FLAG_WM_TIME;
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
    };
    unsigned char hbuf[GPT2_HEADER_SIZE];
    encode_gpt2_header(stats, &meta, hbuf);
    if (fseeko(w->out, 0, SEEK_SET) != 0 || fwrite(hbuf, 1, sizeof hbuf, w->out) != sizeof hbuf ||
        fflush(w->out) != 0) {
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
        fclose(w->wm_spool);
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

    uint64_t *first_keys;        /* [block_count] */
    uint64_t *block_offs;        /* [block_count + 1] */
    uint32_t *block_crcs;        /* [block_count] */
    struct gpt2_pentry *pidx;    /* [pidx_count], sorted ascending by tile_key */
    _Atomic uint32_t *sb_verified;   /* 1 bit per superblock: verified keys[0] and cross-block order */
    _Atomic uint32_t *pidx_verified; /* 1 bit per pidx entry: verified exact tile_points vs superblocks */
    struct wm_index *wm;             /* non-NULL when GPT2_FLAG_WM_TIME is set */
};

static int bitset_test(const _Atomic uint32_t *bits, uint64_t idx)
{
    uint32_t w = atomic_load_explicit(&bits[idx >> 5], memory_order_acquire);
    return (int)((w >> (idx & 31u)) & 1u);
}

static void bitset_set(_Atomic uint32_t *bits, uint64_t idx)
{
    atomic_fetch_or_explicit(&bits[idx >> 5], UINT32_C(1) << (idx & 31u), memory_order_release);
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

/* Streams directory in 64 KiB chunks, computing CRC-32 and verifying all structural bounds.
 * Pre-validates block_offs[] streaming in 64 KiB chunks BEFORE allocating directory arrays, so a
 * giant sparse hole fails at entry 0 with only 64 KiB of RAM. */
static enum tilefile_status load_and_validate_dir(struct gpt2_file *g, const struct gpt2_hdr_meta *m,
                                                  unsigned char *chunk_buf)
{
    uint64_t b = m->block_count;
    if (b > SIZE_MAX / sizeof(uint64_t) - 1u)
        return TILEFILE_NO_MEMORY;

    struct gpt2_error io_err = {0};
    /* Streaming pre-check of block_offs[0..B] before large heap allocation. */
    uint64_t bo_pos = m->dir_off + b * 8u;
    uint64_t prev_off = 0;
    for (uint64_t idx = 0; idx < b + 1u;) {
        uint64_t rem = (b + 1u) - idx;
        size_t take_items = rem > (GPT2_STAGE_SIZE / 8u) ? (GPT2_STAGE_SIZE / 8u) : (size_t)rem;
        size_t bytes = take_items * 8u;
        if (gpt2_read_source(g, chunk_buf, bytes, bo_pos, &io_err, 0, "directory read failed") != 0)
            return open_read_status(&io_err);
        for (size_t i = 0; i < take_items; i++) {
            uint64_t cur_off = load_le64(chunk_buf + 8u * i);
            uint64_t entry_idx = idx + (uint64_t)i;
            if (entry_idx == 0u) {
                if (cur_off != GPT2_HEADER_SIZE)
                    return TILEFILE_CORRUPT;
            } else {
                if (cur_off <= prev_off || cur_off > m->pyr_off)
                    return TILEFILE_CORRUPT;
                uint64_t sb_idx = entry_idx - 1u;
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
        idx += (uint64_t)take_items;
    }
    if (prev_off != m->pyr_off)
        return TILEFILE_CORRUPT;

    if (b > 0) {
        g->first_keys = malloc((size_t)b * sizeof *g->first_keys);
        g->block_crcs = malloc((size_t)b * sizeof *g->block_crcs);
    }
    g->block_offs = malloc((size_t)(b + 1u) * sizeof *g->block_offs);
    if ((b > 0 && (g->first_keys == NULL || g->block_crcs == NULL)) || g->block_offs == NULL)
        return TILEFILE_NO_MEMORY;

    uint32_t crc = 0;
    uint64_t pos = m->dir_off;

    /* 1. first_keys[B] (8 bytes each) */
    uint64_t idx = 0;
    while (idx < b) {
        uint64_t rem = b - idx;
        size_t take_items = rem > (GPT2_STAGE_SIZE / 8u) ? (GPT2_STAGE_SIZE / 8u) : (size_t)rem;
        size_t bytes = take_items * 8u;
        if (gpt2_read_source(g, chunk_buf, bytes, pos, &io_err, 0, "directory read failed") != 0)
            return open_read_status(&io_err);
        crc = crc32_chunked(crc, chunk_buf, bytes);
        for (size_t i = 0; i < take_items; i++)
            g->first_keys[idx + i] = load_le64(chunk_buf + 8u * i);
        pos += (uint64_t)bytes;
        idx += (uint64_t)take_items;
    }

    /* 2. block_offs[B + 1] (8 bytes each) */
    idx = 0;
    uint64_t bo_count = b + 1u;
    while (idx < bo_count) {
        uint64_t rem = bo_count - idx;
        size_t take_items = rem > (GPT2_STAGE_SIZE / 8u) ? (GPT2_STAGE_SIZE / 8u) : (size_t)rem;
        size_t bytes = take_items * 8u;
        if (gpt2_read_source(g, chunk_buf, bytes, pos, &io_err, 0, "directory read failed") != 0)
            return open_read_status(&io_err);
        crc = crc32_chunked(crc, chunk_buf, bytes);
        for (size_t i = 0; i < take_items; i++)
            g->block_offs[idx + i] = load_le64(chunk_buf + 8u * i);
        pos += (uint64_t)bytes;
        idx += (uint64_t)take_items;
    }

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
    if (g->block_offs[0] != GPT2_HEADER_SIZE || g->block_offs[b] != m->pyr_off)
        return TILEFILE_CORRUPT;

    for (uint64_t i = 0; i < b; i++) {
        if (g->block_offs[i + 1u] <= g->block_offs[i])
            return TILEFILE_CORRUPT;
        uint64_t clen = g->block_offs[i + 1u] - g->block_offs[i];
        size_t bn = (size_t)(g->header.count - i * FOR64_SUPER < FOR64_SUPER
                                 ? g->header.count - i * FOR64_SUPER
                                 : FOR64_SUPER);
        if (clen < for64_min_bytes(bn) || clen > for64_max_bytes(bn))
            return TILEFILE_CORRUPT;
        if (i > 0 && g->first_keys[i] < g->first_keys[i - 1u])
            return TILEFILE_CORRUPT;
    }
    return TILEFILE_OK;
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

    /* Streaming pre-check of pidx (root, ascending valid tile_keys, bounds, total blob bytes, and
     * pidx_crc32) in 64 KiB chunks BEFORE allocating g->pidx, so a corrupt or sparse-hole pidx
     * fails at entry 0 (or CRC mismatch) without touching heap proportional to pidx_count. */
    struct gpt2_error io_err = {0};
    {
        uint32_t pre_crc = 0;
        uint64_t pos = m->pidx_off;
        uint64_t idx = 0;
        uint64_t prev_key = 0;
        uint64_t total_blob = 0;
        uint64_t pyr_span = m->dir_off - m->pyr_off;
        while (idx < p) {
            uint64_t rem = p - idx;
            size_t take_items = rem > (GPT2_STAGE_SIZE / GPT2_PENTRY_WIRE_SIZE)
                                    ? (GPT2_STAGE_SIZE / GPT2_PENTRY_WIRE_SIZE)
                                    : (size_t)rem;
            size_t bytes = take_items * GPT2_PENTRY_WIRE_SIZE;
            if (gpt2_read_source(g, chunk_buf, bytes, pos, &io_err, 0, "pyramid index read failed") != 0)
                return open_read_status(&io_err);
            pre_crc = crc32_chunked(pre_crc, chunk_buf, bytes);
            for (size_t i = 0; i < take_items; i++) {
                const unsigned char *rec = chunk_buf + GPT2_PENTRY_WIRE_SIZE * i;
                uint64_t tk = load_le64(rec + 0);
                uint64_t foff = load_le64(rec + 8);
                uint64_t tpts = load_le64(rec + 16);
                uint32_t clen = load_le32(rec + 24);
                uint64_t entry_idx = idx + (uint64_t)i;
                if (entry_idx == 0u) {
                    if (tk != 0u || tpts != g->header.count)
                        return TILEFILE_CORRUPT;
                } else if (tk <= prev_key) {
                    return TILEFILE_CORRUPT;
                }
                if ((tk >> 53) != 0u)
                    return TILEFILE_CORRUPT;
                unsigned z = (unsigned)(tk >> 48);
                uint64_t pref = tk & ((UINT64_C(1) << 48) - 1u);
                if (z > GEO_MAX_ZOOM || (z < GEO_MAX_ZOOM && (pref >> (2u * z)) != 0u))
                    return TILEFILE_CORRUPT;
                if (tpts < m->pyr_thresh || tpts > g->header.count)
                    return TILEFILE_CORRUPT;
                if (clen == 0u || clen > GPT2_MAX_PYR_BLOB)
                    return TILEFILE_CORRUPT;
                if (foff < m->pyr_off || foff >= m->dir_off || clen > m->dir_off - foff)
                    return TILEFILE_CORRUPT;
                if (clen > pyr_span - total_blob)
                    return TILEFILE_CORRUPT;
                total_blob += clen;
                prev_key = tk;
            }
            pos += (uint64_t)bytes;
            idx += (uint64_t)take_items;
        }
        if (pre_crc != m->pidx_crc32 || total_blob != pyr_span)
            return TILEFILE_CORRUPT;
    }

    g->pidx = malloc((size_t)p * sizeof *g->pidx);
    if (g->pidx == NULL)
        return TILEFILE_NO_MEMORY;

    uint32_t crc = 0;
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

    uint64_t *child_sums = calloc((size_t)p, sizeof *child_sums);
    if (child_sums == NULL)
        return TILEFILE_NO_MEMORY;

    enum tilefile_status st = TILEFILE_OK;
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
        /* Cross-check tile_points against this tile's Morton interval in first_keys[] (zero I/O).
         * Given a valid first_keys[] directory and pyr_thresh >= 4096, an empty sibling has m == 0
         * (<= 4095 points < pyr_thresh) and is rejected on open; exact tile_points equality against
         * boundary superblocks is also verified and cached on first tile render. */
        {
            uint64_t low = z == 0u ? 0u : (prefix << (64u - 2u * z));
            uint64_t high = z == 0u ? UINT64_MAX : (low | (UINT64_MAX >> (2u * z)));
            uint64_t nb = g->block_count;
            uint64_t bl = 0, br = nb;
            while (bl < br) {
                uint64_t mid = bl + (br - bl) / 2u;
                if (g->first_keys[mid] < low)
                    bl = mid + 1u;
                else
                    br = mid;
            }
            uint64_t ul = bl, ur = nb;
            while (ul < ur) {
                uint64_t mid = ul + (ur - ul) / 2u;
                if (g->first_keys[mid] <= high)
                    ul = mid + 1u;
                else
                    ur = mid;
            }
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
            size_t pidx_pos = 0;
            const struct gpt2_pentry *par = find_pidx(g, parent_key, &pidx_pos);
            if (par == NULL || pidx_pos >= i || e->tile_points > par->tile_points - child_sums[pidx_pos]) {
                st = TILEFILE_CORRUPT;
                goto done;
            }
            child_sums[pidx_pos] += e->tile_points;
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
                int sys_err = 0;
                if (pread_exact_fd(fd, probe, have < 16u ? have : 16u, 0, file_size, NULL, &sys_err) != 0) {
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

    unsigned char hbuf[GPT2_HEADER_SIZE];
    if (buf != NULL) {
        memcpy(hbuf, buf, GPT2_HEADER_SIZE);
    } else {
        int sys_err = 0;
        if (pread_exact_fd(fd, hbuf, GPT2_HEADER_SIZE, 0, file_size, NULL, &sys_err) != 0) {
            errno = sys_err != 0 ? sys_err : EIO;
            return TILEFILE_OPEN_ERROR;
        }
    }

    struct build_header hdr;
    struct gpt2_hdr_meta meta;
    enum tilefile_status st = decode_gpt2_header(hbuf, file_size, &hdr, &meta);
    if (st != TILEFILE_OK)
        return st;

    struct gpt2_file *g = calloc(1, sizeof *g);
    unsigned char *chunk_buf = malloc(GPT2_STAGE_SIZE);
    if (g == NULL || chunk_buf == NULL) {
        free(chunk_buf);
        free(g);
        return TILEFILE_NO_MEMORY;
    }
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

    st = load_and_validate_dir(g, &meta, chunk_buf);
    if (st == TILEFILE_OK)
        st = load_and_validate_pidx(g, &meta, chunk_buf);
    free(chunk_buf);

    if (st == TILEFILE_OK && (meta.flags & GPT2_FLAG_WM_TIME) != 0u) {
        uint64_t end_pidx = meta.pidx_off + meta.pidx_count * GPT2_PENTRY_WIRE_SIZE;
        size_t pad = (size_t)(meta.wm_off - end_pidx);
        if (pad > 0u) {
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
            }
        }
        if (st == TILEFILE_OK) {
            st = wm_open(fd, buf, file_size, hdr.count, meta.wm_off, meta.wm_bytes, (int64_t)meta.t_epoch_bits,
                         meta.t_step, meta.wm_bits, meta.wm_crc32, &g->wm);
        }
    }

    if (st == TILEFILE_OK && g->block_count > 0u) {
        size_t words = (size_t)((g->block_count + 31u) / 32u);
        g->sb_verified = calloc(words, sizeof *g->sb_verified);
        if (g->sb_verified == NULL)
            st = TILEFILE_NO_MEMORY;
    }
    if (st == TILEFILE_OK && g->pidx_count > 0u) {
        size_t words = (size_t)((g->pidx_count + 31u) / 32u);
        g->pidx_verified = calloc(words, sizeof *g->pidx_verified);
        if (g->pidx_verified == NULL)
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
    wm_close(g->wm);
    if (g->fd >= 0)
        close(g->fd);
    free(g->first_keys);
    free(g->block_offs);
    free(g->block_crcs);
    free(g->pidx);
    free(g->sb_verified);
    free(g->pidx_verified);
    free(g);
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

/* ============================================================================
 * Per-Query Heap Cursor & Pure-pread() Query Engine
 * ============================================================================ */

struct sb_slot {
    uint64_t blk_id;
    uint64_t stamp;
    uint32_t n;
    uint64_t *keys;
};

struct gpt2_cursor {
    const struct gpt2_file *g;
    struct sb_slot slot[GPT2_CACHE_SLOTS];
    uint64_t *keys_pool;   /* GPT2_CACHE_SLOTS * FOR64_SUPER keys on heap */
    unsigned char *io;     /* max(GPT2_IO_MIN_CAP, g->max_comp) bytes on heap */
    size_t io_cap;
    uint64_t clock;
    struct gpt2_error err; /* first error sticks */
};

struct gpt2_cursor *gpt2_cursor_new(const struct gpt2_file *g)
{
    if (g == NULL)
        return NULL;
    struct gpt2_cursor *c = calloc(1, sizeof *c);
    if (c == NULL) {
        tilefile_record_error("gpt2", "out of memory allocating cursor", 0, 0, ENOMEM);
        return NULL;
    }
    c->g = g;
    c->io_cap = g->max_comp > GPT2_IO_MIN_CAP ? (size_t)g->max_comp : GPT2_IO_MIN_CAP;
    c->keys_pool = malloc(GPT2_CACHE_SLOTS * FOR64_SUPER * sizeof *c->keys_pool);
    c->io = malloc(c->io_cap);
    if (c->keys_pool == NULL || c->io == NULL) {
        gpt2_cursor_free(c);
        tilefile_record_error("gpt2", "out of memory allocating cursor buffers", 0, 0, ENOMEM);
        return NULL;
    }
    for (unsigned i = 0; i < GPT2_CACHE_SLOTS; i++) {
        c->slot[i].blk_id = UINT64_MAX;
        c->slot[i].stamp = 0;
        c->slot[i].n = 0;
        c->slot[i].keys = c->keys_pool + (size_t)i * FOR64_SUPER;
    }
    return c;
}

void gpt2_cursor_free(struct gpt2_cursor *c)
{
    if (c == NULL)
        return;
    free(c->keys_pool);
    free(c->io);
    free(c);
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
        tilefile_record_error("gpt2", what, where, 1, sys_errno);
    }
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

/* Verifies CRC-32, decodes FOR-64, checks cross-superblock directory agreement, and publishes slot. */
static const uint64_t *sb_decode_into_slot(struct gpt2_cursor *c, uint64_t b, const unsigned char *raw,
                                           size_t clen, size_t *n_out)
{
    const struct gpt2_file *g = c->g;
    size_t bn = sb_point_count(g, b);
    unsigned victim = pick_lru_slot(c);
    struct sb_slot *s = &c->slot[victim];
    s->blk_id = UINT64_MAX; /* invalidate before decode so failures never leave stale data */

    if (crc32_chunked(0, raw, clen) != g->block_crcs[b]) {
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock CRC-32 mismatch", b);
        return NULL;
    }
    if (for64_decode_super(raw, clen, bn, s->keys) != 0) {
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock FOR-64 decode failed", b);
        return NULL;
    }
    if (s->keys[0] != g->first_keys[b] ||
        (b + 1u < g->block_count && s->keys[bn - 1u] > g->first_keys[b + 1u])) {
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock directory boundary mismatch", b);
        return NULL;
    }
    bitset_set(g->sb_verified, b);
    s->blk_id = b;
    s->n = (uint32_t)bn;
    s->stamp = ++c->clock;
    if (n_out != NULL)
        *n_out = bn;
    return s->keys;
}

static const uint64_t *sb_load(struct gpt2_cursor *c, uint64_t b, size_t *n_out)
{
    const struct gpt2_file *g = c->g;
    if (b >= g->block_count) {
        cursor_set_err(c, GPT2_E_ARG, 0, "superblock index out of range", b);
        return NULL;
    }
    for (unsigned i = 0; i < GPT2_CACHE_SLOTS; i++) {
        if (c->slot[i].blk_id == b) {
            c->slot[i].stamp = ++c->clock;
            if (n_out != NULL)
                *n_out = c->slot[i].n;
            return c->slot[i].keys;
        }
    }
    uint64_t off = g->block_offs[b];
    uint64_t clen = g->block_offs[b + 1u] - off;
    if (clen == 0 || clen > c->io_cap) {
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock length out of bounds", b);
        return NULL;
    }
    if (gpt2_read_source(g, c->io, (size_t)clen, off, &c->err, b, "superblock read failed") != 0)
        return NULL;
    return sb_decode_into_slot(c, b, c->io, (size_t)clen, n_out);
}

int gpt2_read_code(struct gpt2_cursor *c, uint64_t i, uint64_t *code_out)
{
    if (c == NULL || code_out == NULL || i >= c->g->header.count) {
        if (c != NULL)
            cursor_set_err(c, GPT2_E_ARG, 0, "point index out of range", i);
        return -1;
    }
    uint64_t b = i / FOR64_SUPER;
    size_t bn = 0;
    const uint64_t *keys = sb_load(c, b, &bn);
    if (keys == NULL)
        return -1;
    size_t off = (size_t)(i - b * FOR64_SUPER);
    if (off >= bn)
        return -1;
    *code_out = keys[off];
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
        if (!bitset_test(g->sb_verified, s_lo) && sb_load(c, s_lo, NULL) == NULL)
            return -1;
        if (comparisons != NULL)
            *comparisons += probes;
        *out_idx = lo;
        return 0;
    }

    /* Otherwise candidate lies in superblock b = sl - 1 (handles duplicate runs crossing boundary). */
    uint64_t b = sl - 1u;
    size_t bn = 0;
    const uint64_t *keys = sb_load(c, b, &bn);
    if (keys == NULL)
        return -1;

    uint64_t b_start = b * FOR64_SUPER;
    uint64_t b_end = b_start + bn;
    uint64_t l = lo > b_start ? lo - b_start : 0u;
    uint64_t r = hi < b_end ? hi - b_start : (uint64_t)bn;
    while (l < r) {
        uint64_t mid = l + (r - l) / 2u;
        probes++;
        if (keys[mid] < value)
            l = mid + 1u;
        else
            r = mid;
    }
    if (comparisons != NULL)
        *comparisons += probes;
    if (b_start + l < b_end) {
        *out_idx = b_start + l;
    } else {
        if (sl <= s_hi && !bitset_test(g->sb_verified, sl) && sb_load(c, sl, NULL) == NULL)
            return -1;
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
        size_t bn = 0;
        const uint64_t *keys = sb_load(c, b, &bn);
        if (keys == NULL)
            return -1;
        uint64_t sb_start = b * FOR64_SUPER;
        size_t off = (size_t)(pos - sb_start);
        size_t avail = bn - off;
        uint64_t rem = end - pos;
        size_t take = rem < avail ? (size_t)rem : avail;
        if (fn(keys + off, take, ctx) != 0)
            return 1;
        pos += (uint64_t)take;
    }
    return 0;
}

static int decode_pyr_to_rowmajor(struct gpt2_cursor *c, unsigned zoom, const struct gpt2_pentry *e,
                                  const unsigned char *blob, uint64_t counts[GPT2_TILE_PIXELS])
{
    if (crc32_chunked(0, blob, e->comp_len) != e->crc32) {
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "pyramid tile CRC-32 mismatch", e->tile_key);
        return -1;
    }
    uint64_t max_pix = c->g->header.max_pixel_count[zoom];
    const unsigned char *p = blob;
    const unsigned char *end = blob + e->comp_len;
    uint32_t cell = 0;
    uint64_t sum = 0;
    int prev_zero = 0;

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
            uint32_t px = 0, py = 0;
            geo_split((uint64_t)cell, &px, &py);
            counts[(py << 8) | px] = val;
            sum += val;
            cell++;
            prev_zero = 0;
        }
    }
    if (p != end || sum != e->tile_points) {
        cursor_set_err(c, GPT2_E_CORRUPT, 0, "pyramid blob size or total mismatch", e->tile_key);
        return -1;
    }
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
     * first use (so render X-Points can never disagree with count), then 1 pread() + CRC + decode. */
    size_t pe_idx = 0;
    const struct gpt2_pentry *pe = find_pidx(g, tile_key, &pe_idx);
    if (pe != NULL) {
        if (!bitset_test(g->pidx_verified, pe_idx)) {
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
        if (pe->comp_len > c->io_cap) {
            cursor_set_err(c, GPT2_E_CORRUPT, 0, "pyramid blob exceeds cursor capacity", tile_key);
            return -1;
        }
        if (gpt2_read_source(g, c->io, pe->comp_len, pe->file_off, &c->err, tile_key,
                             "pyramid tile read failed") != 0)
            return -1;
        if (decode_pyr_to_rowmajor(c, zoom, pe, c->io, counts) != 0) {
            memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
            return -1;
        }
        *points_out = pe->tile_points;
        return 0;
    }

    /* Fast path 2: sparse tile (< pyr_thresh pts) -> find overlapping superblocks via first_keys[]. */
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
        /* Verify first_keys[0] against superblock 0 once before concluding this tile is empty. */
        if (!bitset_test(g->sb_verified, 0u) && sb_load(c, 0u, NULL) == NULL)
            return -1;
        return 0; /* all points lie strictly after this tile */
    }
    uint64_t s_hi = ul - 1u;
    if (s_hi < s_lo) {
        if (!bitset_test(g->sb_verified, s_lo) && sb_load(c, s_lo, NULL) == NULL)
            return -1;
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

    /* Coalesced bounded pread() batches (each <= c->io_cap) across [s_lo .. s_hi]. */
    unsigned shift = 24u - zoom;
    uint64_t total = 0;
    uint64_t b = s_lo;
    while (b <= s_hi) {
        uint64_t batch_off = g->block_offs[b];
        uint64_t b_end = b + 1u;
        while (b_end <= s_hi && g->block_offs[b_end + 1u] - batch_off <= c->io_cap)
            b_end++;
        uint64_t batch_len = g->block_offs[b_end] - batch_off;
        if (batch_len == 0 || batch_len > c->io_cap) {
            cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock batch length invalid", b);
            return -1;
        }
        if (gpt2_read_source(g, c->io, (size_t)batch_len, batch_off, &c->err, b,
                             "sparse tile read failed") != 0)
            return -1;

        for (uint64_t k = b; k < b_end; k++) {
            uint64_t rel = g->block_offs[k] - batch_off;
            uint64_t clen = g->block_offs[k + 1u] - g->block_offs[k];
            if (rel > batch_len || clen > batch_len - rel) {
                cursor_set_err(c, GPT2_E_CORRUPT, 0, "superblock slice out of batch bounds", k);
                return -1;
            }
            size_t bn = 0;
            const uint64_t *keys = sb_decode_into_slot(c, k, c->io + (size_t)rel, (size_t)clen, &bn);
            if (keys == NULL) {
                memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
                return -1;
            }
            for (size_t i = 0; i < bn; i++) {
                uint64_t code = keys[i];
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

    if (s_hi + 1u < nb && !bitset_test(g->sb_verified, s_hi + 1u) &&
        sb_load(c, s_hi + 1u, NULL) == NULL) {
        memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
        return -1;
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
 * Step 21: Time-Filtered Tile Rendering (Depth-Step Pruning + 4-Quad Parallel)
 * ============================================================================ */

#define TIME_LEAF_MAX_N 16u
#define TIME_PAR_MIN_PTS (UINT64_C(1) << 20)
#define TIME_MAX_EXTRA_THREADS 8u

static _Atomic unsigned g_time_extra_threads = 0;

struct time_tile_scratch {
    struct wm_interval iv[256];
    uint64_t cnts[256];
    uint64_t c_start[256];
    uint32_t c_px[256];
    uint32_t c_py[256];
    uint16_t bkts[WM_EXTRACT_MAX];
};

struct time_leaf_ctx {
    const uint16_t *bkts;
    uint64_t base_pos;
    uint64_t cur_pos;
    uint32_t lo;
    uint32_t hi;
    unsigned shift;
    uint64_t *counts;
    uint64_t matched;
};

static int time_leaf_scan_cb(const uint64_t *keys, size_t n, void *uctx)
{
    struct time_leaf_ctx *ctx = uctx;
    for (size_t i = 0; i < n; i++) {
        uint16_t bkt = ctx->bkts[ctx->cur_pos - ctx->base_pos];
        ctx->cur_pos++;
        if (bkt < ctx->lo || bkt > ctx->hi)
            continue;
        uint32_t wx = 0, wy = 0;
        geo_split(keys[i], &wx, &wy);
        ctx->counts[(((wy >> ctx->shift) & 0xFFu) << 8) | ((wx >> ctx->shift) & 0xFFu)]++;
        ctx->matched++;
    }
    return 0;
}

static enum gpt2_err_code map_wm_err(enum wm_err we)
{
    return we == WM_E_NOMEM ? GPT2_E_NOMEM : we == WM_E_IO ? GPT2_E_IO : we == WM_E_ARG ? GPT2_E_ARG : GPT2_E_CORRUPT;
}

static int scan_time_leaf(struct gpt2_cursor *cur, struct wm_cursor *wcur, unsigned zoom,
                          const struct wm_time_filter *flt, uint64_t first, uint64_t end,
                          uint16_t bkts[WM_EXTRACT_MAX], uint64_t counts[GPT2_TILE_PIXELS],
                          uint64_t *matched_out, enum gpt2_err_code *err_out)
{
    unsigned shift = 24u - zoom;
    uint64_t total_matched = 0;
    uint64_t pos = first;
    while (pos < end) {
        uint64_t rem = end - pos;
        uint64_t chunk = rem > WM_EXTRACT_MAX ? WM_EXTRACT_MAX : rem;
        if (wm_extract(wcur, pos, pos + chunk, bkts) != 0) {
            *err_out = map_wm_err(wm_cursor_error(wcur));
            return -1;
        }
        struct time_leaf_ctx lctx = {
            .bkts = bkts,
            .base_pos = pos,
            .cur_pos = pos,
            .lo = flt->lo,
            .hi = flt->hi,
            .shift = shift,
            .counts = counts,
            .matched = 0,
        };
        if (gpt2_scan(cur, pos, pos + chunk, time_leaf_scan_cb, &lctx) < 0) {
            *err_out = gpt2_cursor_error(cur)->code;
            return -1;
        }
        total_matched += lctx.matched;
        pos += chunk;
    }
    *matched_out += total_matched;
    return 0;
}

/* Depth-step tile refinement:
 * - Stage 0 (depth < 4): splits into <=256 16x16 blocks (depth 4) via one wm_range_count_many().
 * - Stage 1 (depth == 4): splits each surviving 16x16 block into <=64 2x2 sub-blocks (depth 7)
 *   to prune empty areas, then batches ALL surviving 2x2 sub-blocks' individual pixels (<=256,
 *   still sorted & non-overlapping in Z-order) into ONE single wm_range_count_many() call!
 * Only tiny cells (n <= TIME_LEAF_MAX_N = 16) call wm_extract(), avoiding scattered pread()s at
 * deep Wavelet Matrix levels while keeping stack frames tiny (< 512 bytes). */
static void gpt2_fail_err(enum gpt2_err_code *err_out, enum gpt2_err_code code, const char *what, uint64_t where,
                          int has_where, int sys_errno)
{
    *err_out = code;
    tilefile_record_error("gpt2", what, where, has_where, sys_errno);
}

static int refine_time_cell(struct gpt2_cursor *cur, struct wm_cursor *wcur, unsigned zoom,
                            const struct wm_time_filter *flt, unsigned depth, uint32_t px, uint32_t py,
                            uint64_t start_code, uint64_t first, uint64_t end, uint64_t expected_cnt,
                            struct time_tile_scratch *sc_stack, uint64_t counts[GPT2_TILE_PIXELS],
                            uint64_t *sum_out, enum gpt2_err_code *err_out)
{
    uint64_t n = end - first;
    if (n == 0u || expected_cnt == 0u)
        return 0;
    unsigned side = 256u >> depth;
    if (side == 1u) {
        counts[(py << 8) | px] += expected_cnt;
        *sum_out += expected_cnt;
        return 0;
    }
    if (n <= TIME_LEAF_MAX_N) {
        uint64_t got = 0;
        if (scan_time_leaf(cur, wcur, zoom, flt, first, end, sc_stack[0].bkts, counts, &got, err_out) != 0)
            return -1;
        if (got != expected_cnt) {
            gpt2_fail_err(err_out, GPT2_E_CORRUPT, "timed leaf count mismatch", first, 1, 0);
            return -1;
        }
        *sum_out += got;
        return 0;
    }

    if (depth < 4u) {
        unsigned step = 4u - depth; /* 3 or 4 -> 64 or 256 16x16 blocks */
        unsigned k_total = 1u << (2u * step);
        uint64_t child_span = UINT64_C(1) << (2u * (32u - zoom - 4u));
        struct time_tile_scratch *sc = &sc_stack[0];
        size_t ne = 0;
        uint64_t prev = first;
        for (unsigned ci = 0; ci < k_total && prev < end; ci++) {
            uint64_t cs = start_code + (uint64_t)ci * child_span;
            uint64_t c_lo = prev;
            uint64_t c_hi = end;
            if (ci + 1u < k_total) {
                if (gpt2_lower_bound(cur, c_lo, end, cs + child_span, &c_hi, NULL) != 0) {
                    *err_out = gpt2_cursor_error(cur)->code;
                    return -1;
                }
            }
            prev = c_hi;
            if (c_lo < c_hi) {
                uint32_t ox = 0, oy = 0;
                geo_split((uint64_t)ci, &ox, &oy);
                sc->iv[ne] = (struct wm_interval){c_lo, c_hi};
                sc->c_start[ne] = cs;
                sc->c_px[ne] = px + ox * 16u;
                sc->c_py[ne] = py + oy * 16u;
                ne++;
            }
        }
        if (ne == 0u)
            return 0;
        if (wm_range_count_many(wcur, sc->iv, ne, flt->lo, flt->hi, sc->cnts) != 0) {
            *err_out = map_wm_err(wm_cursor_error(wcur));
            return -1;
        }
        uint64_t child_sum = 0;
        for (size_t i = 0; i < ne; i++) {
            uint64_t cnt = sc->cnts[i];
            if (cnt == 0u)
                continue;
            uint64_t before = *sum_out;
            if (refine_time_cell(cur, wcur, zoom, flt, 4u, sc->c_px[i], sc->c_py[i], sc->c_start[i],
                                 sc->iv[i].a, sc->iv[i].b, cnt, sc_stack, counts, sum_out, err_out) != 0)
                return -1;
            child_sum += (*sum_out - before);
        }
        if (child_sum != expected_cnt) {
            gpt2_fail_err(err_out, GPT2_E_CORRUPT, "timed block child count mismatch", first, 1, 0);
            return -1;
        }
        return 0;
    }

    /* depth == 4 (16x16 block): step 1 = prune into <=64 2x2 sub-blocks (depth 7). */
    uint64_t sub_span = UINT64_C(1) << (2u * (32u - zoom - 7u));
    struct time_tile_scratch *sc7 = &sc_stack[1];
    size_t ne7 = 0;
    uint64_t prev = first;
    for (unsigned ci = 0; ci < 64u && prev < end; ci++) {
        uint64_t cs = start_code + (uint64_t)ci * sub_span;
        uint64_t c_lo = prev;
        uint64_t c_hi = end;
        if (ci + 1u < 64u) {
            if (gpt2_lower_bound(cur, c_lo, end, cs + sub_span, &c_hi, NULL) != 0) {
                *err_out = gpt2_cursor_error(cur)->code;
                return -1;
            }
        }
        prev = c_hi;
        if (c_lo < c_hi) {
            uint32_t ox = 0, oy = 0;
            geo_split((uint64_t)ci, &ox, &oy);
            sc7->iv[ne7] = (struct wm_interval){c_lo, c_hi};
            sc7->c_start[ne7] = cs;
            sc7->c_px[ne7] = px + ox * 2u;
            sc7->c_py[ne7] = py + oy * 2u;
            ne7++;
        }
    }
    if (ne7 == 0u)
        return 0;
    if (wm_range_count_many(wcur, sc7->iv, ne7, flt->lo, flt->hi, sc7->cnts) != 0) {
        *err_out = map_wm_err(wm_cursor_error(wcur));
        return -1;
    }

    /* Step 2: collect all non-empty 1x1 pixels of all surviving 2x2 sub-blocks into one sorted batch. */
    uint64_t pix_span = UINT64_C(1) << (2u * (32u - zoom - 8u));
    struct time_tile_scratch *sc8 = &sc_stack[2];
    size_t ne8 = 0;
    uint64_t leaf_sum = 0;
    uint64_t batch_expected = 0;
    for (size_t i = 0; i < ne7; i++) {
        uint64_t cnt7 = sc7->cnts[i];
        if (cnt7 == 0u)
            continue;
        uint64_t s_lo = sc7->iv[i].a, s_hi = sc7->iv[i].b;
        uint64_t s_start = sc7->c_start[i];
        /* Single-point shortcut: if this 2x2 sub-block holds 1 point, no WM call needed. */
        uint64_t first_code = 0;
        if (s_hi - s_lo == 1u) {
            if (gpt2_read_code(cur, s_lo, &first_code) != 0) {
                *err_out = gpt2_cursor_error(cur)->code;
                return -1;
            }
            uint32_t wx = 0, wy = 0;
            geo_split(first_code, &wx, &wy);
            unsigned shift = 24u - zoom;
            counts[(((wy >> shift) & 0xFFu) << 8) | ((wx >> shift) & 0xFFu)] += cnt7;
            *sum_out += cnt7;
            leaf_sum += cnt7;
            continue;
        }
        batch_expected += cnt7;
        uint64_t p_prev = s_lo;
        for (unsigned pi = 0; pi < 4u && p_prev < s_hi; pi++) {
            uint64_t ps = s_start + (uint64_t)pi * pix_span;
            uint64_t p_lo = p_prev;
            uint64_t p_hi = s_hi;
            if (pi + 1u < 4u) {
                if (gpt2_lower_bound(cur, p_lo, s_hi, ps + pix_span, &p_hi, NULL) != 0) {
                    *err_out = gpt2_cursor_error(cur)->code;
                    return -1;
                }
            }
            p_prev = p_hi;
            if (p_lo < p_hi) {
                sc8->iv[ne8] = (struct wm_interval){p_lo, p_hi};
                sc8->c_px[ne8] = sc7->c_px[i] + (pi & 1u);
                sc8->c_py[ne8] = sc7->c_py[i] + (pi >> 1);
                ne8++;
            }
        }
    }

    uint64_t pix_sum = 0;
    if (ne8 > 0u) {
        if (wm_range_count_many(wcur, sc8->iv, ne8, flt->lo, flt->hi, sc8->cnts) != 0) {
            *err_out = map_wm_err(wm_cursor_error(wcur));
            return -1;
        }
        for (size_t i = 0; i < ne8; i++) {
            uint64_t c8 = sc8->cnts[i];
            if (c8 > 0u) {
                counts[(sc8->c_py[i] << 8) | sc8->c_px[i]] += c8;
                *sum_out += c8;
                pix_sum += c8;
            }
        }
    }
    if (pix_sum != batch_expected || leaf_sum + pix_sum != expected_cnt) {
        gpt2_fail_err(err_out, GPT2_E_CORRUPT, "timed pixel sum mismatch", first, 1, 0);
        return -1;
    }
    return 0;
}

struct quad_job {
    const struct gpt2_file *g;
    unsigned zoom;
    const struct wm_time_filter *flt;
    uint32_t px, py;
    uint64_t start_code, first, end, expected_cnt;
    uint64_t *counts;
    uint64_t sum;
    enum gpt2_err_code err;
    char err_detail[192];
    int rc;
};

static void run_quad_job(struct quad_job *j)
{
    tilefile_clear_error();
    struct gpt2_cursor *cur = gpt2_cursor_new(j->g);
    struct wm_cursor *wcur = wm_cursor_new(j->g->wm);
    struct time_tile_scratch *sc = malloc(3u * sizeof *sc);
    if (cur == NULL || wcur == NULL || sc == NULL) {
        j->err = GPT2_E_NOMEM;
        j->rc = -1;
        tilefile_record_error("gpt2", "out of memory allocating quadrant cursor", 0, 0, ENOMEM);
    } else {
        j->rc = refine_time_cell(cur, wcur, j->zoom, j->flt, 1u, j->px, j->py, j->start_code, j->first, j->end,
                                 j->expected_cnt, sc, j->counts, &j->sum, &j->err);
    }
    if (j->rc != 0) {
        const char *d = tilefile_last_error();
        if (d[0] != '\0') {
            size_t len = strlen(d);
            if (len >= sizeof j->err_detail)
                len = sizeof j->err_detail - 1u;
            memcpy(j->err_detail, d, len);
            j->err_detail[len] = '\0';
        }
    }
    free(sc);
    wm_cursor_free(wcur);
    gpt2_cursor_free(cur);
}

static void *quad_worker_fn(void *arg)
{
    run_quad_job((struct quad_job *)arg);
    return NULL;
}

static unsigned claim_extra_threads(unsigned want)
{
    unsigned cur = atomic_load_explicit(&g_time_extra_threads, memory_order_relaxed);
    for (;;) {
        unsigned avail = cur < TIME_MAX_EXTRA_THREADS ? TIME_MAX_EXTRA_THREADS - cur : 0u;
        unsigned take = want < avail ? want : avail;
        if (take == 0u)
            return 0u;
        if (atomic_compare_exchange_weak_explicit(&g_time_extra_threads, &cur, cur + take,
                                                  memory_order_acq_rel, memory_order_relaxed))
            return take;
    }
}

static void release_extra_threads(unsigned n)
{
    if (n > 0u)
        atomic_fetch_sub_explicit(&g_time_extra_threads, n, memory_order_release);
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
    if (!flt->active) {
        struct gpt2_cursor *cur = gpt2_cursor_new(g);
        if (cur == NULL) {
            gpt2_fail_err(err_out, GPT2_E_NOMEM, "out of memory allocating cursor", 0, 0, ENOMEM);
            return -1;
        }
        int rc = gpt2_tile_counts(cur, zoom, x, y, counts, points_out);
        if (rc != 0)
            *err_out = gpt2_cursor_error(cur)->code;
        gpt2_cursor_free(cur);
        return rc;
    }
    if (g->wm == NULL) {
        *err_out = GPT2_E_ARG;
        return -1;
    }
    if (flt->empty)
        return 0;

    struct gpt2_cursor *cur = gpt2_cursor_new(g);
    struct wm_cursor *wcur = wm_cursor_new(g->wm);
    struct time_tile_scratch *sc = malloc(3u * sizeof *sc);
    if (cur == NULL || wcur == NULL || sc == NULL) {
        free(sc);
        wm_cursor_free(wcur);
        gpt2_cursor_free(cur);
        gpt2_fail_err(err_out, GPT2_E_NOMEM, "out of memory allocating timed tile state", 0, 0, ENOMEM);
        return -1;
    }

    uint64_t low = zoom == 0u ? 0u : geo_code((uint32_t)((uint64_t)x << (32u - zoom)),
                                              (uint32_t)((uint64_t)y << (32u - zoom)));
    uint64_t high = zoom == 0u ? UINT64_MAX : (low | (UINT64_MAX >> (2u * zoom)));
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
    if (tile_lo == tile_hi)
        goto cleanup;

    uint64_t tile_total = 0;
    if (wm_range_count(wcur, tile_lo, tile_hi, flt->lo, flt->hi, &tile_total) != 0) {
        *err_out = map_wm_err(wm_cursor_error(wcur));
        rc = -1;
        goto cleanup;
    }
    if (tile_total == 0u)
        goto cleanup;

    /* 4-quadrant parallelism for large tiles (>= 1M raw points) with >= 2 non-empty quadrants. */
    if (tile_hi - tile_lo >= TIME_PAR_MIN_PTS) {
        uint64_t qspan = UINT64_C(1) << (2u * (31u - zoom));
        uint64_t qcut[5] = {tile_lo, 0, 0, 0, tile_hi};
        for (unsigned q = 1u; q < 4u; q++) {
            if (gpt2_lower_bound(cur, qcut[q - 1u], tile_hi, low + (uint64_t)q * qspan, &qcut[q], NULL) != 0) {
                *err_out = gpt2_cursor_error(cur)->code;
                rc = -1;
                goto cleanup;
            }
        }
        struct wm_interval qiv[4];
        uint64_t qcnt[4] = {0, 0, 0, 0};
        for (unsigned q = 0u; q < 4u; q++)
            qiv[q] = (struct wm_interval){qcut[q], qcut[q + 1u]};
        if (wm_range_count_many(wcur, qiv, 4u, flt->lo, flt->hi, qcnt) != 0) {
            *err_out = map_wm_err(wm_cursor_error(wcur));
            rc = -1;
            goto cleanup;
        }
        if (qcnt[0] + qcnt[1] + qcnt[2] + qcnt[3] != tile_total) {
            gpt2_fail_err(err_out, GPT2_E_CORRUPT, "timed quadrant count mismatch", tile_lo, 1, 0);
            rc = -1;
            goto cleanup;
        }

        struct quad_job jobs[4];
        unsigned njobs = 0;
        for (unsigned q = 0u; q < 4u; q++) {
            if (qcnt[q] == 0u)
                continue;
            jobs[njobs++] = (struct quad_job){
                .g = g,
                .zoom = zoom,
                .flt = flt,
                .px = (q & 1u) * 128u,
                .py = (q >> 1) * 128u,
                .start_code = low + (uint64_t)q * qspan,
                .first = qcut[q],
                .end = qcut[q + 1u],
                .expected_cnt = qcnt[q],
                .counts = counts,
                .sum = 0,
                .err = GPT2_OK,
                .rc = 0,
            };
        }

        unsigned claimed = njobs > 1u ? claim_extra_threads(njobs - 1u) : 0u;
        pthread_t tids[3];
        unsigned spawned = 0;
        if (claimed > 0u) {
            pthread_attr_t attr;
            if (pthread_attr_init(&attr) == 0) {
                (void)pthread_attr_setstacksize(&attr, 512u * 1024u);
                sigset_t block_set, saved_set;
                sigemptyset(&block_set);
                sigaddset(&block_set, SIGINT);
                sigaddset(&block_set, SIGTERM);
                sigaddset(&block_set, SIGHUP);
                sigaddset(&block_set, SIGQUIT);
                sigaddset(&block_set, SIGPIPE);
                if (pthread_sigmask(SIG_BLOCK, &block_set, &saved_set) == 0) {
                    for (unsigned i = 0; i < claimed; i++) {
                        if (pthread_create(&tids[spawned], &attr, quad_worker_fn, &jobs[1u + i]) == 0)
                            spawned++;
                        else
                            break;
                    }
                    pthread_sigmask(SIG_SETMASK, &saved_set, NULL);
                }
                pthread_attr_destroy(&attr);
            }
        }

        /* Caller handles job 0 plus any jobs not spawned onto worker threads. */
        if (njobs > 0u) {
            tilefile_clear_error();
            jobs[0].rc = refine_time_cell(cur, wcur, zoom, flt, 1u, jobs[0].px, jobs[0].py, jobs[0].start_code,
                                          jobs[0].first, jobs[0].end, jobs[0].expected_cnt, sc, counts, &jobs[0].sum,
                                          &jobs[0].err);
            if (jobs[0].rc != 0) {
                const char *d = tilefile_last_error();
                size_t len = strlen(d);
                if (len >= sizeof jobs[0].err_detail)
                    len = sizeof jobs[0].err_detail - 1u;
                memcpy(jobs[0].err_detail, d, len);
                jobs[0].err_detail[len] = '\0';
            }
        }
        for (unsigned i = 1u + spawned; i < njobs; i++) {
            tilefile_clear_error();
            jobs[i].rc = refine_time_cell(cur, wcur, zoom, flt, 1u, jobs[i].px, jobs[i].py, jobs[i].start_code,
                                          jobs[i].first, jobs[i].end, jobs[i].expected_cnt, sc, counts, &jobs[i].sum,
                                          &jobs[i].err);
            if (jobs[i].rc != 0) {
                const char *d = tilefile_last_error();
                size_t len = strlen(d);
                if (len >= sizeof jobs[i].err_detail)
                    len = sizeof jobs[i].err_detail - 1u;
                memcpy(jobs[i].err_detail, d, len);
                jobs[i].err_detail[len] = '\0';
            }
        }
        for (unsigned i = 0; i < spawned; i++)
            pthread_join(tids[i], NULL);
        release_extra_threads(claimed);

        uint64_t sum = 0;
        for (unsigned i = 0; i < njobs; i++) {
            if (jobs[i].rc != 0) {
                *err_out = jobs[i].err;
                tilefile_clear_error();
                if (jobs[i].err_detail[0] != '\0')
                    tilefile_record_error(NULL, jobs[i].err_detail, 0, 0, 0);
                rc = -1;
                goto cleanup;
            }
            sum += jobs[i].sum;
        }
        if (sum != tile_total) {
            gpt2_fail_err(err_out, GPT2_E_CORRUPT, "timed parallel quadrant sum mismatch", tile_lo, 1, 0);
            rc = -1;
            goto cleanup;
        }
        *points_out = sum;
        goto cleanup;
    }

    uint64_t sum = 0;
    rc = refine_time_cell(cur, wcur, zoom, flt, 0u, 0u, 0u, low, tile_lo, tile_hi, tile_total, sc, counts, &sum,
                          err_out);
    if (rc == 0 && sum != tile_total) {
        gpt2_fail_err(err_out, GPT2_E_CORRUPT, "timed tile pixel total mismatch", tile_lo, 1, 0);
        rc = -1;
    } else if (rc == 0) {
        *points_out = sum;
    }

cleanup:
    if (rc != 0)
        memset(counts, 0, GPT2_TILE_PIXELS * sizeof counts[0]);
    free(sc);
    wm_cursor_free(wcur);
    gpt2_cursor_free(cur);
    return rc;
}
