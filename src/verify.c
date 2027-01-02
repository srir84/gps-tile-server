/* verify.c: streaming O(1)-RAM integrity verifier for v1 .gpt and v2 .gpt2 files declared in
 * verify.h (DESIGN §12.9, step 29). Never calls mmap; verifies every CRC-32, canonical FOR-64
 * encoding, sorted order, header stats, lockstep 25-zoom pyramid blobs, zero alignment padding,
 * and Wavelet Matrix chunks + extrema in a small heap: ~1.4 MiB, or for a file with times ~6 MiB and 4 MiB more per billion
 * points. */
#define _POSIX_C_SOURCE 200809L /* open, fstat, pread with -std=c11 */

#include "verify.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef GPSTILES_WASM
#include <sys/stat.h>
#endif
#include <unistd.h>
#include <zlib.h>

#include "build.h"
#include "columns.h"
#include "for64.h"
#include "geo.h"
#include "gpt2.h"
#include "import.h"
#include "sys.h"
#include "tilefile.h"
#include "tracks.h"
#include "values.h"
#include "wm.h"

#define VR_STAGE_BYTES (64u * 1024u)
#define VR_DIR_BUF_BYTES (32u * 1024u)
#define VR_Z_PIDX_BYTES 2048u
#define VR_Z_BLOB_BYTES 4096u
#define VR_HIST_BUCKETS 65536u
#define VR_CRC_CHUNK (16u * 1024u * 1024u)
#define VR_PREAD_MAX (1024u * 1024u * 1024u)

static uint16_t load_le16(const unsigned char *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t load_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t load_le64(const unsigned char *p)
{
    return (uint64_t)load_le32(p) | ((uint64_t)load_le32(p + 4) << 32);
}

static uint32_t vr_crc32(uint32_t crc, const unsigned char *buf, size_t len)
{
    while (len > 0u) {
        size_t take = len > VR_CRC_CHUNK ? VR_CRC_CHUNK : len;
        crc = (uint32_t)crc32(crc, buf, (uInt)take);
        buf += take;
        len -= take;
    }
    return crc;
}

static uint32_t vr_bit_width_u32(uint32_t v)
{
    if (v == 0u)
        return 1u;
    uint32_t w = 0u;
    while (v != 0u) {
        w++;
        v >>= 1;
    }
    return w;
}

/* Matches gpt2_mix64 / gpt2_fp_u64 in src/gpt2.c for identical 128-bit content fingerprints. */
static uint64_t vr_mix64(uint64_t x)
{
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

static void vr_fp_u64(uint64_t *a, uint64_t *b, uint64_t v)
{
    *a = vr_mix64(*a ^ v);
    *b = vr_mix64(*b + v + UINT64_C(0x9e3779b97f4a7c15));
}

static void vr_set_err(struct verify_result *r, enum verify_status st, const char *section, int sys_err,
                       const char *fmt, ...)
{
    if (r->status != VERIFY_OK)
        return;
    r->status = st;
    r->sys_errno = sys_err;
    snprintf(r->section, sizeof r->section, "%s", section != NULL ? section : "file");
    if (st == VERIFY_NO_MEMORY)
        fmt = "out of memory"; /* whatever it was needed for */
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->message, sizeof r->message, fmt, ap);
    va_end(ap);
    for (size_t i = 0; r->message[i] != '\0'; i++) {
        unsigned char c = (unsigned char)r->message[i];
        if (c < 0x20u || c >= 0x7fu)
            r->message[i] = '?';
    }
}

/* ---- Bounded Pure-pread() / Buffer Source ---- */

struct vr_src {
    int fd;                   /* >= 0 for fd mode, -1 for buffer mode */
    const unsigned char *buf; /* non-NULL in buffer mode */
    uint64_t size;
};

static int vr_read_exact(const struct vr_src *s, unsigned char *dst, size_t len, uint64_t off,
                         struct verify_result *r, const char *section)
{
    if (off > s->size || len > s->size - off) {
        vr_set_err(r, VERIFY_CORRUPT, section, 0, "%s truncated at offset %" PRIu64 " (need %zu bytes)",
                   section, off, len);
        return -1;
    }
    if (len == 0u)
        return 0;
    if (s->buf != NULL) {
        memcpy(dst, s->buf + (size_t)off, len);
        return 0;
    }
    size_t done = 0u;
    while (done < len) {
        size_t rem = len - done;
        if (rem > VR_PREAD_MAX)
            rem = VR_PREAD_MAX;
        uint64_t cur = off + (uint64_t)done;
        if (cur > (uint64_t)INT64_MAX) {
            vr_set_err(r, VERIFY_CORRUPT, section, 0, "%s offset overflow %" PRIu64, section, cur);
            return -1;
        }
        ssize_t got = sys_pread(s->fd, dst + done, rem, (off_t)cur);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            int e = errno != 0 ? errno : EIO;
            vr_set_err(r, VERIFY_IO_ERROR, section, e, "%s read failed at offset %" PRIu64 ": %s", section, cur,
                       strerror(e));
            return -1;
        }
        if (got == 0) {
            vr_set_err(r, VERIFY_CORRUPT, section, 0, "%s unexpected EOF at offset %" PRIu64, section, cur);
            return -1;
        }
        done += (size_t)got;
    }
    return 0;
}

/* ---- Sequential Buffered Stream Reader (O(1) RAM with optional running CRC-32) ---- */

struct vr_stream {
    const struct vr_src *src;
    uint64_t pos;
    uint64_t end;
    unsigned char *buf;
    size_t cap;
    size_t off;
    size_t len;
    uint32_t crc;
    int track_crc;
};

static APART void vr_stream_init(struct vr_stream *st, const struct vr_src *src, uint64_t start, uint64_t end,
                           unsigned char *buf, size_t cap, int track_crc)
{
    st->src = src;
    st->pos = start;
    st->end = end;
    st->buf = buf;
    st->cap = cap;
    st->off = 0u;
    st->len = 0u;
    st->crc = 0u;
    st->track_crc = track_crc;
}

static APART uint64_t vr_stream_remaining(const struct vr_stream *st)
{
    return (st->end - st->pos) + (uint64_t)(st->len - st->off);
}

static int vr_stream_refill(struct vr_stream *st, struct verify_result *r, const char *section)
{
    st->off = 0u;
    st->len = 0u;
    if (st->pos >= st->end)
        return 0;
    uint64_t rem = st->end - st->pos;
    size_t take = rem > (uint64_t)st->cap ? st->cap : (size_t)rem;
    if (vr_read_exact(st->src, st->buf, take, st->pos, r, section) != 0)
        return -1;
    st->pos += (uint64_t)take;
    st->len = take;
    if (st->track_crc)
        st->crc = vr_crc32(st->crc, st->buf, take);
    return 1;
}

static int vr_stream_read(struct vr_stream *st, unsigned char *dst, size_t n, struct verify_result *r,
                          const char *section)
{
    while (n > 0u) {
        if (st->off == st->len) {
            int rc = vr_stream_refill(st, r, section);
            if (rc < 0)
                return -1;
            if (rc == 0) {
                vr_set_err(r, VERIFY_CORRUPT, section, 0, "%s truncated stream at offset %" PRIu64, section, st->pos);
                return -1;
            }
        }
        size_t avail = st->len - st->off;
        size_t take = n < avail ? n : avail;
        memcpy(dst, st->buf + st->off, take);
        st->off += take;
        dst += take;
        n -= take;
    }
    return 0;
}

static int vr_stream_read_byte(struct vr_stream *st, unsigned char *b_out, struct verify_result *r,
                               const char *section)
{
    if (st->off == st->len) {
        int rc = vr_stream_refill(st, r, section);
        if (rc < 0)
            return -1;
        if (rc == 0) {
            vr_set_err(r, VERIFY_CORRUPT, section, 0, "%s unexpected end of blob at offset %" PRIu64, section,
                       st->pos);
            return -1;
        }
    }
    *b_out = st->buf[st->off++];
    return 0;
}

/* Canonical LEB128 decoder matching decode_leb128() in src/gpt2.c (rejects overlong/overflow). */
static int vr_stream_read_leb128(struct vr_stream *st, uint64_t *val_out, struct verify_result *r,
                                 const char *section, uint64_t tile_key)
{
    unsigned char b0 = 0u;
    if (vr_stream_read_byte(st, &b0, r, section) != 0)
        return -1;
    if ((b0 & 0x80u) == 0u) {
        *val_out = b0;
        return 0;
    }
    uint64_t v = (uint64_t)(b0 & 0x7Fu);
    unsigned shift = 7u;
    size_t bytes = 1u;
    for (;;) {
        if (bytes >= 10u) {
            vr_set_err(r, VERIFY_CORRUPT, section, 0, "pyramid blob LEB128 overflow in tile_key=%" PRIu64, tile_key);
            return -1;
        }
        unsigned char b = 0u;
        if (vr_stream_read_byte(st, &b, r, section) != 0)
            return -1;
        bytes++;
        if (bytes == 10u && b > 1u) {
            vr_set_err(r, VERIFY_CORRUPT, section, 0, "pyramid blob 64-bit LEB128 overflow in tile_key=%" PRIu64,
                       tile_key);
            return -1;
        }
        if (b == 0u) {
            vr_set_err(r, VERIFY_CORRUPT, section, 0, "pyramid blob non-minimal LEB128 in tile_key=%" PRIu64,
                       tile_key);
            return -1;
        }
        v |= (uint64_t)(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0u) {
            *val_out = v;
            return 0;
        }
        shift += 7u;
    }
}

/* ---- Exact Header Stats Accumulator (the same numbers as src/build.c's) ---- */

/* Codes come in ascending order, so the points of one pixel follow each other at every zoom. Most neighbours share their
 * pixel at most zooms: only pixels that end cost time. */
struct vr_stats {
    struct build_header h;
    uint64_t last;                    /* the code before */
    uint64_t since[GEO_MAX_ZOOM + 1]; /* points before the pixel it is in */
    uint64_t *hist_x;
    uint64_t *hist_y;
};

struct vr_zstate;
static int vr_z_pixel(struct vr_zstate *zs, const struct vr_src *src, uint64_t code, uint64_t points,
                      struct verify_result *r);

/* Ends the last code's pixel at every zoom where the next code is in another one. `changed` holds the bits that differ
 * between the two, `at` is how many points there have been, `zs` (or NULL) the pyramid's state per zoom. */
static int vr_end_pixels(struct vr_stats *s, struct vr_zstate *const zs[GEO_MAX_ZOOM + 1], const struct vr_src *src,
                         uint64_t changed, uint64_t at, struct verify_result *r)
{
    struct build_header *h = &s->h;
    const unsigned bit = 63u - (unsigned)__builtin_clzll(changed);
    uint32_t x = 0u, y = 0u;
    geo_split(s->last, &x, &y);
    if (h->count == 0u) {
        h->min_x = h->max_x = x;
        h->min_y = h->max_y = y;
    }
    h->count = at;
    h->min_x = x < h->min_x ? x : h->min_x;
    h->max_x = x > h->max_x ? x : h->max_x;
    h->min_y = y < h->min_y ? y : h->min_y;
    h->max_y = y > h->max_y ? y : h->max_y;
    for (unsigned z = GEO_MAX_ZOOM + 1u; z-- > 0u && bit + 2u * z >= 48u;) {
        const uint64_t points = at - s->since[z];
        s->since[z] = at;
        if (points > h->max_pixel_count[z])
            h->max_pixel_count[z] = points;
        if (z == 8u) { /* a pixel as wide and as high as a bucket */
            s->hist_x[x >> 16] += points;
            s->hist_y[y >> 16] += points;
        }
        if (zs != NULL && vr_z_pixel(zs[z], src, s->last, points, r) != 0)
            return -1;
    }
    return 0;
}

static uint32_t vr_bucket_of_rank(const uint64_t *hist, uint64_t rank)
{
    uint64_t seen = 0u;
    uint32_t b = 0u;
    for (; b < VR_HIST_BUCKETS - 1u; b++) {
        seen += hist[b];
        if (seen > rank)
            break;
    }
    return b;
}

static void vr_compute_view(uint64_t count, const uint64_t *hx, const uint64_t *hy, uint64_t div, uint32_t *min_x,
                            uint32_t *min_y, uint32_t *max_x, uint32_t *max_y)
{
    if (count == 0u) {
        *min_x = *min_y = *max_x = *max_y = 0u;
        return;
    }
    uint64_t cut = count / div;
    *min_x = vr_bucket_of_rank(hx, cut) << 16;
    *min_y = vr_bucket_of_rank(hy, cut) << 16;
    *max_x = (vr_bucket_of_rank(hx, count - 1u - cut) << 16) | 0xFFFFu;
    *max_y = (vr_bucket_of_rank(hy, count - 1u - cut) << 16) | 0xFFFFu;
}

static int vr_check_header_stats(const struct build_header *want, const struct vr_stats *got, int allow_legacy_1pct,
                                 int *legacy_used_out, struct verify_result *r)
{
    if (got->h.min_x != want->min_x || got->h.min_y != want->min_y || got->h.max_x != want->max_x ||
        got->h.max_y != want->max_y) {
        vr_set_err(r, VERIFY_CORRUPT, "stats", 0, "bounds mismatch vs point data");
        return -1;
    }
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++) {
        if (got->h.max_pixel_count[z] != want->max_pixel_count[z]) {
            vr_set_err(r, VERIFY_CORRUPT, "stats", 0,
                       "max_pixel_count[%u] mismatch (header=%" PRIu64 ", actual=%" PRIu64 ")", z,
                       want->max_pixel_count[z], got->h.max_pixel_count[z]);
            return -1;
        }
    }
    uint32_t vx0 = 0u, vy0 = 0u, vx1 = 0u, vy1 = 0u;
    vr_compute_view(got->h.count, got->hist_x, got->hist_y, 20u, &vx0, &vy0, &vx1, &vy1);
    if (vx0 == want->view_min_x && vy0 == want->view_min_y && vx1 == want->view_max_x && vy1 == want->view_max_y) {
        if (legacy_used_out != NULL)
            *legacy_used_out = 0;
        return 0;
    }
    if (allow_legacy_1pct && got->h.count > 0u) {
        vr_compute_view(got->h.count, got->hist_x, got->hist_y, 100u, &vx0, &vy0, &vx1, &vy1);
        if (vx0 == want->view_min_x && vy0 == want->view_min_y && vx1 == want->view_max_x &&
            vy1 == want->view_max_y) {
            if (legacy_used_out != NULL)
                *legacy_used_out = 1;
            return 0;
        }
    }
    vr_set_err(r, VERIFY_CORRUPT, "stats", 0, "view_box mismatch vs point data");
    return -1;
}

/* ---- v1 .gpt Streaming Verification (O(1) RAM, pread(), zero mmap) ---- */

static int vr_is_v1_placeholder(const unsigned char h[BUILD_HEADER_SIZE])
{
    if (memcmp(h, BUILD_MAGIC, 8) != 0 || load_le32(h + 8) != 0u || load_le32(h + 12) != BUILD_HEADER_SIZE)
        return 0;
    for (size_t i = 16u; i < BUILD_HEADER_SIZE; i++) {
        if (h[i] != 0u)
            return 0;
    }
    return 1;
}

static enum verify_status verify_v1(const struct vr_src *src, const unsigned char hbuf[BUILD_HEADER_SIZE],
                                    struct verify_result *r)
{
    r->format = 1;
    uint32_t ver = load_le32(hbuf + 8);
    if (ver == 0u) {
        if (vr_is_v1_placeholder(hbuf)) {
            vr_set_err(r, VERIFY_UNFINISHED, "header", 0, "unfinished v1 build (placeholder version=0)");
            return r->status;
        }
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "header version=0 on non-placeholder v1 header (offset 8)");
        return r->status;
    }
    if (ver != BUILD_VERSION) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "unsupported v1 header version %" PRIu32 " (offset 8)", ver);
        return r->status;
    }
    if (load_le32(hbuf + 12) != BUILD_HEADER_SIZE) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "invalid v1 header_size %" PRIu32 " (offset 12)",
                   load_le32(hbuf + 12));
        return r->status;
    }
    uint64_t count = load_le64(hbuf + 16);
    if (src->size > (uint64_t)INT64_MAX || count > (src->size - BUILD_HEADER_SIZE) / 8u ||
        src->size - BUILD_HEADER_SIZE != count * 8u) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "v1 file size %" PRIu64 " does not match count=%" PRIu64,
                   src->size, count);
        return r->status;
    }

    struct build_header hdr;
    memset(&hdr, 0, sizeof hdr);
    hdr.count = count;
    hdr.min_x = load_le32(hbuf + 24);
    hdr.min_y = load_le32(hbuf + 28);
    hdr.max_x = load_le32(hbuf + 32);
    hdr.max_y = load_le32(hbuf + 36);
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++)
        hdr.max_pixel_count[z] = load_le64(hbuf + 40u + 8u * z);
    hdr.view_min_x = load_le32(hbuf + 240);
    hdr.view_min_y = load_le32(hbuf + 244);
    hdr.view_max_x = load_le32(hbuf + 248);
    hdr.view_max_y = load_le32(hbuf + 252);
    if (!tilefile_stats_possible(&hdr)) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "impossible v1 header stats");
        return r->status;
    }
    r->count = count;
    if (count == 0u)
        return VERIFY_OK;

    struct vr_stats stats;
    memset(&stats, 0, sizeof stats);
    stats.hist_x = sys_calloc(VR_HIST_BUCKETS, sizeof(uint64_t));
    stats.hist_y = sys_calloc(VR_HIST_BUCKETS, sizeof(uint64_t));
    unsigned char *stage = sys_malloc(VR_STAGE_BYTES);
    if (stats.hist_x == NULL || stats.hist_y == NULL || stage == NULL) {
        free(stats.hist_x);
        free(stats.hist_y);
        free(stage);
        vr_set_err(r, VERIFY_NO_MEMORY, "file", ENOMEM, "out of memory");
        return r->status;
    }

    uint64_t idx = 0u;
    uint64_t prev = 0u;
    uint64_t pos = BUILD_HEADER_SIZE;
    while (idx < count) {
        uint64_t rem = count - idx;
        size_t take = rem > (VR_STAGE_BYTES / 8u) ? (VR_STAGE_BYTES / 8u) : (size_t)rem;
        size_t bytes = take * 8u;
        if (vr_read_exact(src, stage, bytes, pos, r, "points") != 0)
            break;
        for (size_t i = 0u; i < take; i++) {
            uint64_t code = load_le64(stage + 8u * i);
            if ((idx > 0u || i > 0u) && code < prev) {
                uint64_t bad_i = idx + (uint64_t)i;
                vr_set_err(r, VERIFY_CORRUPT, "points", 0, "unsorted v1 code at point %" PRIu64 " (offset %" PRIu64 ")",
                           bad_i, BUILD_HEADER_SIZE + bad_i * 8u);
                goto done;
            }
            prev = code;
            if (stats.last != code && idx + i > 0u)
                (void)vr_end_pixels(&stats, NULL, src, stats.last ^ code, idx + i, r);
            stats.last = code;
        }
        pos += (uint64_t)bytes;
        idx += (uint64_t)take;
    }
    if (r->status == VERIFY_OK) {
        (void)vr_end_pixels(&stats, NULL, src, UINT64_MAX, count, r);
        (void)vr_check_header_stats(&hdr, &stats, 1, &r->legacy_1pct, r);
    }

done:
    free(stats.hist_x);
    free(stats.hist_y);
    free(stage);
    return r->status;
}

/* ---- v2 .gpt2 Streaming Lockstep Verification (O(1) RAM) ---- */

struct vr_v2_meta {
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
    int64_t t_epoch;
    uint32_t t_step;
    uint32_t wm_crc32;
    uint32_t wm_bits;
    int64_t grid_anchor;
    int64_t slot_index;
    int64_t t_data_min;
    uint64_t order_off, order_size;    /* the points in the order of their times; size 0: there are none */
    uint64_t seconds_off, seconds_size; /* their seconds; size 0: none, or all are 0 */
    uint64_t values_off, values_size; /* and their values */
    uint64_t tracks_off, tracks_size; /* and all of that name by name of a category */
    uint32_t order_crc32, seconds_crc32, values_crc32, tracks_crc32;
};

static APART int vr_is_v2_placeholder(const unsigned char h[GPT2_HEADER_SIZE])
{
    if (memcmp(h, GPT2_MAGIC, 8) != 0 || load_le32(h + 8) != 0u || load_le32(h + 12) != GPT2_HEADER_SIZE ||
        load_le32(h + 264) != FOR64_SUPER || load_le32(h + 268) != FOR64_BLOCK)
        return 0;
    for (size_t i = 16u; i < GPT2_HEADER_SIZE; i++) {
        if (i >= 264u && i < 272u)
            continue;
        if (h[i] != 0u)
            return 0;
    }
    return 1;
}

static int vr_parse_v2_header(const unsigned char in[GPT2_HEADER_SIZE], uint64_t actual_size,
                              struct build_header *h, struct vr_v2_meta *m, struct verify_result *r)
{
    uint32_t version = load_le32(in + 8);
    if (version == 0u) {
        if (vr_is_v2_placeholder(in)) {
            vr_set_err(r, VERIFY_UNFINISHED, "header", 0, "unfinished v2 build (placeholder version=0)");
            return -1;
        }
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "header version=0 on non-placeholder v2 header (offset 8)");
        return -1;
    }
    if (version != GPT2_VERSION) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "unsupported v2 header version %" PRIu32 " (offset 8)", version);
        return -1;
    }
    if (load_le32(in + 12) != GPT2_HEADER_SIZE) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "invalid v2 header_size %" PRIu32 " (offset 12)",
                   load_le32(in + 12));
        return -1;
    }

    unsigned char copy[GPT2_HEADER_SIZE];
    memcpy(copy, in, GPT2_HEADER_SIZE);
    memset(copy + 16, 0, 4);
    uint32_t want_crc = vr_crc32(0u, copy, GPT2_HEADER_SIZE);
    uint32_t got_crc = load_le32(in + 16);
    if (want_crc != got_crc) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0,
                   "header CRC-32 mismatch (offset 0..511, stored=0x%08" PRIx32 ", actual=0x%08" PRIx32 ")",
                   got_crc, want_crc);
        return -1;
    }

    uint32_t flags = load_le32(in + 20);
    if ((flags & ~(GPT2_FLAG_WM_TIME | GPT2_FLAG_EPOCH_SLOT | GPT2_FLAG_LOCAL_WM_BASE | GPT2_FLAG_SECTIONS | GPT2_FLAG_SECONDS)) != 0u) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "unknown header flags 0x%08" PRIx32 " (offset 20)", flags);
        return -1;
    }
    if ((flags & (GPT2_FLAG_EPOCH_SLOT | GPT2_FLAG_SECONDS)) != 0u && (flags & GPT2_FLAG_WM_TIME) == 0u) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "epoch-slot or seconds flag set without WM time flag (offset 20)");
        return -1;
    }
    if ((flags & GPT2_FLAG_LOCAL_WM_BASE) != 0u && (flags & GPT2_FLAG_EPOCH_SLOT) == 0u) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "local time base flag set without epoch-slot flag (offset 20)");
        return -1;
    }
    size_t res_start = (flags & GPT2_FLAG_EPOCH_SLOT) != 0u ? 404u : 380u;
    for (size_t i = res_start; i < GPT2_HEADER_SIZE; i++) {
        if (in[i] != 0u && !((flags & GPT2_FLAG_SECTIONS) != 0u && i >= 408u && i < 504u)) {
            vr_set_err(r, VERIFY_CORRUPT, "header", 0, "non-zero reserved header byte at offset %zu", i);
            return -1;
        }
    }
    if (load_le32(in + 264) != FOR64_SUPER || load_le32(in + 268) != FOR64_BLOCK) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "invalid FOR-64 block parameters in header (offset 264..271)");
        return -1;
    }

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
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++)
        h->max_pixel_count[z] = load_le64(in + 64u + 8u * z);
    if (!tilefile_stats_possible(h)) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "impossible header stats");
        return -1;
    }

    memset(m, 0, sizeof *m);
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
    m->t_epoch = (int64_t)load_le64(in + 360);
    m->t_step = load_le32(in + 368);
    m->wm_crc32 = load_le32(in + 372);
    m->wm_bits = load_le32(in + 376);
    if ((flags & GPT2_FLAG_EPOCH_SLOT) != 0u) {
        m->grid_anchor = (int64_t)load_le64(in + 380);
        m->slot_index = (int64_t)load_le64(in + 388);
        m->t_data_min = (int64_t)load_le64(in + 396);
    }

    if (m->pyr_thresh < GPT2_MIN_PYR_THRESH || m->pyr_thresh > GPT2_MAX_PYR_THRESH) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "invalid pyr_thresh %" PRIu64, m->pyr_thresh);
        return -1;
    }
    uint64_t expected_blocks = h->count / FOR64_SUPER + (h->count % FOR64_SUPER != 0u ? 1u : 0u);
    if (m->block_count != expected_blocks) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "block_count mismatch (%" PRIu64 " vs %" PRIu64 ")",
                   m->block_count, expected_blocks);
        return -1;
    }
    if ((h->count < m->pyr_thresh) != (m->pidx_count == 0u)) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "pidx_count %" PRIu64 " contradicts count/pyr_thresh",
                   m->pidx_count);
        return -1;
    }
    if (m->file_size != actual_size || m->file_size > (uint64_t)INT64_MAX) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "file_size mismatch (header=%" PRIu64 ", actual=%" PRIu64 ")",
                   m->file_size, actual_size);
        return -1;
    }
    if (m->sb_off != GPT2_HEADER_SIZE || m->pyr_off < m->sb_off || m->dir_off < m->pyr_off ||
        m->dir_off > m->file_size || (m->pidx_count == 0u && m->dir_off != m->pyr_off)) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "invalid section offsets in header");
        return -1;
    }

    uint64_t sb_bytes = m->pyr_off - m->sb_off;
    uint64_t full_sbs = h->count / FOR64_SUPER;
    size_t tail_n = (size_t)(h->count % FOR64_SUPER);
    uint64_t full_min = (uint64_t)for64_min_bytes(FOR64_SUPER);
    uint64_t full_max = (uint64_t)for64_max_bytes(FOR64_SUPER);
    uint64_t tail_min = tail_n > 0u ? (uint64_t)for64_min_bytes(tail_n) : 0u;
    uint64_t tail_max = tail_n > 0u ? (uint64_t)for64_max_bytes(tail_n) : 0u;
    if (full_sbs > (UINT64_MAX - tail_min) / full_min || sb_bytes < full_sbs * full_min + tail_min ||
        (full_sbs <= (UINT64_MAX - tail_max) / full_max && sb_bytes > full_sbs * full_max + tail_max)) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "superblock section bytes %" PRIu64 " out of FOR-64 bounds",
                   sb_bytes);
        return -1;
    }

    uint64_t max_per_zoom = h->count / m->pyr_thresh;
    uint64_t max_pidx = max_per_zoom <= UINT64_MAX / (GEO_MAX_ZOOM + 1u)
                            ? max_per_zoom * (GEO_MAX_ZOOM + 1u)
                            : UINT64_MAX;
    if (m->pidx_count > max_pidx || m->pidx_count > m->dir_off - m->pyr_off) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "pidx_count %" PRIu64 " exceeds bounds", m->pidx_count);
        return -1;
    }

    if (m->block_count > (UINT64_MAX - 8u) / 20u) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "directory byte size overflow");
        return -1;
    }
    uint64_t dir_bytes = m->block_count * 20u + 8u;
    if (dir_bytes > m->file_size - m->dir_off || m->pidx_off != m->dir_off + dir_bytes) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "directory/pidx offset mismatch");
        return -1;
    }

    if (m->pidx_count > UINT64_MAX / GPT2_PENTRY_WIRE_SIZE) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "pidx byte size overflow");
        return -1;
    }
    uint64_t pidx_bytes = m->pidx_count * GPT2_PENTRY_WIRE_SIZE;
    if (pidx_bytes > m->file_size - m->pidx_off) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "pidx extends past EOF");
        return -1;
    }
    uint64_t at = m->pidx_off + pidx_bytes; /* the end of the part before */
    for (unsigned i = 0u, n = 0u; (flags & GPT2_FLAG_SECTIONS) != 0u && i < GPT2_SECTIONS; i++) {
        static const unsigned char UNUSED[24];
        const unsigned char *rec = in + 408u + 24u * i;
        if (i > 0u && memcmp(rec, UNUSED, sizeof UNUSED) == 0)
            continue;
        const uint64_t off = load_le64(rec + 8), size = load_le64(rec + 16);
        const int by_time = memcmp(rec, GPT2_TIME_ORDER, 4u) == 0, seconds = memcmp(rec, GPT2_SECONDS, 4u) == 0;
        int good = n++ == i && (!gpt2_section_known(rec) || (flags & GPT2_FLAG_WM_TIME) != 0u) && off == ((at + 63u) & ~UINT64_C(63)) &&
                   off < m->file_size && size != 0u && size <= m->file_size - off;
        for (unsigned k = 0u; k < 4u; k++)
            good &= rec[k] >= 'A' && rec[k] <= 'Z';
        for (unsigned k = 0u; k < i; k++)
            good &= memcmp(in + 408u + 24u * k, rec, 4u) != 0;
        if (!good) {
            vr_set_err(r, VERIFY_CORRUPT, "header", 0, "section %u: wrong name, place or size, or no times (offset %u)", i, 408u + 24u * i);
            return -1;
        }
        if (by_time) {
            m->order_crc32 = load_le32(rec + 4);
            m->order_off = off;
            m->order_size = size;
        }
        if (seconds) {
            m->seconds_crc32 = load_le32(rec + 4);
            m->seconds_off = off;
            m->seconds_size = size;
        }
        if (memcmp(rec, GPT2_VALUES, 4u) == 0) {
            m->values_crc32 = load_le32(rec + 4);
            m->values_off = off;
            m->values_size = size;
        }
        if (memcmp(rec, GPT2_TRACKS, 4u) == 0) {
            m->tracks_crc32 = load_le32(rec + 4);
            m->tracks_off = off;
            m->tracks_size = size;
        }
        at = off + size;
    }

    if ((flags & GPT2_FLAG_WM_TIME) == 0u) {
        if (m->wm_off != 0u || m->wm_bytes != 0u || m->t_epoch != 0 || m->t_step != 0u || m->wm_crc32 != 0u ||
            m->wm_bits != 0u) {
            vr_set_err(r, VERIFY_CORRUPT, "header", 0, "non-zero WM header fields without WM flag");
            return -1;
        }
        if (at != m->file_size) {
            vr_set_err(r, VERIFY_CORRUPT, "header", 0, "trailing bytes after pidx (end=%" PRIu64 ", size=%" PRIu64 ")",
                       at, m->file_size);
            return -1;
        }
    } else {
        if (m->wm_bits == 0u || m->wm_bits > WM_MAX_BITS || m->t_step == 0u || h->count == 0u ||
            at > UINT64_MAX - 63u) {
            vr_set_err(r, VERIFY_CORRUPT, "header", 0, "invalid WM parameters in header");
            return -1;
        }
        if ((flags & GPT2_FLAG_SECONDS) == 0u ? m->seconds_size != 0u
                                              : m->t_step > WM_SECONDS_MOST_STEP || m->seconds_size != wm_seconds_bytes(h->count, m->t_step)) {
            vr_set_err(r, VERIFY_CORRUPT, "header", 0, "the seconds' flag, the time step and the size of the section SECS don't fit together");
            return -1;
        }
        if (m->tracks_size != 0u && (m->values_size == 0u || (flags & GPT2_FLAG_SECONDS) == 0u)) {
            vr_set_err(r, VERIFY_CORRUPT, "header", 0, "a section TRAK without the points' values or seconds");
            return -1;
        }
        uint64_t want_wm_off = (at + 63u) & ~UINT64_C(63);
        uint64_t want_wm = wm_section_bytes(h->count, m->wm_bits);
        if (want_wm == 0u || m->wm_off != want_wm_off || m->wm_bytes != want_wm || m->wm_off > m->file_size ||
            m->wm_bytes != m->file_size - m->wm_off) {
            vr_set_err(r, VERIFY_CORRUPT, "header", 0, "WM section offset/size mismatch in header");
            return -1;
        }
        if ((flags & GPT2_FLAG_EPOCH_SLOT) != 0u) {
            int64_t slot_ep = 0;
            if (gpt2_slot_epoch(m->grid_anchor, m->t_step, m->slot_index, &slot_ep) != 0 || m->t_epoch < slot_ep ||
                m->t_data_min < m->t_epoch || m->t_data_min > IMPORT_TIME_MAX ||
                ((uint64_t)m->t_data_min - (uint64_t)slot_ep) / m->t_step > 65535u) {
                vr_set_err(r, VERIFY_CORRUPT, "header", 0, "invalid epoch-slot fields in header");
                return -1;
            }
            uint64_t past = (uint64_t)m->t_epoch - (uint64_t)slot_ep;
            if ((past != 0u) != ((flags & GPT2_FLAG_LOCAL_WM_BASE) != 0u) || past % m->t_step != 0u) {
                vr_set_err(r, VERIFY_CORRUPT, "header", 0, "t_epoch disagrees with the epoch slot and the local time base flag");
                return -1;
            }
        }
    }
    return 0;
}

/* ---- Per-Zoom Lockstep Pyramid Entry + Blob Verifier (25 instances = ~150 KiB fixed) ---- */

struct vr_zstate {
    unsigned z;
    uint64_t pyr_thresh;
    uint64_t max_px;
    struct vr_stream pidx_st;
    uint64_t pidx_rem;
    int have_next;
    uint64_t next_tk;
    uint64_t next_off;
    uint64_t next_pts;
    uint32_t next_clen;
    uint32_t next_crc;

    int have_tile;
    uint64_t cur_pref;
    uint64_t cur_cnt;

    int in_pyr;
    struct vr_stream blob_st;
    unsigned char *blob_buf;
    uint64_t exp_tk;
    uint64_t exp_pts;
    uint32_t exp_crc;
    uint32_t next_blob_cell;
};

static int vr_z_load_next_pidx(struct vr_zstate *zs, struct verify_result *r)
{
    if (zs->pidx_rem == 0u) {
        zs->have_next = 0;
        return 0;
    }
    unsigned char rec[GPT2_PENTRY_WIRE_SIZE];
    if (vr_stream_read(&zs->pidx_st, rec, sizeof rec, r, "pyramid_index") != 0)
        return -1;
    zs->pidx_rem--;
    zs->have_next = 1;
    zs->next_tk = load_le64(rec + 0);
    zs->next_off = load_le64(rec + 8);
    zs->next_pts = load_le64(rec + 16);
    zs->next_clen = load_le32(rec + 24);
    zs->next_crc = load_le32(rec + 28);
    return 0;
}

/* The next pixel with points must be the next one in the blob. */
static int vr_z_cell(struct vr_zstate *zs, uint32_t cell, uint64_t cnt, struct verify_result *r)
{
    if (cell > zs->next_blob_cell) {
        uint64_t tok = 0u;
        if (vr_stream_read_leb128(&zs->blob_st, &tok, r, "pyramid_blob", zs->exp_tk) != 0)
            return -1;
        uint64_t want_zrun = (uint64_t)(cell - zs->next_blob_cell);
        if ((tok & 1u) == 0u || (tok >> 1) != want_zrun) {
            vr_set_err(r, VERIFY_CORRUPT, "pyramid_blob", 0,
                       "pyramid blob zero-run mismatch in tile_key=%" PRIu64 " at cell %" PRIu32, zs->exp_tk, cell);
            return -1;
        }
        zs->next_blob_cell = cell;
    }
    uint64_t tok = 0u;
    if (vr_stream_read_leb128(&zs->blob_st, &tok, r, "pyramid_blob", zs->exp_tk) != 0)
        return -1;
    uint64_t bcnt = tok >> 1;
    if ((tok & 1u) != 0u || bcnt != cnt || bcnt == 0u || bcnt > zs->max_px) {
        vr_set_err(r, VERIFY_CORRUPT, "pyramid_blob", 0,
                   "pyramid blob pixel count mismatch in tile_key=%" PRIu64 " cell %" PRIu32 " (blob=%" PRIu64
                   ", superblocks=%" PRIu64 ")",
                   zs->exp_tk, cell, bcnt, cnt);
        return -1;
    }
    zs->next_blob_cell = cell + 1u;
    return 0;
}

static int vr_z_finish_tile(struct vr_zstate *zs, struct verify_result *r)
{
    if (!zs->have_tile)
        return 0;
    if (zs->in_pyr) {
        if (zs->next_blob_cell < GPT2_TILE_PIXELS) {
            uint64_t tok = 0u;
            if (vr_stream_read_leb128(&zs->blob_st, &tok, r, "pyramid_blob", zs->exp_tk) != 0)
                return -1;
            uint64_t want_zrun = (uint64_t)(GPT2_TILE_PIXELS - zs->next_blob_cell);
            if ((tok & 1u) == 0u || (tok >> 1) != want_zrun) {
                vr_set_err(r, VERIFY_CORRUPT, "pyramid_blob", 0,
                           "pyramid blob trailing zero-run mismatch in tile_key=%" PRIu64, zs->exp_tk);
                return -1;
            }
            zs->next_blob_cell = GPT2_TILE_PIXELS;
        }
        if (vr_stream_remaining(&zs->blob_st) != 0u) {
            vr_set_err(r, VERIFY_CORRUPT, "pyramid_blob", 0,
                       "pyramid blob trailing bytes in tile_key=%" PRIu64, zs->exp_tk);
            return -1;
        }
        if (zs->blob_st.crc != zs->exp_crc) {
            vr_set_err(r, VERIFY_CORRUPT, "pyramid_blob", 0,
                       "pyramid blob CRC-32 mismatch in tile_key=%" PRIu64 " (stored=0x%08" PRIx32
                       ", actual=0x%08" PRIx32 ")",
                       zs->exp_tk, zs->exp_crc, zs->blob_st.crc);
            return -1;
        }
        if (zs->cur_cnt != zs->exp_pts || zs->cur_cnt < zs->pyr_thresh) {
            vr_set_err(r, VERIFY_CORRUPT, "pyramid_index", 0,
                       "pyramid tile_points mismatch in tile_key=%" PRIu64 " (pidx=%" PRIu64 ", actual=%" PRIu64 ")",
                       zs->exp_tk, zs->exp_pts, zs->cur_cnt);
            return -1;
        }
        zs->in_pyr = 0;
        if (vr_z_load_next_pidx(zs, r) != 0)
            return -1;
    } else if (zs->cur_cnt >= zs->pyr_thresh) {
        uint64_t tk = ((uint64_t)zs->z << 48) | zs->cur_pref;
        vr_set_err(r, VERIFY_CORRUPT, "pyramid_index", 0,
                   "missing dense pyramid tile_key=%" PRIu64 " (points=%" PRIu64 " >= thresh=%" PRIu64 ")", tk,
                   zs->cur_cnt, zs->pyr_thresh);
        return -1;
    }
    zs->have_tile = 0;
    zs->cur_cnt = 0u;
    return 0;
}

/* All points of one pixel. */
static int vr_z_pixel(struct vr_zstate *zs, const struct vr_src *src, uint64_t code, uint64_t points,
                      struct verify_result *r)
{
    uint64_t pref = zs->z == 0u ? 0u : (code >> (64u - 2u * zs->z));
    if (!zs->have_tile || pref != zs->cur_pref) {
        if (zs->have_tile && vr_z_finish_tile(zs, r) != 0)
            return -1;
        uint64_t tk = ((uint64_t)zs->z << 48) | pref;
        if (zs->have_next && zs->next_tk < tk) {
            vr_set_err(r, VERIFY_CORRUPT, "pyramid_index", 0,
                       "spurious pyramid index entry tile_key=%" PRIu64 " has no matching points", zs->next_tk);
            return -1;
        }
        zs->have_tile = 1;
        zs->cur_pref = pref;
        zs->cur_cnt = 0u;
        if (zs->have_next && zs->next_tk == tk) {
            zs->in_pyr = 1;
            zs->exp_tk = zs->next_tk;
            zs->exp_pts = zs->next_pts;
            zs->exp_crc = zs->next_crc;
            zs->next_blob_cell = 0u;
            vr_stream_init(&zs->blob_st, src, zs->next_off, zs->next_off + (uint64_t)zs->next_clen, zs->blob_buf,
                           VR_Z_BLOB_BYTES, 1);
        } else {
            zs->in_pyr = 0;
        }
    }
    zs->cur_cnt += points;
    return zs->in_pyr ? vr_z_cell(zs, (uint32_t)((code >> (48u - 2u * zs->z)) & 0xFFFFu), points, r) : 0;
}

/* ---- Streaming Wavelet Matrix Verification (O(1) RAM + inline extrema proof) ---- */

static uint64_t vr_wm_line_rank_prefix(const uint64_t w[7], unsigned off)
{
    unsigned wi = off >> 6;
    unsigned bi = off & 63u;
    uint64_t r1 = 0u;
    for (unsigned k = 0u; k < wi; k++)
        r1 += (uint64_t)wm_popcount64(w[k]);
    if (bi > 0u)
        r1 += (uint64_t)wm_popcount64(w[wi] & ((UINT64_C(1) << bi) - 1u));
    return r1;
}

/* Between two parts of the file, each of which begins at a multiple of 64, lie zeros. */
static int vr_padding(const struct vr_src *src, uint64_t from, uint64_t to, struct verify_result *r)
{
    unsigned char pbuf[64] = {0};
    if (to != from && vr_read_exact(src, pbuf, (size_t)(to - from), from, r, "padding") != 0)
        return -1;
    for (size_t i = 0u; i < sizeof pbuf; i++) {
        if (pbuf[i] != 0u) {
            vr_set_err(r, VERIFY_CORRUPT, "padding", 0, "non-zero alignment pad byte at offset %" PRIu64, from + (uint64_t)i);
            return -1;
        }
    }
    return 0;
}

/* The same before each section of the header's list and before the time index. Returns the first section that this program doesn't
 * know, or NULL. */
static const unsigned char *vr_gaps(const struct vr_src *src, const unsigned char in[GPT2_HEADER_SIZE], const struct vr_v2_meta *m,
                                    struct verify_result *r)
{
    const unsigned char *unknown = NULL;
    uint64_t at = m->pidx_off + m->pidx_count * GPT2_PENTRY_WIRE_SIZE;
    for (const unsigned char *rec = in + 408u; (m->flags & GPT2_FLAG_SECTIONS) != 0u && rec < in + 504u && rec[0] != 0u; rec += 24u) {
        const uint64_t off = load_le64(rec + 8);
        if (vr_padding(src, at, off, r) != 0)
            return NULL;
        at = off + load_le64(rec + 16);
        if (unknown == NULL && !gpt2_section_known(rec))
            unknown = rec;
    }
    return m->wm_off != 0u && vr_padding(src, at, m->wm_off, r) != 0 ? NULL : unknown;
}

/* Chunk `number` of a section whose CRC-32 is that of the list of its chunks' CRC-32s: `all` is the list's so far. Returns 1 if `stored` is the
 * right one for these bytes in this place. */
static int vr_chunk(uint32_t *all, uint32_t section, uint64_t number, const unsigned char *p, size_t size, uint32_t stored)
{
    const uint32_t payload = vr_crc32(0u, p, size);
    const unsigned char one[4] = {(unsigned char)payload, (unsigned char)(payload >> 8), (unsigned char)(payload >> 16), (unsigned char)(payload >> 24)};
    *all = vr_crc32(*all, one, sizeof one);
    return wm_seconds_crc(payload, section, number) == stored;
}

/* The last word about a file that is right, except that it has a section that can't be checked. */
static enum verify_status vr_except(const unsigned char *unknown, struct verify_result *r)
{
    if (r->status == VERIFY_OK && unknown != NULL)
        vr_set_err(r, VERIFY_UNKNOWN, "header", 0, "it has a section %.4s, which this program doesn't know. The rest is right", (const char *)unknown);
    return r->status;
}

/* The points' seconds within their time steps: every chunk, no second as large as a step, zeros after the last one, and that the first and
 * the last time of the file are really there. They lie bucket by bucket in the order of the time index's lowest level: the first bucket's
 * points at ends[0]..ends[1] - 1, the last one's at ends[2]..ends[3] - 1. */
static int vr_verify_seconds(const struct vr_src *src, uint64_t n, const struct vr_v2_meta *m, const uint64_t ends[4], int64_t t_max,
                             struct verify_result *r)
{
    enum { CHUNK = WM_CHUNK_LINES * WM_LINE_BYTES, FULL = (CHUNK - 4) * 8 };
    const char *const what = "seconds";
    const uint32_t step = m->t_step, bits = vr_bit_width_u32(step - 1u), each = FULL / bits;
    const uint64_t first = (m->flags & GPT2_FLAG_EPOCH_SLOT) != 0u ? (uint64_t)m->t_data_min - (uint64_t)m->t_epoch : 0u;
    uint32_t low = step, high = 0u, all = 0u;
    unsigned char *buf = sys_malloc(VR_STAGE_BYTES), raw[CHUNK];
    if (buf == NULL) {
        vr_set_err(r, VERIFY_NO_MEMORY, what, ENOMEM, "out of memory");
        return -1;
    }
    struct vr_stream st;
    vr_stream_init(&st, src, m->seconds_off, m->seconds_off + m->seconds_size, buf, VR_STAGE_BYTES, 0);
    int rc = 0;
    for (uint64_t chunk = 0u; rc == 0 && chunk < m->seconds_size / CHUNK; chunk++) {
        if (vr_stream_read(&st, raw, CHUNK, r, what) != 0) {
            rc = -1;
            break;
        }
        int good = vr_chunk(&all, m->seconds_crc32, chunk, raw, CHUNK - 4u, load_le32(raw + CHUNK - 4));
        if (!good)
            vr_set_err(r, VERIFY_CORRUPT, what, 0, "chunk %" PRIu64 ": CRC-32 mismatch", chunk);
        uint64_t held = 0u; /* bits read, but not looked at yet: so many */
        uint32_t have = 0u, byte = 0u;
        for (uint32_t i = 0u; good && i < each; i++) {
            for (; have < bits; have += 8u)
                held |= (uint64_t)raw[byte++] << have;
            const uint32_t v = (uint32_t)held & ((UINT32_C(1) << bits) - 1u);
            const uint64_t at = chunk * each + i;
            held >>= bits;
            have -= bits;
            good = v < (at < n ? step : 1u);
            if (at >= ends[0] && at < ends[1] && v < low)
                low = v;
            if (at >= ends[2] && at < ends[3] && v > high)
                high = v;
        }
        for (; good && byte < CHUNK - 4u; byte++)
            held |= raw[byte];
        if (r->status == VERIFY_OK && (!good || held != 0u))
            vr_set_err(r, VERIFY_CORRUPT, what, 0, "chunk %" PRIu64 ": a second as large as the time step, or bits that aren't used and not zero", chunk);
        rc = r->status == VERIFY_OK ? 0 : -1;
    }
    free(buf);
    if (rc == 0 && (all != m->seconds_crc32 || low != first % step || high != ((uint64_t)t_max - (uint64_t)m->t_epoch) % step)) {
        vr_set_err(r, VERIFY_CORRUPT, what, 0, "the CRC-32 of all chunks, or the first or last second, isn't the header's");
        rc = -1;
    }
    return rc;
}

static int vr_verify_wm(const struct vr_src *src, const struct build_header *hdr, const struct vr_v2_meta *m,
                        uint64_t *wm_fp1_out, uint64_t *wm_fp2_out, uint64_t *wm_chunks_out, struct verify_result *r)
{
    unsigned char whdr[WM_HEADER_SIZE];
    if (vr_read_exact(src, whdr, sizeof whdr, m->wm_off, r, "wm_header") != 0)
        return -1;

    uint64_t n = hdr->count;
    uint64_t lpl = n / WM_LINE_BITS + 1u;
    uint64_t cpl = (lpl + WM_CHUNK_LINES - 1u) / WM_CHUNK_LINES;
    uint64_t total_chunks = (uint64_t)m->wm_bits * cpl;

    if (memcmp(whdr, WM_MAGIC, 8) != 0 || load_le32(whdr + 8) != WM_LINE_BITS ||
        load_le32(whdr + 12) != WM_CHUNK_LINES || load_le64(whdr + 16) != n || load_le64(whdr + 24) != lpl) {
        vr_set_err(r, VERIFY_CORRUPT, "wm_header", 0, "invalid WM header magic or geometry at offset %" PRIu64,
                   m->wm_off);
        return -1;
    }
    for (size_t i = 52u; i < 64u; i++) {
        if (whdr[i] != 0u) {
            vr_set_err(r, VERIFY_CORRUPT, "wm_header", 0, "non-zero reserved byte in WM header at offset %" PRIu64,
                       m->wm_off + (uint64_t)i);
            return -1;
        }
    }

    int64_t t_min = (int64_t)load_le64(whdr + 32);
    int64_t t_max = (int64_t)load_le64(whdr + 40);
    uint32_t max_bucket = load_le32(whdr + 48);
    if (t_min < IMPORT_TIME_MIN || t_max > IMPORT_TIME_MAX || t_min > t_max || m->t_epoch != t_min) {
        vr_set_err(r, VERIFY_CORRUPT, "wm_header", 0, "invalid WM time domain [t_min, t_max] vs header t_epoch");
        return -1;
    }
    uint64_t max_b64 = ((uint64_t)t_max - (uint64_t)m->t_epoch) / m->t_step;
    if (max_b64 > 65535u || (uint32_t)max_b64 != max_bucket || max_bucket >= (UINT32_C(1) << m->wm_bits) ||
        vr_bit_width_u32(max_bucket) != m->wm_bits) {
        vr_set_err(r, VERIFY_CORRUPT, "wm_header", 0, "WM max_bucket/wm_bits/t_step inconsistent");
        return -1;
    }
    uint32_t min_bucket = 0u;
    if ((m->flags & GPT2_FLAG_EPOCH_SLOT) != 0u) {
        int64_t slot_ep = 0;
        if (gpt2_slot_epoch(m->grid_anchor, m->t_step, m->slot_index, &slot_ep) != 0 || m->t_epoch < slot_ep ||
            m->t_data_min < m->t_epoch || m->t_data_min > t_max) {
            vr_set_err(r, VERIFY_CORRUPT, "header", 0, "invalid epoch-slot metadata vs WM time domain");
            return -1;
        }
        min_bucket = (uint32_t)(((uint64_t)m->t_data_min - (uint64_t)m->t_epoch) / m->t_step);
        if (min_bucket > max_bucket) {
            vr_set_err(r, VERIFY_CORRUPT, "header", 0, "epoch-slot min_bucket exceeds max_bucket");
            return -1;
        }
        struct wm_params want;
        if (m->t_epoch != slot_ep &&
            (gpt2_slot_wm_params(m->grid_anchor, m->t_step, m->slot_index, m->t_data_min, t_max, &want) != 0 ||
             want.t_epoch != m->t_epoch || want.wm_bits != m->wm_bits)) {
            vr_set_err(r, VERIFY_CORRUPT, "header", 0, "local time base isn't the one for the slot's first and last bucket");
            return -1;
        }
    }

    uint64_t zeros[WM_MAX_BITS];
    for (unsigned d = 0u; d < WM_MAX_BITS; d++) {
        zeros[d] = load_le64(whdr + 64u + 8u * d);
        if (d < m->wm_bits) {
            if (zeros[d] > n) {
                vr_set_err(r, VERIFY_CORRUPT, "wm_header", 0, "WM zeros[%u]=%" PRIu64 " exceeds count=%" PRIu64, d,
                           zeros[d], n);
                return -1;
            }
        } else if (zeros[d] != 0u) {
            vr_set_err(r, VERIFY_CORRUPT, "wm_header", 0, "non-zero unused WM zeros[%u]", d);
            return -1;
        }
    }

    uint64_t lvl_bytes = lpl * WM_LINE_BYTES;
    uint64_t crc_off = m->wm_off + WM_HEADER_SIZE + (uint64_t)m->wm_bits * lvl_bytes;
    uint64_t ones_off = crc_off + total_chunks * 4u;
    uint64_t wm_end = m->wm_off + m->wm_bytes;
    if (ones_off + total_chunks * 2u != wm_end) {
        vr_set_err(r, VERIFY_CORRUPT, "wm_header", 0, "WM section size layout mismatch");
        return -1;
    }

    uint32_t hdr_crc = vr_crc32(0u, whdr, WM_HEADER_SIZE);
    /* Pre-verify wm_crc32 over hdr192 || chunk_crcs || chunk_ones so corrupt table entries report wm_table. */
    {
        unsigned char *tbuf = sys_malloc(VR_STAGE_BYTES);
        if (tbuf == NULL) {
            vr_set_err(r, VERIFY_NO_MEMORY, "wm_table", ENOMEM, "out of memory");
            return -1;
        }
        uint32_t tbl_crc = hdr_crc;
        uint64_t pos = crc_off;
        uint64_t rem = wm_end - crc_off;
        while (rem > 0u) {
            size_t take = rem > VR_STAGE_BYTES ? VR_STAGE_BYTES : (size_t)rem;
            if (vr_read_exact(src, tbuf, take, pos, r, "wm_table") != 0) {
                free(tbuf);
                return -1;
            }
            tbl_crc = vr_crc32(tbl_crc, tbuf, take);
            pos += (uint64_t)take;
            rem -= (uint64_t)take;
        }
        free(tbuf);
        if (tbl_crc != m->wm_crc32) {
            vr_set_err(r, VERIFY_CORRUPT, "wm_table", 0,
                       "WM metadata CRC-32 mismatch (stored=0x%08" PRIx32 ", actual=0x%08" PRIx32 ")", m->wm_crc32,
                       tbl_crc);
            return -1;
        }
    }

    unsigned char *bufs = sys_malloc(VR_DIR_BUF_BYTES * 2u + VR_STAGE_BYTES);
    if (bufs == NULL) {
        vr_set_err(r, VERIFY_NO_MEMORY, "wm_chunk", ENOMEM, "out of memory");
        return -1;
    }
    struct vr_stream wcrc_st, wones_st;
    vr_stream_init(&wcrc_st, src, crc_off, ones_off, bufs, VR_DIR_BUF_BYTES, 0);
    vr_stream_init(&wones_st, src, ones_off, wm_end, bufs + VR_DIR_BUF_BYTES, VR_DIR_BUF_BYTES, 0);
    unsigned char *lvl_buf = bufs + VR_DIR_BUF_BYTES * 2u;

    /* Streaming wm_meta_fingerprint() identical to src/wm.c:1603-1630. */
    uint64_t wfa = UINT64_C(0x517cc1b727220a95);
    uint64_t wfb = UINT64_C(0x9e3779b97f4a7c15);
    vr_fp_u64(&wfa, &wfb, n);
    vr_fp_u64(&wfa, &wfb, (uint64_t)m->t_epoch);
    vr_fp_u64(&wfa, &wfb, m->t_step);
    vr_fp_u64(&wfa, &wfb, m->wm_bits);
    vr_fp_u64(&wfa, &wfb, max_bucket);
    for (unsigned d = 0u; d < m->wm_bits; d++)
        vr_fp_u64(&wfa, &wfb, zeros[d]);

    /* Inline rank endpoints proving count(0) >= 1, count(max_bucket) >= 1, count(> max_bucket) == 0. */
    uint64_t a0 = 0u, b0 = n;
    uint64_t am = 0u, bm = n;

    int rc = 0;
    for (unsigned d = 0u; d < m->wm_bits; d++) {
        uint64_t ones_total = n - zeros[d];
        uint64_t running = 0u;
        uint64_t r1_a0 = a0 == n ? ones_total : 0u;
        uint64_t r1_b0 = b0 == n ? ones_total : 0u;
        uint64_t r1_am = am == n ? ones_total : 0u;
        uint64_t r1_bm = bm == n ? ones_total : 0u;

        uint64_t lvl_off = m->wm_off + WM_HEADER_SIZE + (uint64_t)d * lvl_bytes;
        struct vr_stream lvl_st;
        vr_stream_init(&lvl_st, src, lvl_off, lvl_off + lvl_bytes, lvl_buf, VR_STAGE_BYTES, 0);

        for (uint64_t chk = 0u; chk < cpl; chk++) {
            unsigned char b4[4], b2[2];
            if (vr_stream_read(&wcrc_st, b4, 4u, r, "wm_table") != 0 ||
                vr_stream_read(&wones_st, b2, 2u, r, "wm_table") != 0) {
                rc = -1;
                goto done;
            }
            uint32_t want_ccrc = load_le32(b4);
            uint16_t want_cones = load_le16(b2);
            vr_fp_u64(&wfa, &wfb, ((uint64_t)want_ccrc << 32) | (uint64_t)want_cones);

            uint64_t first_line = chk * WM_CHUNK_LINES;
            uint64_t n_lines = lpl - first_line < WM_CHUNK_LINES ? lpl - first_line : WM_CHUNK_LINES;
            uint64_t bit_lo = first_line * WM_LINE_BITS;
            uint64_t cbits = bit_lo < n ? (n - bit_lo < (uint64_t)WM_CHUNK_LINES * WM_LINE_BITS
                                               ? n - bit_lo
                                               : (uint64_t)WM_CHUNK_LINES * WM_LINE_BITS)
                                        : 0u;
            if ((uint64_t)want_cones > cbits) {
                vr_set_err(r, VERIFY_CORRUPT, "wm_table", 0,
                           "WM chunk_ones %" PRIu16 " exceeds valid bits %" PRIu64 " at level %u chunk %" PRIu64,
                           want_cones, cbits, d, chk);
                rc = -1;
                goto done;
            }

            unsigned char raw_chk[WM_CHUNK_LINES * WM_LINE_BYTES];
            size_t cbytes = (size_t)n_lines * WM_LINE_BYTES;
            if (vr_stream_read(&lvl_st, raw_chk, cbytes, r, "wm_chunk") != 0) {
                rc = -1;
                goto done;
            }
            uint32_t got_ccrc = vr_crc32(0u, raw_chk, cbytes);
            if (got_ccrc != want_ccrc) {
                vr_set_err(r, VERIFY_CORRUPT, "wm_chunk", 0,
                           "WM chunk CRC-32 mismatch at level %u chunk %" PRIu64 " (stored=0x%08" PRIx32
                           ", actual=0x%08" PRIx32 ")",
                           d, chk, want_ccrc, got_ccrc);
                rc = -1;
                goto done;
            }

            uint64_t chk_pc = 0u;
            for (uint64_t li = 0u; li < n_lines; li++) {
                uint64_t abs_line = first_line + li;
                const unsigned char *lp = raw_chk + (size_t)li * WM_LINE_BYTES;
                uint64_t pfx = load_le64(lp);
                if (pfx != running) {
                    vr_set_err(r, VERIFY_CORRUPT, "wm_chunk", 0,
                               "WM prefix1 mismatch at level %u line %" PRIu64 " (stored=%" PRIu64 ", actual=%" PRIu64
                               ")",
                               d, abs_line, pfx, running);
                    rc = -1;
                    goto done;
                }
                uint64_t w[7];
                for (unsigned k = 0u; k < 7u; k++)
                    w[k] = load_le64(lp + 8u + 8u * k);

                uint64_t base = abs_line * WM_LINE_BITS;
                uint64_t nb = base < n ? (n - base < WM_LINE_BITS ? n - base : WM_LINE_BITS) : 0u;
                for (unsigned k = 0u; k < 7u; k++) {
                    uint64_t wstart = (uint64_t)k * 64u;
                    if (wstart >= nb) {
                        if (w[k] != 0u) {
                            vr_set_err(r, VERIFY_CORRUPT, "wm_chunk", 0,
                                       "non-zero unused WM tail word at level %u line %" PRIu64, d, abs_line);
                            rc = -1;
                            goto done;
                        }
                    } else if (nb - wstart < 64u) {
                        unsigned valid = (unsigned)(nb - wstart);
                        uint64_t mask = (UINT64_C(1) << valid) - 1u;
                        if ((w[k] & ~mask) != 0u) {
                            vr_set_err(r, VERIFY_CORRUPT, "wm_chunk", 0,
                                       "non-zero unused WM tail bits at level %u line %" PRIu64, d, abs_line);
                            rc = -1;
                            goto done;
                        }
                    }
                }

                uint64_t pc = 0u;
                for (unsigned k = 0u; k < 7u; k++)
                    pc += (uint64_t)wm_popcount64(w[k]);
                if (pc > ones_total || running > ones_total - pc) {
                    vr_set_err(r, VERIFY_CORRUPT, "wm_chunk", 0,
                               "WM 1-bit count exceeds level total at level %u line %" PRIu64, d, abs_line);
                    rc = -1;
                    goto done;
                }

                if (a0 > 0u && a0 < n && a0 / WM_LINE_BITS == abs_line)
                    r1_a0 = pfx + vr_wm_line_rank_prefix(w, (unsigned)(a0 % WM_LINE_BITS));
                if (b0 > 0u && b0 < n && b0 / WM_LINE_BITS == abs_line)
                    r1_b0 = pfx + vr_wm_line_rank_prefix(w, (unsigned)(b0 % WM_LINE_BITS));
                if (am > 0u && am < n && am / WM_LINE_BITS == abs_line)
                    r1_am = pfx + vr_wm_line_rank_prefix(w, (unsigned)(am % WM_LINE_BITS));
                if (bm > 0u && bm < n && bm / WM_LINE_BITS == abs_line)
                    r1_bm = pfx + vr_wm_line_rank_prefix(w, (unsigned)(bm % WM_LINE_BITS));

                running += pc;
                chk_pc += pc;
            }

            if (chk_pc != (uint64_t)want_cones) {
                vr_set_err(r, VERIFY_CORRUPT, "wm_table", 0,
                           "WM chunk_ones mismatch at level %u chunk %" PRIu64 " (table=%" PRIu16 ", actual=%" PRIu64
                           ")",
                           d, chk, want_cones, chk_pc);
                rc = -1;
                goto done;
            }
        }

        if (running != ones_total) {
            vr_set_err(r, VERIFY_CORRUPT, "wm_header", 0,
                       "WM level %u popcount mismatch (zeros says %" PRIu64 " ones, actual=%" PRIu64 ")", d,
                       ones_total, running);
            rc = -1;
            goto done;
        }

        unsigned bit_0 = (min_bucket >> (m->wm_bits - 1u - d)) & 1u;
        if (bit_0 == 1u) {
            if ((b0 - r1_b0) != (a0 - r1_a0)) {
                vr_set_err(r, VERIFY_CORRUPT, "wm_chunk", 0,
                           "WM contains bucket strictly below min_bucket=%" PRIu32 " (diverged at level %u)",
                           min_bucket, d);
                rc = -1;
                goto done;
            }
            a0 = zeros[d] + r1_a0;
            b0 = zeros[d] + r1_b0;
        } else {
            a0 = a0 - r1_a0;
            b0 = b0 - r1_b0;
        }
        unsigned bit_m = (max_bucket >> (m->wm_bits - 1u - d)) & 1u;
        if (bit_m == 0u) {
            if (r1_bm != r1_am) {
                vr_set_err(r, VERIFY_CORRUPT, "wm_chunk", 0,
                           "WM contains bucket strictly above max_bucket=%" PRIu32 " (diverged at level %u)",
                           max_bucket, d);
                rc = -1;
                goto done;
            }
            am = am - r1_am;
            bm = bm - r1_bm;
        } else {
            am = zeros[d] + r1_am;
            bm = zeros[d] + r1_bm;
        }
    }

    if (b0 <= a0) {
        vr_set_err(r, VERIFY_CORRUPT, "wm_header", 0,
                   "WM has 0 points in min_bucket=%" PRIu32 " (contradicts t_min/t_data_min)", min_bucket);
        rc = -1;
        goto done;
    }
    if (bm <= am) {
        vr_set_err(r, VERIFY_CORRUPT, "wm_header", 0,
                   "WM has 0 points in max_bucket=%" PRIu32 " (contradicts t_max)", max_bucket);
        rc = -1;
        goto done;
    }

    if (m->seconds_size != 0u && vr_verify_seconds(src, n, m, (const uint64_t[4]){a0, b0, am, bm}, t_max, r) != 0) {
        rc = -1;
        goto done;
    }

    *wm_fp1_out = wfa;
    *wm_fp2_out = wfb;
    *wm_chunks_out = total_chunks;

done:
    free(bufs);
    return rc;
}

/* ---- The points' values: read once from the first block by place to the last one by time. And the tracks, which are written in the same way */

struct vr_values {
    const struct vr_src *src;
    const char *what; /* "values" or "tracks" */
    struct columns columns;
    uint32_t words;           /* of a point: 1, or for tracks TRACK_WORDS */
    uint64_t page;            /* the next page, */
    uint64_t data, end, stop; /* where the first block begins, where the next page's first one must, and the end of the section */
    uint64_t chunks;          /* so far: the list of columns, and pages */
    uint32_t crc32, all;      /* the section's, and that of the chunks' so far */
    uint32_t held;            /* so many blocks of the pages in memory were read */
    uint64_t at[COLUMNS_ROOM]; /* the next one of each column */
    uint32_t *v;              /* one allocation: a block's numbers, */
    unsigned char *pages, *bytes, *again; /* a page for each column, a block as it is, and as it must be */
};

static const char VALUES[] = "values";

static int vr_values_wrong(const struct vr_values *v, struct verify_result *r, const char *why)
{
    vr_set_err(r, VERIFY_CORRUPT, v->what, 0, "%s", why);
    return -1;
}

static int vr_values_memory(struct vr_values *v, struct verify_result *r)
{
    v->v = sys_malloc(VALUES_BLOCK * sizeof *v->v + COLUMNS_ROOM * VALUES_PAGE + 2u * (VALUES_BLOCK_BYTES + 8u));
    if (v->v == NULL) {
        vr_set_err(r, VERIFY_NO_MEMORY, v->what, ENOMEM, "out of memory");
        return -1;
    }
    v->pages = (unsigned char *)(v->v + VALUES_BLOCK);
    v->bytes = v->pages + COLUMNS_ROOM * VALUES_PAGE;
    v->again = v->bytes + VALUES_BLOCK_BYTES + 8u;
    return 0;
}

/* v->page is the first page, and it says where the first block begins: at the end there must have been just as many pages. */
static int vr_values_begin(struct vr_values *v, struct verify_result *r)
{
    unsigned char first[8];
    if (vr_read_exact(v->src, first, sizeof first, v->page, r, v->what) != 0)
        return -1;
    v->data = v->end = load_le64(first);
    return v->data > v->page && v->data <= v->stop && (v->data - v->page) % VALUES_PAGE == 0u ? 0 : vr_values_wrong(v, r, "the first block has a wrong place");
}

static int vr_values_open(struct vr_values *v, const struct vr_src *src, const struct vr_v2_meta *m, uint64_t n, struct verify_result *r)
{
    unsigned char head[COLUMNS_HEAD] = {0};
    v->src = src;
    v->what = VALUES;
    v->words = 1u;
    v->crc32 = m->values_crc32;
    v->stop = m->values_off + m->values_size;
    if (m->values_size > sizeof head && vr_read_exact(src, head, sizeof head, m->values_off, r, VALUES) != 0)
        return -1;
    const size_t size = columns_size(head);
    if (size == 0u || size >= m->values_size)
        return vr_values_wrong(v, r, "that can't be a list of columns");
    if (vr_values_memory(v, r) != 0)
        return -1;
    v->columns.bytes = sys_malloc(size);
    if (v->columns.bytes == NULL)
        goto no_memory;
    unsigned char *const list = v->columns.bytes;
    if (vr_read_exact(src, list, size, m->values_off, r, VALUES) != 0)
        return -1;
    if (!vr_chunk(&v->all, v->crc32, v->chunks++, list + 4, size - 4u, load_le32(list)))
        return vr_values_wrong(v, r, "the list of columns: CRC-32 mismatch");
    const int rc = columns_decode(list, size, 1, &v->columns);
    v->columns.bytes = list;
    if (rc == -2)
        goto no_memory;
    if (rc != 0 || v->columns.n == 0u)
        return vr_values_wrong(v, r, "that isn't a list of columns");
    if (!columns_sums_fit(&v->columns, n))
        return vr_values_wrong(v, r, "a column's values could add up to more than 64 bits hold");
    v->page = m->values_off + size;
    return vr_values_begin(v, r);
no_memory:
    vr_set_err(r, VERIFY_NO_MEMORY, VALUES, ENOMEM, "out of memory");
    return -1;
}

static void vr_values_close(struct vr_values *v)
{
    columns_free(&v->columns);
    free(v->v);
}

/* The next page of each column. left: blocks that this order still has. */
static int vr_values_pages(struct vr_values *v, uint64_t left, struct verify_result *r)
{
    const size_t size = v->columns.n * (size_t)VALUES_PAGE, used = left < VALUES_PAGE_BLOCKS ? (size_t)left : VALUES_PAGE_BLOCKS;
    if (size > v->data - v->page)
        return vr_values_wrong(v, r, "there are fewer pages than the blocks need");
    if (vr_read_exact(v->src, v->pages, size, v->page, r, v->what) != 0)
        return -1;
    v->page += size;
    for (const unsigned char *p = v->pages; p < v->pages + size; p += VALUES_PAGE) {
        unsigned char rest = 0u;
        for (size_t i = 8u + used * VALUES_ENTRY; i < VALUES_PAGE - 4u; i++)
            rest |= p[i];
        if (!vr_chunk(&v->all, v->crc32, v->chunks, p, VALUES_PAGE - 4u, load_le32(p + VALUES_PAGE - 4)) || load_le64(p) != v->end || rest != 0u) {
            vr_set_err(r, VERIFY_CORRUPT, v->what, 0, "page %" PRIu64 ": wrong CRC-32, wrong place of its first block, or more blocks than there are", v->chunks);
            return -1;
        }
        v->chunks++;
        v->at[(p - v->pages) / (ptrdiff_t)VALUES_PAGE] = v->end;
        for (size_t i = 0u; i < used; i++)
            v->end += load_le32(p + 8u + i * VALUES_ENTRY) & 0xFFFFu;
    }
    return 0;
}

/* The next block, of n points: every byte must be as values_pack() makes it. out: each point's values in v->words numbers. */
static int vr_values_block(struct vr_values *v, uint64_t left, size_t n, uint64_t *out, struct verify_result *r)
{
    if (v->held == 0u && vr_values_pages(v, left, r) != 0)
        return -1;
    memset(out, 0, n * v->words * sizeof *out);
    for (uint32_t c = 0u; c < v->columns.n; c++) {
        const struct column *const column = &v->columns.c[c];
        const unsigned char *const rec = v->pages + c * VALUES_PAGE + 8u + v->held * VALUES_ENTRY;
        const uint32_t head = load_le32(rec), most = column_most(column);
        const struct values_entry e = {head & 0xFFFFu, head >> 16, load_le32(rec + 4), load_le32(rec + 8), load_le32(rec + 12), load_le64(rec + 16)};
        struct values_entry want = {0};
        int good = e.size <= VALUES_BLOCK_BYTES && e.least <= e.most;
        if (good && e.size != 0u) {
            if (vr_read_exact(v->src, v->bytes, e.size, v->at[c], r, v->what) != 0)
                return -1;
            memset(v->bytes + e.size, 0, 8u);
            good = vr_crc32(0u, v->bytes, e.size) == e.crc && values_block_ok(v->bytes, &e, n);
        }
        if (good) {
            values_unpack(v->bytes, &e, n, v->v);
            for (size_t i = 0u; i < n; i++) {
                good &= v->v[i] <= most;
                out[i * v->words + column->word] |= (uint64_t)v->v[i] << column->shift;
            }
            values_pack(v->v, n, column->category, v->again, &want);
            good = good && want.size == e.size && want.none == e.none && want.crc == e.crc && want.least == e.least && want.most == e.most &&
                   want.sum == e.sum && memcmp(v->bytes, v->again, e.size) == 0;
        }
        if (!good) {
            vr_set_err(r, VERIFY_CORRUPT, v->what, 0, "column %s, block at offset %" PRIu64 ": wrong CRC-32, encoding, number, or summary", column->name, v->at[c]);
            return -1;
        }
        v->at[c] += e.size;
    }
    v->held = v->held + 1u == VALUES_PAGE_BLOCKS || left == 1u ? 0u : v->held + 1u;
    return 0;
}

static int vr_values_end(const struct vr_values *v, struct verify_result *r)
{
    return v->page == v->data && v->end == v->stop && v->all == v->crc32
               ? 0
               : vr_values_wrong(v, r, "the section has more pages or bytes than its blocks need, or its CRC-32 isn't that of its pages");
}

static int vr_wm_buckets(struct wm_cursor *wc, uint64_t a, uint64_t b, uint16_t *out, uint16_t *seconds, struct verify_result *r)
{
    const struct wm_interval iv = {a, b};
    const struct wm_time_filter every = {.hi = UINT32_MAX};
    if (wm_extract_times(wc, &iv, 1u, &every, 1, out, seconds) == 0)
        return 0;
    enum wm_err we = wm_cursor_error(wc);
    enum verify_status vs = we == WM_E_NOMEM ? VERIFY_NO_MEMORY
                            : we == WM_E_IO  ? VERIFY_IO_ERROR
                                             : VERIFY_CORRUPT;
    vr_set_err(r, vs, "wm_chunk", we == WM_E_IO ? wm_cursor_errno(wc) : 0, "WM read failed checking equal-code order");
    return -1;
}

/* The points in the order of their times: every block, the directory, and that each bucket has the same points (with the same values, if v isn't NULL) as by
 * place, in the same order. For that `seen` has a number per bucket that was made from the bucket's keys by place, one after the other
 * (vr_chain); two different lists of keys give the same number by accident once in 2^64 times. So this also finds a point too few
 * and blocks out of order. */
static uint64_t vr_chain(uint64_t so_far, uint64_t key)
{
    return vr_mix64(so_far + key) + UINT64_C(0x9e3779b97f4a7c15);
}

static int vr_verify_time_order(const struct vr_src *src, const struct build_header *hdr, const struct vr_v2_meta *m, uint32_t buckets,
                                const uint64_t *seen, struct vr_values *values, struct verify_result *r)
{
    const char *const what = "time_order";
    const uint64_t end = m->order_off + m->order_size, ends_bytes = buckets * UINT64_C(8), ends_off = end - ends_bytes;
    uint64_t *keys = sys_malloc(2u * FOR64_SUPER * sizeof *keys), *const its = keys != NULL ? keys + FOR64_SUPER : NULL;
    unsigned char *raw = sys_malloc(FOR64_MAX_SUPER_BYTES), *bufs = sys_malloc(4u * VR_DIR_BUF_BYTES), v[8];
    int rc = -1;
    if (keys == NULL || raw == NULL || bufs == NULL) {
        vr_set_err(r, VERIFY_NO_MEMORY, what, ENOMEM, "out of memory");
        goto done;
    }
    struct vr_stream ends, first, offs, crcs;
    uint64_t blocks = 0u, sum = 0u;
    if (m->order_size < ends_bytes) {
        vr_set_err(r, VERIFY_CORRUPT, what, 0, "the section is smaller than its lists");
        goto done;
    }
    vr_stream_init(&ends, src, ends_off, end, bufs, VR_DIR_BUF_BYTES, 0);
    for (uint32_t k = 0u; k < buckets; k++) {
        if (vr_stream_read(&ends, v, 8u, r, what) != 0)
            goto done;
        const uint64_t points = load_le64(v) - sum; /* far too many if the number goes down */
        if (points > hdr->count - sum) {
            vr_set_err(r, VERIFY_CORRUPT, what, 0, "the points up to bucket %" PRIu32 " are fewer than before, or too many", k);
            goto done;
        }
        blocks += (points + FOR64_SUPER - 1u) / FOR64_SUPER;
        sum += points;
    }
    const uint64_t first_off = ends_off - (blocks * 20u + 8u), offs_off = first_off + blocks * 8u, crcs_off = offs_off + (blocks + 1u) * 8u;
    if (m->order_size - ends_bytes < blocks * 20u + 8u) {
        vr_set_err(r, VERIFY_CORRUPT, what, 0, "the section is smaller than its lists");
        goto done;
    }
    vr_stream_init(&ends, src, first_off, end, bufs, VR_DIR_BUF_BYTES, 1);
    while (vr_stream_remaining(&ends) != 0u) {
        if (vr_stream_read(&ends, v, vr_stream_remaining(&ends) < 8u ? 4u : 8u, r, what) != 0)
            goto done;
    }
    if (ends.crc != m->order_crc32) {
        vr_set_err(r, VERIFY_CORRUPT, what, 0, "directory CRC-32 mismatch (stored=0x%08" PRIx32 ", actual=0x%08" PRIx32 ")",
                   m->order_crc32, ends.crc);
        goto done;
    }

    vr_stream_init(&ends, src, ends_off, end, bufs, VR_DIR_BUF_BYTES, 0);
    vr_stream_init(&first, src, first_off, offs_off, bufs + VR_DIR_BUF_BYTES, VR_DIR_BUF_BYTES, 0);
    vr_stream_init(&offs, src, offs_off, crcs_off, bufs + 2u * VR_DIR_BUF_BYTES, VR_DIR_BUF_BYTES, 0);
    vr_stream_init(&crcs, src, crcs_off, ends_off, bufs + 3u * VR_DIR_BUF_BYTES, VR_DIR_BUF_BYTES, 0);
    if (vr_stream_read(&offs, v, 8u, r, what) != 0)
        goto done;
    uint64_t at = load_le64(v), b = 0u;
    int fits = at == m->order_off;
    sum = 0u;
    for (uint32_t k = 0u; fits && k < buckets; k++) {
        if (vr_stream_read(&ends, v, 8u, r, what) != 0)
            goto done;
        uint64_t left = load_le64(v) - sum, chain = k;
        sum += left;
        for (; left > 0u; b++) {
            const size_t n = left < FOR64_SUPER ? (size_t)left : FOR64_SUPER;
            unsigned char f[8], o[8], c[4];
            if (vr_stream_read(&first, f, 8u, r, what) != 0 || vr_stream_read(&offs, o, 8u, r, what) != 0 ||
                vr_stream_read(&crcs, c, 4u, r, what) != 0)
                goto done;
            const uint64_t next = load_le64(o), len = next - at; /* far too large if it ends before it begins */
            fits = len <= FOR64_MAX_SUPER_BYTES;
            if (fits) {
                if (vr_read_exact(src, raw, (size_t)len, at, r, what) != 0)
                    goto done;
                fits = vr_crc32(0u, raw, (size_t)len) == load_le32(c) && for64_decode_super(raw, (size_t)len, n, keys) == 0 &&
                       keys[0] == load_le64(f);
            }
            if (!fits)
                break; /* b is its number */
            if (values != NULL && vr_values_block(values, blocks - b, n, its, r) != 0)
                goto done;
            for (size_t i = 0u; i < n; i++) {
                chain = vr_chain(chain, keys[i]);
                chain = values != NULL ? vr_chain(chain, its[i]) : chain;
            }
            at = next;
            left -= n;
        }
        if (fits && chain != seen[k]) {
            vr_set_err(r, VERIFY_CORRUPT, what, 0, "bucket %" PRIu32 " has other points or values by time than by place", k);
            goto done;
        }
    }
    if (!fits || at != first_off) {
        vr_set_err(r, VERIFY_CORRUPT, what, 0, "superblock %" PRIu64 " by time has a wrong place, CRC-32, encoding or order", b);
        goto done;
    }
    r->time_blocks = blocks;
    rc = 0;
done:
    free(bufs);
    free(raw);
    free(keys);
    return rc;
}

/* A point as a number: added up, those of all points by place are those of all by track. Different points give the same sum by accident once in 2^64 times. */
static uint64_t vr_point(uint64_t code, uint64_t second, uint64_t values)
{
    return vr_chain(vr_chain(vr_chain(0u, code), second), values);
}

/* The tracks: every page and block, that the names begin where the first pages say, that each name's points are in order, and that all of them together are the points by place (`sum`). */
static int vr_verify_tracks(const struct vr_src *src, const struct build_header *hdr, const struct vr_v2_meta *m, const struct columns *cs, int64_t first, int64_t last,
                            uint64_t sum, struct verify_result *r)
{
    struct vr_values v = {.src = src, .what = "tracks", .words = TRACK_WORDS, .crc32 = m->tracks_crc32, .stop = m->tracks_off + m->tracks_size, .page = m->tracks_off + TRACKS_HEAD};
    unsigned char head[TRACKS_HEAD] = {0}, *begins = NULL;
    uint64_t *its = sys_malloc(VALUES_BLOCK * TRACK_WORDS * sizeof *its), before[TRACK_WORDS + 1u] = {0};
    int rc = -1;
    if (m->tracks_size >= sizeof head && vr_read_exact(src, head, sizeof head, m->tracks_off, r, v.what) != 0)
        goto done;
    const uint32_t who = load_le32(head + 4);
    if (!vr_chunk(&v.all, v.crc32, v.chunks++, head + 4, sizeof head - 4u, load_le32(head)) || who >= cs->n || !cs->c[who].category || load_le64(head + 8) != 0u ||
        (uint64_t)last - (uint64_t)first > TRACKS_LONGEST) {
        (void)vr_values_wrong(&v, r, "the head has a wrong CRC-32, or names no category, or the times are too far apart");
        goto done;
    }
    tracks_columns(cs, who, first, last, &v.columns);
    const uint64_t names = cs->c[who].names, size = tracks_pages((uint32_t)names) * VALUES_PAGE;
    if (m->tracks_size < sizeof head + size) {
        (void)vr_values_wrong(&v, r, "there are fewer pages than the names need");
        goto done;
    }
    begins = sys_malloc((size_t)size);
    if (its == NULL || begins == NULL) {
        vr_set_err(r, VERIFY_NO_MEMORY, v.what, ENOMEM, "out of memory");
        goto done;
    }
    if (vr_values_memory(&v, r) != 0 || vr_read_exact(src, begins, (size_t)size, v.page, r, v.what) != 0)
        goto done;
    v.page += size;
    uint64_t next = 0u;
    int good = 1;
    for (const unsigned char *p = begins; p < begins + size; p += VALUES_PAGE) {
        good &= vr_chunk(&v.all, v.crc32, v.chunks++, p, VALUES_PAGE - 4u, load_le32(p + VALUES_PAGE - 4u)) && load_le64(p) == next && load_le32(p + VALUES_PAGE - 8u) == 0u;
        for (uint32_t i = 1u; i <= TRACKS_BEGINS; i++) {
            good &= load_le64(p + 8u * i) >= next;
            next = load_le64(p + 8u * i);
        }
    }
    if (!good || next != hdr->count || load_le64(begins + names / TRACKS_BEGINS * VALUES_PAGE + (names % TRACKS_BEGINS + 1u) * 8u) != next) {
        (void)vr_values_wrong(&v, r, "the pages that say where each name begins: wrong CRC-32, or the names can't begin so");
        goto done;
    }
    if (vr_values_begin(&v, r) != 0)
        goto done;
    uint64_t name = 0u;
    for (uint64_t at = 0u; at < hdr->count;) {
        const size_t n = hdr->count - at < VALUES_BLOCK ? (size_t)(hdr->count - at) : VALUES_BLOCK;
        if (vr_values_block(&v, (hdr->count - at + VALUES_BLOCK - 1u) / VALUES_BLOCK, n, its, r) != 0)
            goto done;
        for (const uint64_t *p = its; p < its + n * TRACK_WORDS; p += TRACK_WORDS, at++) {
            while (load_le64(begins + name / TRACKS_BEGINS * VALUES_PAGE + (name % TRACKS_BEGINS + 1u) * 8u) <= at)
                name++; /* the last one ends behind the last point */
            const uint64_t now[TRACK_WORDS + 1u] = {name, p[0], geo_code((uint32_t)(p[1] >> 32), (uint32_t)p[1]), p[2] | name << cs->c[who].shift};
            unsigned k = 0u;
            while (k < TRACK_WORDS && now[k] == before[k])
                k++;
            if (now[k] < before[k] || p[0] == 0u) {
                vr_set_err(r, VERIFY_CORRUPT, v.what, 0, "point %" PRIu64 " isn't in the order of names, seconds, places and values, or has no second", at);
                goto done;
            }
            memcpy(before, now, sizeof before);
            sum -= vr_point(now[2], now[1], now[3]);
        }
    }
    rc = vr_values_end(&v, r);
    if (rc == 0 && sum != 0u)
        rc = vr_values_wrong(&v, r, "these are other points than by place");
    r->has_tracks = 1;
done:
    free(begins);
    free(its);
    free(v.v);
    return rc;
}

/* The points of one code must be in time order, to the second if the file knows it, and points of one time in the order of their values. Reads the codes of many blocks, then the times of the repeated ones: in
 * the lower levels of the time index they are far apart, and in a larger batch more of them are close together. Half of
 * this batch would take 1.9 times as long for New York's taxis. A file with its points in the order of their times, too: reads all
 * times, and checks that part. Reads and checks the values. A file with tracks: reads all times, too, and checks them. */
static int vr_verify_equal_code_buckets(const struct vr_src *src, const struct build_header *hdr,
                                        const struct vr_v2_meta *m, unsigned char *stage, struct verify_result *r)
{
    struct wm_index *wm = NULL;
    enum tilefile_status wst = wm_open(src->fd, src->buf, src->size, hdr->count, m->wm_off, m->wm_bytes, m->t_epoch,
                                       m->t_step, m->wm_bits, m->wm_crc32, &wm);
    if (wst != TILEFILE_OK) {
        enum verify_status vs = wst == TILEFILE_NO_MEMORY  ? VERIFY_NO_MEMORY
                                : wst == TILEFILE_OPEN_ERROR ? VERIFY_IO_ERROR
                                                             : VERIFY_CORRUPT;
        vr_set_err(r, vs, "wm_header", vs == VERIFY_IO_ERROR ? errno : 0,
                   "failed opening WM for equal-code timestamp order check");
        return -1;
    }
    if (m->seconds_size != 0u)
        wm_set_seconds(wm, m->seconds_off, m->seconds_crc32);
    enum { BATCH = WM_EXTRACT_LIMIT / FOR64_SUPER - 1 }; /* blocks; one more point in front is the last of the batch before */
    struct wm_cursor *wc = wm_cursor_new(wm);
    unsigned char *sb_buf = sys_malloc(FOR64_MAX_SUPER_BYTES);
    uint64_t *keys = sys_malloc(FOR64_SUPER * sizeof *keys), key = UINT64_MAX; /* no code is that large */
    unsigned char *same = sys_malloc(BATCH * FOR64_SUPER + 1u);                /* 1: the code of the point before */
    const size_t most = BATCH * FOR64_SUPER + 1u;
    uint16_t *bkts = sys_malloc((m->seconds_size != 0u ? 2u : 1u) * most * sizeof *bkts);
    uint16_t *seconds = bkts != NULL && m->seconds_size != 0u ? bkts + most : NULL;
    const uint32_t buckets = m->order_size != 0u ? wm_get_params(wm)->max_bucket + 1u : 0u;
    const int tracks = m->tracks_size != 0u, all_times = buckets != 0u || tracks;
    const int64_t first = (m->flags & GPT2_FLAG_EPOCH_SLOT) != 0u ? m->t_data_min : m->t_epoch; /* of all times, exactly, if the file knows the seconds */
    uint64_t sum = 0u; /* of all points: see vr_point */
    uint64_t *seen = buckets != 0u ? sys_malloc(buckets * sizeof *seen) : NULL; /* see vr_verify_time_order */
    uint64_t *all = all_times ? sys_malloc((BATCH * FOR64_SUPER + 1u) * sizeof *all) : NULL;
    uint64_t *its = m->values_size != 0u ? sys_malloc((BATCH * FOR64_SUPER + 1u) * sizeof *its) : NULL; /* each point's values */
    struct vr_values values = {.v = NULL};
    int rc = -1;
    if (wc == NULL || sb_buf == NULL || keys == NULL || same == NULL || bkts == NULL || (buckets != 0u && seen == NULL) || (all_times && all == NULL) ||
        (m->values_size != 0u && its == NULL)) {
        vr_set_err(r, VERIFY_NO_MEMORY, "wm_chunk", ENOMEM, "out of memory");
        goto done;
    }
    if (its != NULL && vr_values_open(&values, src, m, hdr->count, r) != 0)
        goto done;
    for (uint32_t k = 0u; k < buckets; k++)
        seen[k] = k;
    struct vr_stream bo_st;
    uint64_t bo_off = m->dir_off + m->block_count * 8u;
    vr_stream_init(&bo_st, src, bo_off, bo_off + (m->block_count + 1u) * 8u, stage, VR_STAGE_BYTES, 0);
    unsigned char b8[8];
    if (vr_stream_read(&bo_st, b8, 8u, r, "directory") != 0)
        goto done;
    uint64_t prev_off = load_le64(b8);
    size_t n = 0u; /* points in the batch: from point `pos` on */
    uint64_t pos = 0u;
    for (uint64_t b = 0u; b < m->block_count; b++) {
        if (vr_stream_read(&bo_st, b8, 8u, r, "directory") != 0)
            goto done;
        uint64_t next_off = load_le64(b8);
        size_t bn = (size_t)(hdr->count - b * FOR64_SUPER < FOR64_SUPER ? hdr->count - b * FOR64_SUPER : FOR64_SUPER);
        uint64_t clen = next_off - prev_off;
        if (next_off <= prev_off || clen > FOR64_MAX_SUPER_BYTES ||
            vr_read_exact(src, sb_buf, (size_t)clen, prev_off, r, "superblock") != 0) {
            if (r->status == VERIFY_OK)
                vr_set_err(r, VERIFY_CORRUPT, "superblock", 0, "superblock %" PRIu64 " bounds changed", b);
            goto done;
        }
        if (for64_decode_super(sb_buf, (size_t)clen, bn, keys) != 0) {
            vr_set_err(r, VERIFY_CORRUPT, "superblock", 0, "invalid FOR-64 encoding in superblock %" PRIu64, b);
            goto done;
        }
        prev_off = next_off;
        if (its != NULL && vr_values_block(&values, m->block_count - b, bn, its + n, r) != 0)
            goto done;
        if (all_times)
            memcpy(all + n, keys, bn * sizeof *keys);
        for (size_t k = 0u; k < bn; k++) {
            same[n++] = keys[k] == key;
            key = keys[k];
        }
        if (b + 1u < m->block_count && n + FOR64_SUPER <= BATCH * FOR64_SUPER + 1u)
            continue;

        size_t from = 1u, to = n; /* the first and the last repeated code */
        while (!all_times && from < to && !same[from])
            from++;
        while (!all_times && from < to && !same[to - 1u])
            to--;
        if ((from < to || all_times) && vr_wm_buckets(wc, pos + from - 1u, pos + to, bkts + from - 1u, seconds != NULL ? seconds + from - 1u : NULL, r) != 0)
            goto done;
        for (size_t k = pos == 0u ? 0u : 1u; buckets != 0u && k < n; k++) {
            if (bkts[k] >= buckets) {
                vr_set_err(r, VERIFY_CORRUPT, "wm_chunk", 0, "a time after the last one at index %" PRIu64, pos + k);
                goto done;
            }
            seen[bkts[k]] = vr_chain(seen[bkts[k]], all[k]);
            if (its != NULL)
                seen[bkts[k]] = vr_chain(seen[bkts[k]], its[k]);
        }
        for (size_t k = pos == 0u ? 0u : 1u; tracks && k < n; k++)
            sum += vr_point(all[k], (uint64_t)m->t_epoch + (uint64_t)bkts[k] * m->t_step + (seconds != NULL ? seconds[k] : 0u) - (uint64_t)first + 1u, its[k]);
        for (size_t k = from; k < to; k++) {
            if (same[k] & (bkts[k] == bkts[k - 1u]) && seconds != NULL && seconds[k] < seconds[k - 1u]) {
                vr_set_err(r, VERIFY_CORRUPT, "seconds", 0, "of two points with the same place, the later one comes first, at index %" PRIu64, pos + k);
                goto done;
            }
            if (same[k] & (bkts[k] == bkts[k - 1u]) && (seconds == NULL || seconds[k] == seconds[k - 1u]) && its != NULL && its[k] < its[k - 1u]) {
                vr_set_err(r, VERIFY_CORRUPT, VALUES, 0, "of two points with the same place and time, the one with the lower values comes last, at index %" PRIu64, pos + k);
                goto done;
            }
            if (same[k] & (bkts[k] < bkts[k - 1u])) {
                vr_set_err(r, VERIFY_CORRUPT, "wm_chunk", 0,
                           "decreasing timestamp bucket (%" PRIu16 " < %" PRIu16
                           ") on equal Morton code at index %" PRIu64,
                           bkts[k], bkts[k - 1u], pos + k);
                goto done;
            }
        }
        pos += n - 1u; /* `key` is the code of this one */
        if (its != NULL)
            its[0] = its[n - 1u];
        n = 1u;
    }
    rc = buckets != 0u ? vr_verify_time_order(src, hdr, m, buckets, seen, its != NULL ? &values : NULL, r) : 0;
    rc = rc == 0 && its != NULL ? vr_values_end(&values, r) : rc;
    r->columns = values.columns.n;
    if (rc == 0 && tracks)
        rc = vr_verify_tracks(src, hdr, m, &values.columns, first, wm_get_params(wm)->t_max, sum, r);
done:
    vr_values_close(&values);
    free(its);
    free(all);
    free(seen);
    free(bkts);
    free(same);
    free(keys);
    free(sb_buf);
    wm_cursor_free(wc);
    wm_close(wm);
    return rc;
}

static enum verify_status verify_v2(const struct vr_src *src, const unsigned char hbuf[GPT2_HEADER_SIZE],
                                    struct verify_result *r)
{
    r->format = 2;
    struct build_header hdr;
    struct vr_v2_meta m;
    if (vr_parse_v2_header(hbuf, src->size, &hdr, &m, r) != 0)
        return r->status;

    r->count = hdr.count;
    r->superblocks = m.block_count;
    r->pyramid_tiles = m.pidx_count;
    r->has_time = (m.flags & GPT2_FLAG_WM_TIME) != 0u;
    r->has_seconds = (m.flags & GPT2_FLAG_SECONDS) != 0u;
    r->wm_bits = m.wm_bits;

    /* Streaming gpt2_header_fingerprint() seed matching src/gpt2.c:1158-1164. */
    uint64_t fp_a = UINT64_C(14695981039346656037);
    uint64_t fp_b = UINT64_C(0x243f6a8885a308d3);
    for (size_t i = 0u; i < GPT2_HEADER_SIZE; i += 8u)
        vr_fp_u64(&fp_a, &fp_b, load_le64(hbuf + i));
    vr_fp_u64(&fp_a, &fp_b, m.block_count);

    /* Empty .gpt2 (count == 0): verify directory sentinel block_offs[0] == 512 and its CRC-32. */
    if (hdr.count == 0u) {
        if (m.pidx_crc32 != 0u) {
            vr_set_err(r, VERIFY_CORRUPT, "pyramid_index", 0, "empty .gpt2 has non-zero pidx_crc32");
            return r->status;
        }
        unsigned char bo0[8];
        if (vr_read_exact(src, bo0, 8u, m.dir_off, r, "directory") != 0)
            return r->status;
        if (load_le64(bo0) != GPT2_HEADER_SIZE) {
            vr_set_err(r, VERIFY_CORRUPT, "directory", 0, "empty .gpt2 directory offset != 512");
            return r->status;
        }
        uint32_t dcrc = vr_crc32(0u, bo0, 8u);
        if (dcrc != m.dir_crc32) {
            vr_set_err(r, VERIFY_CORRUPT, "directory", 0, "empty .gpt2 dir_crc32 mismatch");
            return r->status;
        }
        vr_fp_u64(&fp_a, &fp_b, 0u); /* pidx_count */
        vr_fp_u64(&fp_a, &fp_b, 0u); /* has_wm */
        r->fp1 = vr_mix64(fp_a ^ (fp_b >> 13));
        r->fp2 = vr_mix64(fp_b ^ (fp_a << 7));
        return vr_except(vr_gaps(src, hbuf, &m, r), r);
    }

    /* Pass 1: streaming pidx pre-pass (CRC-32, ascending tile_keys, bounds, per-zoom ranges, contiguity). */
    uint64_t z_pidx_off[GEO_MAX_ZOOM + 1];
    uint64_t z_pidx_cnt[GEO_MAX_ZOOM + 1];
    memset(z_pidx_off, 0, sizeof z_pidx_off);
    memset(z_pidx_cnt, 0, sizeof z_pidx_cnt);

    unsigned char *stage = sys_malloc(VR_STAGE_BYTES);
    if (stage == NULL) {
        vr_set_err(r, VERIFY_NO_MEMORY, "pyramid_index", ENOMEM, "out of memory");
        return r->status;
    }

    if (m.pidx_count == 0u) {
        if (m.pidx_crc32 != 0u) {
            free(stage);
            vr_set_err(r, VERIFY_CORRUPT, "pyramid_index", 0, "pidx_count=0 with non-zero pidx_crc32");
            return r->status;
        }
    } else {
        struct vr_stream pst;
        vr_stream_init(&pst, src, m.pidx_off, m.pidx_off + m.pidx_count * GPT2_PENTRY_WIRE_SIZE, stage,
                       VR_STAGE_BYTES, 1);
        uint64_t prev_tk = 0u;
        for (uint64_t i = 0u; i < m.pidx_count; i++) {
            unsigned char rec[GPT2_PENTRY_WIRE_SIZE];
            if (vr_stream_read(&pst, rec, sizeof rec, r, "pyramid_index") != 0) {
                free(stage);
                return r->status;
            }
            uint64_t tk = load_le64(rec + 0);
            uint64_t foff = load_le64(rec + 8);
            uint64_t pts = load_le64(rec + 16);
            uint32_t clen = load_le32(rec + 24);
            if (i == 0u) {
                if (tk != 0u || pts != hdr.count) {
                    free(stage);
                    vr_set_err(r, VERIFY_CORRUPT, "pyramid_index", 0, "pidx[0] must be root tile 0/0/0 with all points");
                    return r->status;
                }
            } else if (tk <= prev_tk) {
                free(stage);
                vr_set_err(r, VERIFY_CORRUPT, "pyramid_index", 0, "non-ascending tile_key in pidx[%" PRIu64 "]", i);
                return r->status;
            }
            if ((tk >> 53) != 0u) {
                free(stage);
                vr_set_err(r, VERIFY_CORRUPT, "pyramid_index", 0, "invalid tile_key bits in pidx[%" PRIu64 "]", i);
                return r->status;
            }
            unsigned z = (unsigned)(tk >> 48);
            uint64_t pref = tk & ((UINT64_C(1) << 48) - 1u);
            if (z > GEO_MAX_ZOOM || (z < GEO_MAX_ZOOM && (pref >> (2u * z)) != 0u) || pts < m.pyr_thresh ||
                pts > hdr.count || clen == 0u || clen > GPT2_MAX_PYR_BLOB || foff < m.pyr_off || foff >= m.dir_off ||
                (uint64_t)clen > m.dir_off - foff) {
                free(stage);
                vr_set_err(r, VERIFY_CORRUPT, "pyramid_index", 0, "invalid record fields in pidx[%" PRIu64 "]", i);
                return r->status;
            }
            if (z_pidx_cnt[z] == 0u)
                z_pidx_off[z] = m.pidx_off + i * GPT2_PENTRY_WIRE_SIZE;
            z_pidx_cnt[z]++;
            prev_tk = tk;
        }
        if (pst.crc != m.pidx_crc32) {
            free(stage);
            vr_set_err(r, VERIFY_CORRUPT, "pyramid_index", 0,
                       "pidx CRC-32 mismatch (stored=0x%08" PRIx32 ", actual=0x%08" PRIx32 ")", m.pidx_crc32,
                       pst.crc);
            return r->status;
        }

        /* Zoom-descending exact contiguity of pyramid blobs across [pyr_off, dir_off). */
        uint64_t cursor = m.pyr_off;
        for (unsigned z = GEO_MAX_ZOOM + 1u; z-- > 0u;) {
            if (z_pidx_cnt[z] == 0u)
                continue;
            vr_stream_init(&pst, src, z_pidx_off[z], z_pidx_off[z] + z_pidx_cnt[z] * GPT2_PENTRY_WIRE_SIZE, stage,
                           VR_STAGE_BYTES, 0);
            for (uint64_t i = 0u; i < z_pidx_cnt[z]; i++) {
                unsigned char rec[GPT2_PENTRY_WIRE_SIZE];
                if (vr_stream_read(&pst, rec, sizeof rec, r, "pyramid_index") != 0) {
                    free(stage);
                    return r->status;
                }
                uint64_t foff = load_le64(rec + 8);
                uint32_t clen = load_le32(rec + 24);
                if (foff != cursor || (uint64_t)clen > m.dir_off - cursor) {
                    free(stage);
                    vr_set_err(r, VERIFY_CORRUPT, "pyramid_blob", 0,
                               "pyramid blob gap or overlap at zoom %u entry %" PRIu64 " (off=%" PRIu64 ", want=%" PRIu64
                               ")",
                               z, i, foff, cursor);
                    return r->status;
                }
                cursor += (uint64_t)clen;
            }
        }
        if (cursor != m.dir_off) {
            free(stage);
            vr_set_err(r, VERIFY_CORRUPT, "pyramid_blob", 0,
                       "pyramid section ends at %" PRIu64 ", expected dir_off=%" PRIu64, cursor, m.dir_off);
            return r->status;
        }
    }

    /* Pre-verify directory CRC-32 sequentially so bit flips in block_crcs/first_keys/block_offs report directory. */
    {
        uint32_t dcrc = 0u;
        uint64_t pos = m.dir_off;
        uint64_t rem = m.pidx_off - m.dir_off;
        while (rem > 0u) {
            size_t take = rem > VR_STAGE_BYTES ? VR_STAGE_BYTES : (size_t)rem;
            if (vr_read_exact(src, stage, take, pos, r, "directory") != 0) {
                free(stage);
                return r->status;
            }
            dcrc = vr_crc32(dcrc, stage, take);
            pos += (uint64_t)take;
            rem -= (uint64_t)take;
        }
        if (dcrc != m.dir_crc32) {
            free(stage);
            vr_set_err(r, VERIFY_CORRUPT, "directory", 0,
                       "directory CRC-32 mismatch (stored=0x%08" PRIx32 ", actual=0x%08" PRIx32 ")", m.dir_crc32,
                       dcrc);
            return r->status;
        }
    }

    /* Pass 2: single sequential superblock + directory + 25-zoom lockstep pyramid-blob pass. */
    struct vr_stats stats;
    memset(&stats, 0, sizeof stats);
    stats.hist_x = sys_calloc(VR_HIST_BUCKETS, sizeof(uint64_t));
    stats.hist_y = sys_calloc(VR_HIST_BUCKETS, sizeof(uint64_t));
    uint64_t *sb_keys = sys_malloc(FOR64_SUPER * sizeof *sb_keys);
    unsigned char *sb_buf = sys_malloc(FOR64_MAX_SUPER_BYTES);
    unsigned char *dir_bufs = sys_malloc(VR_DIR_BUF_BYTES * 3u);
    unsigned char *z_bufs = sys_malloc((GEO_MAX_ZOOM + 1u) * (VR_Z_PIDX_BYTES + VR_Z_BLOB_BYTES));
    struct vr_zstate *zs = sys_calloc(GEO_MAX_ZOOM + 1u, sizeof *zs), *zoom[GEO_MAX_ZOOM + 1];
    if (stats.hist_x == NULL || stats.hist_y == NULL || sb_keys == NULL || sb_buf == NULL || dir_bufs == NULL ||
        z_bufs == NULL || zs == NULL) {
        vr_set_err(r, VERIFY_NO_MEMORY, "superblock", ENOMEM, "out of memory");
        goto cleanup;
    }

    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++) {
        unsigned char *zp = z_bufs + (size_t)z * (VR_Z_PIDX_BYTES + VR_Z_BLOB_BYTES);
        zoom[z] = &zs[z];
        zs[z].z = z;
        zs[z].pyr_thresh = m.pyr_thresh;
        zs[z].max_px = hdr.max_pixel_count[z];
        zs[z].pidx_rem = z_pidx_cnt[z];
        zs[z].blob_buf = zp + VR_Z_PIDX_BYTES;
        if (z_pidx_cnt[z] > 0u) {
            vr_stream_init(&zs[z].pidx_st, src, z_pidx_off[z],
                           z_pidx_off[z] + z_pidx_cnt[z] * GPT2_PENTRY_WIRE_SIZE, zp, VR_Z_PIDX_BYTES, 0);
            if (vr_z_load_next_pidx(&zs[z], r) != 0)
                goto cleanup;
        }
    }

    uint64_t fk_off = m.dir_off;
    uint64_t bo_off = fk_off + m.block_count * 8u;
    uint64_t bc_off = bo_off + (m.block_count + 1u) * 8u;
    uint64_t dir_end = bc_off + m.block_count * 4u;

    struct vr_stream fk_st, bo_st, bc_st;
    vr_stream_init(&fk_st, src, fk_off, bo_off, dir_bufs, VR_DIR_BUF_BYTES, 0);
    vr_stream_init(&bo_st, src, bo_off, bc_off, dir_bufs + VR_DIR_BUF_BYTES, VR_DIR_BUF_BYTES, 0);
    vr_stream_init(&bc_st, src, bc_off, dir_end, dir_bufs + VR_DIR_BUF_BYTES * 2u, VR_DIR_BUF_BYTES, 0);

    unsigned char b8[8], b4[4];
    if (vr_stream_read(&bo_st, b8, 8u, r, "directory") != 0)
        goto cleanup;
    uint64_t prev_off = load_le64(b8);
    if (prev_off != GPT2_HEADER_SIZE) {
        vr_set_err(r, VERIFY_CORRUPT, "directory", 0, "block_offs[0]=%" PRIu64 " != 512", prev_off);
        goto cleanup;
    }

    uint64_t prev_fk = 0u;
    uint64_t prev_last_key = 0u;
    int has_equal_codes = 0;
    for (uint64_t b = 0u; b < m.block_count; b++) {
        if (vr_stream_read(&fk_st, b8, 8u, r, "directory") != 0)
            goto cleanup;
        uint64_t fk = load_le64(b8);
        if (vr_stream_read(&bo_st, b8, 8u, r, "directory") != 0)
            goto cleanup;
        uint64_t next_off = load_le64(b8);
        if (vr_stream_read(&bc_st, b4, 4u, r, "directory") != 0)
            goto cleanup;
        uint32_t want_crc = load_le32(b4);

        if (b > 0u && fk < prev_fk) {
            vr_set_err(r, VERIFY_CORRUPT, "directory", 0, "non-monotonic first_keys[%" PRIu64 "]", b);
            goto cleanup;
        }
        size_t bn = (size_t)(hdr.count - b * FOR64_SUPER < FOR64_SUPER ? hdr.count - b * FOR64_SUPER : FOR64_SUPER);
        if (next_off <= prev_off || next_off > m.pyr_off) {
            vr_set_err(r, VERIFY_CORRUPT, "directory", 0, "invalid block_offs[%" PRIu64 "]=%" PRIu64, b + 1u,
                       next_off);
            goto cleanup;
        }
        uint64_t clen = next_off - prev_off;
        if (clen < for64_min_bytes(bn) || clen > for64_max_bytes(bn)) {
            vr_set_err(r, VERIFY_CORRUPT, "directory", 0, "superblock %" PRIu64 " length %" PRIu64 " out of FOR-64 bounds",
                       b, clen);
            goto cleanup;
        }
        vr_fp_u64(&fp_a, &fp_b, fk);
        vr_fp_u64(&fp_a, &fp_b, ((uint64_t)want_crc << 32) ^ clen);

        if (vr_read_exact(src, sb_buf, (size_t)clen, prev_off, r, "superblock") != 0)
            goto cleanup;
        uint32_t got_crc = vr_crc32(0u, sb_buf, (size_t)clen);
        if (got_crc != want_crc) {
            vr_set_err(r, VERIFY_CORRUPT, "superblock", 0,
                       "superblock %" PRIu64 " CRC-32 mismatch (offset %" PRIu64 ", stored=0x%08" PRIx32
                       ", actual=0x%08" PRIx32 ")",
                       b, prev_off, want_crc, got_crc);
            goto cleanup;
        }
        if (for64_decode_super(sb_buf, (size_t)clen, bn, sb_keys) != 0) {
            vr_set_err(r, VERIFY_CORRUPT, "superblock", 0, "invalid FOR-64 encoding in superblock %" PRIu64, b);
            goto cleanup;
        }
        if (sb_keys[0] != fk) {
            vr_set_err(r, VERIFY_CORRUPT, "superblock", 0,
                       "superblock %" PRIu64 " keys[0] mismatch vs directory first_keys", b);
            goto cleanup;
        }
        if (b > 0u && sb_keys[0] < prev_last_key) {
            vr_set_err(r, VERIFY_CORRUPT, "superblock", 0, "unsorted key across superblock boundary %" PRIu64, b);
            goto cleanup;
        }

        if (b == 0u)
            stats.last = ~sb_keys[0]; /* so that the first point isn't like the one before */
        for (size_t k = 0u; k < bn; k++) {
            const uint64_t code = sb_keys[k], at = b * FOR64_SUPER + k;
            if (code == stats.last)
                has_equal_codes = 1;
            else if (at > 0u && vr_end_pixels(&stats, zoom, src, stats.last ^ code, at, r) != 0)
                goto cleanup;
            stats.last = code;
        }
        prev_fk = fk;
        prev_last_key = sb_keys[bn - 1u];
        prev_off = next_off;
    }

    if (prev_off != m.pyr_off) {
        vr_set_err(r, VERIFY_CORRUPT, "directory", 0, "block_offs[B]=%" PRIu64 " != pyr_off=%" PRIu64, prev_off,
                   m.pyr_off);
        goto cleanup;
    }

    if (vr_end_pixels(&stats, zoom, src, UINT64_MAX, hdr.count, r) != 0)
        goto cleanup;
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++) {
        if (vr_z_finish_tile(&zs[z], r) != 0)
            goto cleanup;
        if (zs[z].have_next || zs[z].pidx_rem != 0u) {
            vr_set_err(r, VERIFY_CORRUPT, "pyramid_index", 0,
                       "trailing unvisited pyramid index entry at zoom %u (tile_key=%" PRIu64 ")", z, zs[z].next_tk);
            goto cleanup;
        }
    }

    if (vr_check_header_stats(&hdr, &stats, 0, NULL, r) != 0)
        goto cleanup;

    /* Fold pidx entries into streaming gpt2_header_fingerprint() in exact tile_key order while
     * re-checking pidx_crc32 so no unverified second read can slip past a concurrent edit. */
    vr_fp_u64(&fp_a, &fp_b, m.pidx_count);
    if (m.pidx_count > 0u) {
        struct vr_stream pst;
        vr_stream_init(&pst, src, m.pidx_off, m.pidx_off + m.pidx_count * GPT2_PENTRY_WIRE_SIZE, stage,
                       VR_STAGE_BYTES, 1);
        for (uint64_t i = 0u; i < m.pidx_count; i++) {
            unsigned char rec[GPT2_PENTRY_WIRE_SIZE];
            if (vr_stream_read(&pst, rec, sizeof rec, r, "pyramid_index") != 0)
                goto cleanup;
            uint64_t tk = load_le64(rec + 0);
            uint32_t clen = load_le32(rec + 24);
            uint32_t crc = load_le32(rec + 28);
            vr_fp_u64(&fp_a, &fp_b, tk);
            vr_fp_u64(&fp_a, &fp_b, ((uint64_t)crc << 32) | (uint64_t)clen);
        }
        if (pst.crc != m.pidx_crc32) {
            vr_set_err(r, VERIFY_CORRUPT, "pyramid_index", 0,
                       "pidx CRC-32 mismatch during fingerprint fold (stored=0x%08" PRIx32 ", actual=0x%08" PRIx32 ")",
                       m.pidx_crc32, pst.crc);
            goto cleanup;
        }
    }

    /* Free Pass 2 buffers before Pass 3, which has its own. */
    free(stats.hist_x);
    stats.hist_x = NULL;
    free(stats.hist_y);
    stats.hist_y = NULL;
    free(sb_keys);
    sb_keys = NULL;
    free(sb_buf);
    sb_buf = NULL;
    free(dir_bufs);
    dir_bufs = NULL;
    free(z_bufs);
    z_bufs = NULL;
    free(zs);
    zs = NULL;

    /* Pass 3: zero alignment padding + streaming Wavelet Matrix chunks & extrema. */
    const unsigned char *unknown = vr_gaps(src, hbuf, &m, r);
    if (r->status != VERIFY_OK)
        goto cleanup;
    if ((m.flags & GPT2_FLAG_WM_TIME) != 0u) {
        uint64_t wm_fp1 = 0u, wm_fp2 = 0u, wm_chks = 0u;
        if (vr_verify_wm(src, &hdr, &m, &wm_fp1, &wm_fp2, &wm_chks, r) != 0)
            goto cleanup;
        if ((has_equal_codes || m.order_size != 0u || m.values_size != 0u) && vr_verify_equal_code_buckets(src, &hdr, &m, stage, r) != 0)
            goto cleanup;
        r->wm_chunks = wm_chks;
        vr_fp_u64(&fp_a, &fp_b, UINT64_C(1));
        vr_fp_u64(&fp_a, &fp_b, wm_fp1);
        vr_fp_u64(&fp_a, &fp_b, wm_fp2);
    } else {
        vr_fp_u64(&fp_a, &fp_b, UINT64_C(0));
    }

    r->fp1 = vr_mix64(fp_a ^ (fp_b >> 13));
    r->fp2 = vr_mix64(fp_b ^ (fp_a << 7));
    (void)vr_except(unknown, r);

cleanup:
    free(stage);
    free(stats.hist_x);
    free(stats.hist_y);
    free(sb_keys);
    free(sb_buf);
    free(dir_bufs);
    free(z_bufs);
    free(zs);
    return r->status;
}

/* ---- Top-Level Dispatchers ---- */

static enum verify_status verify_src(const struct vr_src *src, struct verify_result *r)
{
    memset(r, 0, sizeof *r);
    r->file_size = src->size;
    if (src->size < 8u) {
        vr_set_err(r, VERIFY_CORRUPT, "header", 0, "file too small (%" PRIu64 " bytes)", src->size);
        return r->status;
    }
    unsigned char magic[8];
    if (vr_read_exact(src, magic, 8u, 0u, r, "header") != 0)
        return r->status;
    if (memcmp(magic, GPT2_MAGIC, 8) == 0) {
        r->format = 2;
        if (src->size < GPT2_HEADER_SIZE) {
            vr_set_err(r, VERIFY_CORRUPT, "header", 0, "v2 header cut short (%" PRIu64 " < 512 bytes)", src->size);
            return r->status;
        }
        unsigned char hbuf[GPT2_HEADER_SIZE];
        if (vr_read_exact(src, hbuf, GPT2_HEADER_SIZE, 0u, r, "header") != 0)
            return r->status;
        return verify_v2(src, hbuf, r);
    }
    if (memcmp(magic, BUILD_MAGIC, 8) == 0) {
        r->format = 1;
        if (src->size < BUILD_HEADER_SIZE) {
            vr_set_err(r, VERIFY_CORRUPT, "header", 0, "v1 header cut short (%" PRIu64 " < 256 bytes)", src->size);
            return r->status;
        }
        unsigned char hbuf[BUILD_HEADER_SIZE];
        if (vr_read_exact(src, hbuf, BUILD_HEADER_SIZE, 0u, r, "header") != 0)
            return r->status;
        return verify_v1(src, hbuf, r);
    }
    vr_set_err(r, VERIFY_CORRUPT, "header", 0, "not a .gpt or .gpt2 file (unrecognized magic at offset 0)");
    return r->status;
}

enum verify_status tilefile_verify_buf(const unsigned char *data, size_t size, struct verify_result *out)
{
    struct verify_result local;
    struct verify_result *r = out != NULL ? out : &local;
    if (data == NULL && size > 0u) {
        memset(r, 0, sizeof *r);
        vr_set_err(r, VERIFY_CORRUPT, "file", 0, "NULL data buffer");
        return r->status;
    }
    struct vr_src src = {.fd = -1, .buf = data, .size = (uint64_t)size};
    return verify_src(&src, r);
}

enum verify_status tilefile_verify_fd(int fd, uint64_t file_size, struct verify_result *out)
{
    struct verify_result local;
    struct verify_result *r = out != NULL ? out : &local;
    if (fd < 0) {
        memset(r, 0, sizeof *r);
        vr_set_err(r, VERIFY_IO_ERROR, "file", EBADF, "invalid file descriptor");
        return r->status;
    }
    struct vr_src src = {.fd = fd, .buf = NULL, .size = file_size};
    return verify_src(&src, r);
}

#ifndef GPSTILES_WASM
enum verify_status tilefile_verify_path(const char *path, struct verify_result *out)
{
    struct verify_result local;
    struct verify_result *r = out != NULL ? out : &local;
    memset(r, 0, sizeof *r);
    if (path == NULL || path[0] == '\0') {
        vr_set_err(r, VERIFY_IO_ERROR, "file", EINVAL, "empty path");
        return r->status;
    }
    int fd;
    do {
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        int e = errno != 0 ? errno : EIO;
        vr_set_err(r, VERIFY_IO_ERROR, "file", e, "%s", strerror(e));
        return r->status;
    }
    struct stat st0;
    if (fstat(fd, &st0) != 0) {
        int e = errno != 0 ? errno : EIO;
        close(fd);
        vr_set_err(r, VERIFY_IO_ERROR, "file", e, "%s", strerror(e));
        return r->status;
    }
    if (!S_ISREG(st0.st_mode)) {
        close(fd);
        vr_set_err(r, VERIFY_NOT_REGULAR, "file", 0, "not a regular file");
        return r->status;
    }
    if (st0.st_size < 0) {
        close(fd);
        vr_set_err(r, VERIFY_CORRUPT, "file", 0, "negative file size");
        return r->status;
    }
    uint64_t fsize = (uint64_t)st0.st_size;
    struct tilefile_stat_snap snap0;
    tilefile_stat_take(&st0, &snap0);
    tilefile_stat_settle(&snap0, 1u);

    size_t hdr_n = fsize < GPT2_HEADER_SIZE ? (size_t)fsize : GPT2_HEADER_SIZE;
    unsigned char hdr0[GPT2_HEADER_SIZE];
    struct vr_src src = {.fd = fd, .buf = NULL, .size = fsize};
    if (hdr_n > 0u && vr_read_exact(&src, hdr0, hdr_n, 0u, r, "header") != 0) {
        close(fd);
        return r->status;
    }

    enum verify_status st = tilefile_verify_fd(fd, fsize, r);
    /* Check whether the file changed (in-place write, preserved-mtime ctime update, truncation, or
     * path rename/replacement) during verification. Re-read the header BEFORE the final fstat() so
     * any mutation observed in either header or metadata (including ctime) is caught. */
    struct stat st1;
    int fstat_ok = (fstat(fd, &st1) == 0);
    int fstat_err = fstat_ok ? 0 : (errno != 0 ? errno : EIO);
    int modified = 0;
    if (fstat_ok) {
        struct tilefile_stat_snap snap1;
        tilefile_stat_take(&st1, &snap1);
        modified = tilefile_stat_compare(&snap0, &snap1) != TILEFILE_STAT_UNCHANGED;
    }
    if (st == VERIFY_OK) {
        if (!fstat_ok) {
            vr_set_err(r, VERIFY_IO_ERROR, "file", fstat_err, "post-verify fstat failed: %s", strerror(fstat_err));
        } else if (modified) {
            vr_set_err(r, VERIFY_IO_ERROR, "file", 0, "file modified during verify");
        } else {
            if (hdr_n > 0u) {
                unsigned char hdr1[GPT2_HEADER_SIZE];
                if (vr_read_exact(&src, hdr1, hdr_n, 0u, r, "header") != 0) {
                    /* If a concurrent truncation caused a short header re-read, report modified (IO_ERROR). */
                    struct stat st_tr;
                    if (fstat(fd, &st_tr) == 0) {
                        struct tilefile_stat_snap snap_tr;
                        tilefile_stat_take(&st_tr, &snap_tr);
                        if (tilefile_stat_compare(&snap0, &snap_tr) != TILEFILE_STAT_UNCHANGED) {
                            r->status = VERIFY_OK;
                            vr_set_err(r, VERIFY_IO_ERROR, "file", 0, "file modified during verify");
                        }
                    }
                } else if (memcmp(hdr0, hdr1, hdr_n) != 0) {
                    vr_set_err(r, VERIFY_IO_ERROR, "file", 0, "header modified during verify");
                }
            }
            if (r->status == VERIFY_OK) {
                struct stat st2, st_path;
                if (fstat(fd, &st2) != 0) {
                    int e = errno != 0 ? errno : EIO;
                    vr_set_err(r, VERIFY_IO_ERROR, "file", e, "post-verify fstat failed: %s", strerror(e));
                } else {
                    struct tilefile_stat_snap snap2;
                    tilefile_stat_take(&st2, &snap2);
                    if (tilefile_stat_compare(&snap0, &snap2) != TILEFILE_STAT_UNCHANGED) {
                        vr_set_err(r, VERIFY_IO_ERROR, "file", 0, "file modified during verify");
                    } else if (stat(path, &st_path) != 0 || (uint64_t)st_path.st_dev != snap0.dev ||
                               (uint64_t)st_path.st_ino != snap0.ino) {
                        vr_set_err(r, VERIFY_IO_ERROR, "file", 0, "path replaced or removed during verify");
                    }
                }
            }
        }
    } else if (st == VERIFY_CORRUPT && modified) {
        r->status = VERIFY_OK; /* allow vr_set_err to supersede static VERIFY_CORRUPT with concurrent modification */
        vr_set_err(r, VERIFY_IO_ERROR, "file", 0, "file modified during verify");
    }
    close(fd);
    return r->status;
}
#else
enum verify_status tilefile_verify_path(const char *path, struct verify_result *out)
{
    struct verify_result local;
    struct verify_result *r = out != NULL ? out : &local;
    memset(r, 0, sizeof *r);
    (void)path;
    vr_set_err(r, VERIFY_IO_ERROR, "file", ENOSYS, "path verification unavailable in wasm");
    return r->status;
}
#endif
