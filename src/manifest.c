/* manifest.c: opt-in immutable disjoint time-epoch manifest (.gpsm, "GPSMAN1\0", step 38)
 * declared in manifest.h. Pure C11 with explicit little-endian wire layout, pinned-dir O_NOFOLLOW
 * segment open/verify, atomic commit/add/drop/gc, streaming K-way compaction merge, and unified
 * manifest query/export/shared-budget polygon execution. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE /* openat, O_NOFOLLOW, O_DIRECTORY, fstatat, fdopendir, renameat, unlinkat, fsync */
#else
#define _POSIX_C_SOURCE 200809L /* openat, O_NOFOLLOW, fstatat, fdopendir, renameat, unlinkat, fsync, pread */
#endif

#include "manifest.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef GPSTILES_WASM
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#endif
#include <unistd.h>
#include <zlib.h>

#include "cache.h"
#include "for64.h"
#include "geo.h"
#include "import.h"
#include "sys.h"
#include "wm.h"

#if defined(__GNUC__) || defined(__clang__)
#define MAN_NOINLINE __attribute__((noinline))
#else
#define MAN_NOINLINE
#endif

#define MAN_HIST_BUCKETS 65536u
#define MAN_ITER_BUF 256u
#define MAN_SCAN_LIMIT 64u
#define MAN_COPY_BUF (64u * 1024u)

/* ---- Little-Endian, Error Formatting & Fingerprinting ---- */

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

static uint64_t man_mix64(uint64_t x)
{
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

static void man_fp_u64(uint64_t *a, uint64_t *b, uint64_t v)
{
    *a = man_mix64(*a ^ v);
    *b = man_mix64(*b + v + UINT64_C(0x9e3779b97f4a7c15));
}

static uint32_t bit_width_u64(uint64_t v)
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

static void man_set_err(char *err, size_t cap, const char *fmt, ...)
{
    if (err == NULL || cap == 0u)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

static void man_compute_fp(const unsigned char open_hdr[MANIFEST_HEADER_SIZE], const struct manifest_seg *segs,
                           uint32_t seg_count, uint64_t *fp1_out, uint64_t *fp2_out)
{
    uint64_t a = UINT64_C(0x736f6d6570736575);
    uint64_t b = UINT64_C(0x646f72616e646f6d);
    for (size_t i = 0u; i < MANIFEST_HEADER_SIZE; i += 8u)
        man_fp_u64(&a, &b, load_le64(open_hdr + i));
    man_fp_u64(&a, &b, (uint64_t)seg_count);
    for (uint32_t i = 0u; i < seg_count; i++) {
        man_fp_u64(&a, &b, (uint64_t)segs[i].slot_index);
        man_fp_u64(&a, &b, (uint64_t)segs[i].t_data_min_q);
        man_fp_u64(&a, &b, (uint64_t)segs[i].t_data_max_q);
        man_fp_u64(&a, &b, segs[i].count);
        man_fp_u64(&a, &b, segs[i].file_size);
        man_fp_u64(&a, &b, segs[i].fp1);
        man_fp_u64(&a, &b, segs[i].fp2);
    }
    *fp1_out = man_mix64(a ^ (b >> 13));
    *fp2_out = man_mix64(b ^ (a << 7));
}

/* ---- Wire Validation & Encoding ---- */

int manifest_valid_filename(const char *name)
{
    if (name == NULL)
        return 0;
    size_t len = strlen(name);
    if (len < 6u || len >= MANIFEST_NAME_MAX)
        return 0;
    if (name[0] == '.' || strcmp(name + len - 5u, ".gpt2") != 0)
        return 0;
    for (size_t i = 0u; i < len; i++) {
        char c = name[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                 c == '-';
        if (!ok)
            return 0;
        if (c == '.' && i > 0u && name[i - 1u] == '.')
            return 0;
    }
    return 1;
}

int manifest_parse_buf(const unsigned char *buf, size_t len, struct manifest_wire *out, char *err, size_t err_cap)
{
    if (out != NULL)
        memset(out, 0, sizeof *out);
    if (buf == NULL || out == NULL || len < MANIFEST_HEADER_SIZE) {
        man_set_err(err, err_cap, "manifest shorter than 512-byte header");
        return -1;
    }
    if (memcmp(buf, MANIFEST_MAGIC, 8) != 0) {
        man_set_err(err, err_cap, "bad manifest magic (expected GPSMAN1)");
        return -1;
    }
    uint32_t ver = load_le32(buf + 8);
    if (ver != MANIFEST_VERSION) {
        man_set_err(err, err_cap, "unsupported manifest version %" PRIu32, ver);
        return -1;
    }
    if (load_le32(buf + 12) != MANIFEST_HEADER_SIZE) {
        man_set_err(err, err_cap, "invalid manifest header_size");
        return -1;
    }
    unsigned char hcopy[MANIFEST_HEADER_SIZE];
    memcpy(hcopy, buf, MANIFEST_HEADER_SIZE);
    memset(hcopy + 16, 0, 4);
    uint32_t got_hcrc = (uint32_t)crc32(0u, hcopy, MANIFEST_HEADER_SIZE);
    if (got_hcrc != load_le32(buf + 16)) {
        man_set_err(err, err_cap, "manifest header CRC-32 mismatch");
        return -1;
    }
    if (load_le32(buf + 20) != 0u) {
        man_set_err(err, err_cap, "unknown manifest header flags");
        return -1;
    }
    for (size_t i = 320u; i < MANIFEST_HEADER_SIZE; i++) {
        if (buf[i] != 0u) {
            man_set_err(err, err_cap, "non-zero reserved byte at manifest offset %zu", i);
            return -1;
        }
    }

    uint64_t generation = load_le64(buf + 24);
    uint32_t seg_count = load_le32(buf + 32);
    uint32_t entry_size = load_le32(buf + 36);
    uint32_t entries_crc = load_le32(buf + 40);
    uint32_t grid_step = load_le32(buf + 44);
    int64_t grid_anchor = (int64_t)load_le64(buf + 48);
    uint64_t total_points = load_le64(buf + 56);
    int64_t t_min_q = (int64_t)load_le64(buf + 296);
    int64_t t_max_q = (int64_t)load_le64(buf + 304);
    uint64_t total_bytes = load_le64(buf + 312);

    if (generation == 0u) {
        man_set_err(err, err_cap, "manifest generation must be >= 1");
        return -1;
    }
    if (seg_count == 0u || seg_count > MANIFEST_MAX_SEGMENTS) {
        man_set_err(err, err_cap, "manifest seg_count %" PRIu32 " outside [1, %u]", seg_count, MANIFEST_MAX_SEGMENTS);
        return -1;
    }
    if (entry_size != MANIFEST_ENTRY_SIZE) {
        man_set_err(err, err_cap, "invalid manifest entry_size %" PRIu32, entry_size);
        return -1;
    }
    size_t want_len = MANIFEST_HEADER_SIZE + (size_t)seg_count * MANIFEST_ENTRY_SIZE;
    if (len != want_len) {
        man_set_err(err, err_cap, "manifest size %zu does not match seg_count %" PRIu32 " (want %zu)", len, seg_count,
                    want_len);
        return -1;
    }
    uint32_t got_ecrc = (uint32_t)crc32(0u, buf + MANIFEST_HEADER_SIZE, (uInt)(seg_count * MANIFEST_ENTRY_SIZE));
    if (got_ecrc != entries_crc) {
        man_set_err(err, err_cap, "manifest entries CRC-32 mismatch");
        return -1;
    }
    if (grid_step == 0u || grid_anchor < IMPORT_TIME_MIN || grid_anchor > IMPORT_TIME_MAX) {
        man_set_err(err, err_cap, "invalid manifest grid anchor or step");
        return -1;
    }
    if (total_points == 0u) {
        man_set_err(err, err_cap, "manifest total_points must be >= 1");
        return -1;
    }
    if (t_min_q < IMPORT_TIME_MIN || t_max_q > IMPORT_TIME_MAX || t_min_q > t_max_q) {
        man_set_err(err, err_cap, "invalid manifest time span [t_min_q, t_max_q]");
        return -1;
    }

    struct build_header hdr;
    memset(&hdr, 0, sizeof hdr);
    hdr.count = total_points;
    hdr.min_x = load_le32(buf + 64);
    hdr.min_y = load_le32(buf + 68);
    hdr.max_x = load_le32(buf + 72);
    hdr.max_y = load_le32(buf + 76);
    hdr.view_min_x = load_le32(buf + 80);
    hdr.view_min_y = load_le32(buf + 84);
    hdr.view_max_x = load_le32(buf + 88);
    hdr.view_max_y = load_le32(buf + 92);
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++)
        hdr.max_pixel_count[z] = load_le64(buf + 96u + 8u * z);
    if (!tilefile_stats_possible(&hdr)) {
        man_set_err(err, err_cap, "impossible manifest global stats");
        return -1;
    }

    uint64_t sum_pts = 0u, sum_bytes = 0u;
    for (uint32_t i = 0u; i < seg_count; i++) {
        const unsigned char *ep = buf + MANIFEST_HEADER_SIZE + (size_t)i * MANIFEST_ENTRY_SIZE;
        struct manifest_wire_entry *e = &out->entries[i];
        e->slot_index = (int64_t)load_le64(ep + 0);
        e->t_epoch = (int64_t)load_le64(ep + 8);
        e->t_data_min_q = (int64_t)load_le64(ep + 16);
        e->t_data_max_q = (int64_t)load_le64(ep + 24);
        e->count = load_le64(ep + 32);
        e->file_size = load_le64(ep + 40);
        e->fp1 = load_le64(ep + 48);
        e->fp2 = load_le64(ep + 56);

        int64_t want_ep = 0;
        if (gpt2_slot_epoch(grid_anchor, grid_step, e->slot_index, &want_ep) != 0 || want_ep != e->t_epoch) {
            man_set_err(err, err_cap, "segment %" PRIu32 " t_epoch disagrees with grid/slot", i);
            return -1;
        }
        if (e->t_data_min_q < e->t_epoch || e->t_data_min_q > e->t_data_max_q || e->t_data_max_q > IMPORT_TIME_MAX) {
            man_set_err(err, err_cap, "segment %" PRIu32 " time range out of slot bounds", i);
            return -1;
        }
        uint64_t dmin = (uint64_t)e->t_data_min_q - (uint64_t)e->t_epoch;
        uint64_t dmax = (uint64_t)e->t_data_max_q - (uint64_t)e->t_epoch;
        if ((dmin % grid_step) != 0u || (dmax % grid_step) != 0u || dmax / grid_step > 65535u) {
            man_set_err(err, err_cap, "segment %" PRIu32 " quantized timestamps misaligned or > 65535 buckets", i);
            return -1;
        }
        if (e->count == 0u || e->file_size < GPT2_HEADER_SIZE || e->file_size > (uint64_t)INT64_MAX) {
            man_set_err(err, err_cap, "segment %" PRIu32 " invalid point count or file size", i);
            return -1;
        }
        if (e->count > UINT64_MAX - sum_pts || e->file_size > UINT64_MAX - sum_bytes) {
            man_set_err(err, err_cap, "manifest totals overflow");
            return -1;
        }
        sum_pts += e->count;
        sum_bytes += e->file_size;

        if (i == 0u) {
            if (e->t_data_min_q != t_min_q) {
                man_set_err(err, err_cap, "manifest t_min_q disagrees with segment 0");
                return -1;
            }
        } else {
            const struct manifest_wire_entry *prev = &out->entries[i - 1u];
            if (e->slot_index < prev->slot_index || e->t_data_min_q <= prev->t_data_max_q) {
                man_set_err(err, err_cap, "segments %" PRIu32 " and %" PRIu32 " overlap or are out of time order",
                            i - 1u, i);
                return -1;
            }
        }
        if (i + 1u == seg_count && e->t_data_max_q != t_max_q) {
            man_set_err(err, err_cap, "manifest t_max_q disagrees with last segment");
            return -1;
        }

        const unsigned char *fn = ep + 64;
        size_t nlen = 0u;
        while (nlen < MANIFEST_NAME_MAX && fn[nlen] != 0u)
            nlen++;
        if (nlen == MANIFEST_NAME_MAX) {
            man_set_err(err, err_cap, "segment %" PRIu32 " filename not NUL-terminated", i);
            return -1;
        }
        for (size_t k = nlen; k < MANIFEST_NAME_MAX; k++) {
            if (fn[k] != 0u) {
                man_set_err(err, err_cap, "segment %" PRIu32 " non-zero filename padding", i);
                return -1;
            }
        }
        memcpy(e->filename, fn, nlen + 1u);
        if (!manifest_valid_filename(e->filename)) {
            man_set_err(err, err_cap, "segment %" PRIu32 " unsafe or invalid filename", i);
            return -1;
        }
        for (uint32_t j = 0u; j < i; j++) {
            if (strcmp(out->entries[j].filename, e->filename) == 0) {
                man_set_err(err, err_cap, "duplicate segment filename in manifest");
                return -1;
            }
        }
    }

    if (sum_pts != total_points) {
        man_set_err(err, err_cap, "manifest total_points mismatch vs sum of segments");
        return -1;
    }
    if (sum_bytes != total_bytes) {
        man_set_err(err, err_cap, "manifest total_bytes mismatch vs sum of segments");
        return -1;
    }

    out->generation = generation;
    out->seg_count = seg_count;
    out->grid_step = grid_step;
    out->grid_anchor = grid_anchor;
    out->t_min_q = t_min_q;
    out->t_max_q = t_max_q;
    out->total_bytes = total_bytes;
    out->header = hdr;
    return 0;
}

void manifest_encode_wire(const struct manifest_wire *w, unsigned char *out_buf, size_t *out_len)
{
    size_t entries_bytes = (size_t)w->seg_count * MANIFEST_ENTRY_SIZE;
    memset(out_buf, 0, MANIFEST_HEADER_SIZE + entries_bytes);
    for (uint32_t i = 0u; i < w->seg_count; i++) {
        unsigned char *ep = out_buf + MANIFEST_HEADER_SIZE + (size_t)i * MANIFEST_ENTRY_SIZE;
        const struct manifest_wire_entry *e = &w->entries[i];
        store_le64(ep + 0, (uint64_t)e->slot_index);
        store_le64(ep + 8, (uint64_t)e->t_epoch);
        store_le64(ep + 16, (uint64_t)e->t_data_min_q);
        store_le64(ep + 24, (uint64_t)e->t_data_max_q);
        store_le64(ep + 32, e->count);
        store_le64(ep + 40, e->file_size);
        store_le64(ep + 48, e->fp1);
        store_le64(ep + 56, e->fp2);
        size_t flen = strlen(e->filename);
        if (flen >= MANIFEST_NAME_MAX)
            flen = MANIFEST_NAME_MAX - 1u;
        memcpy(ep + 64, e->filename, flen);
    }
    uint32_t ecrc = (uint32_t)crc32(0u, out_buf + MANIFEST_HEADER_SIZE, (uInt)entries_bytes);

    memcpy(out_buf, MANIFEST_MAGIC, 8);
    store_le32(out_buf + 8, MANIFEST_VERSION);
    store_le32(out_buf + 12, MANIFEST_HEADER_SIZE);
    store_le32(out_buf + 20, 0u);
    store_le64(out_buf + 24, w->generation);
    store_le32(out_buf + 32, w->seg_count);
    store_le32(out_buf + 36, MANIFEST_ENTRY_SIZE);
    store_le32(out_buf + 40, ecrc);
    store_le32(out_buf + 44, w->grid_step);
    store_le64(out_buf + 48, (uint64_t)w->grid_anchor);
    store_le64(out_buf + 56, w->header.count);
    store_le32(out_buf + 64, w->header.min_x);
    store_le32(out_buf + 68, w->header.min_y);
    store_le32(out_buf + 72, w->header.max_x);
    store_le32(out_buf + 76, w->header.max_y);
    store_le32(out_buf + 80, w->header.view_min_x);
    store_le32(out_buf + 84, w->header.view_min_y);
    store_le32(out_buf + 88, w->header.view_max_x);
    store_le32(out_buf + 92, w->header.view_max_y);
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++)
        store_le64(out_buf + 96u + 8u * z, w->header.max_pixel_count[z]);
    store_le64(out_buf + 296, (uint64_t)w->t_min_q);
    store_le64(out_buf + 304, (uint64_t)w->t_max_q);
    store_le64(out_buf + 312, w->total_bytes);
    uint32_t hcrc = (uint32_t)crc32(0u, out_buf, MANIFEST_HEADER_SIZE);
    store_le32(out_buf + 16, hcrc);
    if (out_len != NULL)
        *out_len = MANIFEST_HEADER_SIZE + entries_bytes;
}

/* ---- Cross-Validation & Open / Close ---- */

static int validate_open_segment(const struct manifest_wire *w, uint32_t idx, const struct tilefile *tf, char *err,
                                 size_t err_cap)
{
    const struct manifest_wire_entry *e = &w->entries[idx];
    if (tf->format != TILEFILE_FORMAT_V2 || !tilefile_has_time(tf)) {
        man_set_err(err, err_cap, "segment %s is not a timed v2 .gpt2", e->filename);
        return -1;
    }
    struct gpt2_epoch_slot es;
    if (!tilefile_epoch_slot_info(tf, &es)) {
        man_set_err(err, err_cap, "segment %s missing GPT2_FLAG_EPOCH_SLOT metadata", e->filename);
        return -1;
    }
    int64_t t_ep = 0;
    uint32_t t_step = 0u;
    if (tilefile_time_info(tf, &t_ep, NULL, &t_step, NULL) != 0) {
        man_set_err(err, err_cap, "segment %s missing time parameters", e->filename);
        return -1;
    }
    if (es.grid_anchor != w->grid_anchor || t_step != w->grid_step || es.slot_index != e->slot_index ||
        t_ep != e->t_epoch || es.t_data_min_q != e->t_data_min_q || es.t_data_max_q != e->t_data_max_q) {
        man_set_err(err, err_cap, "segment %s grid/slot/time bounds mismatch vs manifest", e->filename);
        return -1;
    }
    if (tf->header.count != e->count || tf->size != e->file_size) {
        man_set_err(err, err_cap, "segment %s count or file size mismatch vs manifest", e->filename);
        return -1;
    }
    uint64_t fp1 = 0u, fp2 = 0u;
    if (tilefile_header_fingerprint(tf, &fp1, &fp2) != 0 || fp1 != e->fp1 || fp2 != e->fp2) {
        man_set_err(err, err_cap, "segment %s fingerprint mismatch vs manifest", e->filename);
        return -1;
    }
    if (tf->header.min_x < w->header.min_x || tf->header.max_x > w->header.max_x ||
        tf->header.min_y < w->header.min_y || tf->header.max_y > w->header.max_y) {
        man_set_err(err, err_cap, "segment %s spatial bounds exceed manifest bounds", e->filename);
        return -1;
    }
    for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++) {
        if (tf->header.max_pixel_count[z] > w->header.max_pixel_count[z]) {
            man_set_err(err, err_cap, "segment %s max_pixel_count[%u] exceeds manifest", e->filename, z);
            return -1;
        }
    }
    return 0;
}

static int manifest_build_from_wire(const unsigned char *man_buf, size_t man_len, const struct manifest_wire *w,
                                    const int *seg_fds, const uint64_t *seg_sizes,
                                    const struct tilefile_stat_snap *seg_stats, struct blkcache *cache,
                                    struct manifest **out, int *err_errno_out, char *err, size_t err_cap)
{
    *out = NULL;
    uint32_t opened = 0u;
    struct manifest *m = sys_calloc(1, sizeof *m);
    if (m == NULL) {
        if (err_errno_out != NULL)
            *err_errno_out = ENOMEM;
        man_set_err(err, err_cap, "out of memory");
        goto close_fds;
    }
    m->manifest_fd = -1;
    m->manifest_size = (uint32_t)man_len;
    m->segs = sys_calloc(w->seg_count, sizeof *m->segs);
    if (m->segs == NULL) {
        free(m);
        if (err_errno_out != NULL)
            *err_errno_out = ENOMEM;
        man_set_err(err, err_cap, "out of memory");
        goto close_fds;
    }
    m->generation = w->generation;
    m->seg_count = w->seg_count;
    m->grid_step = w->grid_step;
    m->grid_anchor = w->grid_anchor;
    m->t_min_q = w->t_min_q;
    m->t_max_q = w->t_max_q;
    m->total_bytes = w->total_bytes;
    m->header = w->header;
    memcpy(m->open_hdr, man_buf, MANIFEST_HEADER_SIZE);

    for (uint32_t i = 0u; i < w->seg_count; i++) {
        const struct manifest_wire_entry *e = &w->entries[i];
        struct manifest_seg *s = &m->segs[i];
        s->slot_index = e->slot_index;
        s->t_epoch = e->t_epoch;
        s->t_data_min_q = e->t_data_min_q;
        s->t_data_max_q = e->t_data_max_q;
        s->count = e->count;
        s->file_size = e->file_size;
        s->fp1 = e->fp1;
        s->fp2 = e->fp2;
        memcpy(s->filename, e->filename, sizeof s->filename);

        if (seg_sizes[i] != e->file_size) {
            if (err_errno_out != NULL)
                *err_errno_out = EAGAIN;
            man_set_err(err, err_cap, "segment %s size %" PRIu64 " != manifest %" PRIu64, e->filename, seg_sizes[i],
                        e->file_size);
            goto fail;
        }
        enum tilefile_status st =
            tilefile_open_v2_fd(seg_fds[i], seg_sizes[i], seg_stats != NULL ? &seg_stats[i] : NULL, &s->tf);
        if (st != TILEFILE_OK) {
            if (err_errno_out != NULL) {
                if (st == TILEFILE_NO_MEMORY)
                    *err_errno_out = ENOMEM;
                else if (st == TILEFILE_OPEN_ERROR)
                    *err_errno_out = EIO;
                else
                    *err_errno_out = EAGAIN;
            }
            man_set_err(err, err_cap, "segment %s failed to open as valid v2 .gpt2", e->filename);
            goto fail;
        }
        opened = i + 1u; /* tilefile_close() now owns seg_fds[0..opened-1] */
        if (validate_open_segment(w, i, &s->tf, err, err_cap) != 0) {
            if (err_errno_out != NULL)
                *err_errno_out = EAGAIN;
            goto fail;
        }
    }

    man_compute_fp(m->open_hdr, m->segs, m->seg_count, &m->fp1, &m->fp2);
    if (cache != NULL)
        manifest_set_cache(m, cache);
    *out = m;
    return 0;

fail:
    for (uint32_t i = opened; i < w->seg_count; i++) {
        if (seg_fds[i] >= 0)
            sys_close(seg_fds[i]);
    }
    m->seg_count = opened;
    manifest_close(m);
    return -1;

close_fds:
    for (uint32_t i = 0u; i < w->seg_count; i++) {
        if (seg_fds[i] >= 0)
            sys_close(seg_fds[i]);
    }
    return -1;
}

int manifest_open_handles(const unsigned char *man_buf, size_t man_len, const int *seg_fds, const uint64_t *seg_sizes,
                          uint32_t seg_count, struct blkcache *cache, struct manifest **out, char *err, size_t err_cap)
{
    if (out != NULL)
        *out = NULL;
    if (err != NULL && err_cap > 0u)
        err[0] = '\0';
    struct manifest_wire w;
    int parse_ok = (seg_fds != NULL && seg_sizes != NULL && out != NULL &&
                    manifest_parse_buf(man_buf, man_len, &w, err, err_cap) == 0);
    if (!parse_ok || seg_count != w.seg_count) {
        if (seg_fds != NULL) {
            for (uint32_t i = 0u; i < seg_count; i++) {
                if (seg_fds[i] >= 0)
                    sys_close(seg_fds[i]);
            }
        }
        if (parse_ok)
            man_set_err(err, err_cap, "segment handle count (%u) != manifest seg_count (%u)", seg_count, w.seg_count);
        else if (err != NULL && err_cap > 0u && err[0] == '\0')
            man_set_err(err, err_cap, "invalid manifest handle arguments");
        return -1;
    }
    return manifest_build_from_wire(man_buf, man_len, &w, seg_fds, seg_sizes, NULL, cache, out, NULL, err, err_cap);
}

void manifest_close(struct manifest *m)
{
    if (m == NULL)
        return;
    if (m->segs != NULL) {
        for (uint32_t i = 0u; i < m->seg_count; i++)
            tilefile_close(&m->segs[i].tf);
        free(m->segs);
    }
    if (m->manifest_fd >= 0)
        sys_close(m->manifest_fd);
    free(m);
}

void manifest_set_cache(struct manifest *m, struct blkcache *cache)
{
    if (m == NULL || m->segs == NULL)
        return;
    for (uint32_t i = 0u; i < m->seg_count; i++)
        tilefile_set_cache(&m->segs[i].tf, cache);
}

void manifest_set_bypass_cache(const struct manifest *m, int bypass)
{
    if (m == NULL || m->segs == NULL)
        return;
    for (uint32_t i = 0u; i < m->seg_count; i++)
        tilefile_set_bypass_cache(&m->segs[i].tf, bypass);
}

void manifest_rotate_cache_epoch(const struct manifest *m, uint64_t prev_ids_out[MANIFEST_MAX_SEGMENTS],
                                 uint32_t *n_out)
{
    if (n_out != NULL)
        *n_out = 0u;
    if (m == NULL || m->segs == NULL)
        return;
    for (uint32_t i = 0u; i < m->seg_count; i++) {
        uint64_t prev = tilefile_rotate_cache_epoch(&m->segs[i].tf);
        if (prev_ids_out != NULL)
            prev_ids_out[i] = prev;
    }
    if (n_out != NULL)
        *n_out = m->seg_count;
}

void manifest_purge_cache_ids(const struct manifest *m, const uint64_t *ids, uint32_t n)
{
    if (m == NULL || m->segs == NULL || m->seg_count == 0u || ids == NULL)
        return;
    for (uint32_t i = 0u; i < n; i++) {
        if (ids[i] != 0u)
            tilefile_purge_cache_id(&m->segs[0].tf, ids[i]);
    }
}

int manifest_time_info(const struct manifest *m, int64_t *time_min, int64_t *time_max, uint32_t *time_step,
                       uint32_t *time_bits)
{
    if (m == NULL || m->seg_count == 0u || m->grid_step == 0u)
        return -1;
    uint64_t span_b = ((uint64_t)m->t_max_q - (uint64_t)m->t_min_q) / m->grid_step;
    if (time_min != NULL)
        *time_min = m->t_min_q;
    if (time_max != NULL)
        *time_max = m->t_max_q;
    if (time_step != NULL)
        *time_step = m->grid_step;
    if (time_bits != NULL)
        *time_bits = bit_width_u64(span_b);
    return 0;
}

#ifndef GPSTILES_WASM
static void man_stat_to_snap(const struct stat *st, struct tilefile_stat_snap *out)
{
    memset(out, 0, sizeof *out);
    out->dev = (uint64_t)st->st_dev;
    out->ino = (uint64_t)st->st_ino;
    out->size = st->st_size >= 0 ? (uint64_t)st->st_size : 0u;
#ifdef __APPLE__
    out->mtime_sec = (int64_t)st->st_mtimespec.tv_sec;
    out->mtime_nsec = (int64_t)st->st_mtimespec.tv_nsec;
    out->ctime_sec = (int64_t)st->st_ctimespec.tv_sec;
    out->ctime_nsec = (int64_t)st->st_ctimespec.tv_nsec;
#else
    out->mtime_sec = (int64_t)st->st_mtim.tv_sec;
    out->mtime_nsec = (int64_t)st->st_mtim.tv_nsec;
    out->ctime_sec = (int64_t)st->st_ctim.tv_sec;
    out->ctime_nsec = (int64_t)st->st_ctim.tv_nsec;
#endif
    out->valid = 1;
}

static int man_pread_exact(int fd, unsigned char *dst, size_t len, uint64_t off)
{
    size_t done = 0u;
    while (done < len) {
        ssize_t r = sys_pread(fd, dst + done, len - done, (off_t)(off + done));
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return -1;
        done += (size_t)r;
    }
    return 0;
}

static int man_openat_reg(int dir_fd, const char *name, struct stat *st_out, char *err, size_t err_cap)
{
    int fd;
    do {
        fd = openat(dir_fd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        int e = errno;
        man_set_err(err, err_cap, "%s: %s", name, strerror(e));
        errno = e;
        return -1;
    }
    if (fstat(fd, st_out) != 0) {
        int e = errno;
        close(fd);
        man_set_err(err, err_cap, "%s: fstat failed (%s)", name, strerror(e));
        errno = e;
        return -1;
    }
    if (!S_ISREG(st_out->st_mode) || st_out->st_size < 0) {
        close(fd);
        man_set_err(err, err_cap, "%s: not a regular file", name);
        errno = EINVAL;
        return -1;
    }
    return fd;
}

int manifest_open_at_stat(int dir_fd, const char *base_name, struct blkcache *cache, struct manifest **out,
                          struct tilefile_stat_snap *seen_stat_out, int *err_errno_out, char *err, size_t err_cap)
{
    if (out != NULL)
        *out = NULL;
    if (seen_stat_out != NULL)
        memset(seen_stat_out, 0, sizeof *seen_stat_out);
    if (err_errno_out != NULL)
        *err_errno_out = 0;
    if (dir_fd < 0 || base_name == NULL || out == NULL) {
        man_set_err(err, err_cap, "invalid manifest path");
        return -1;
    }
    struct stat mst;
    errno = 0;
    int mfd = man_openat_reg(dir_fd, base_name, &mst, err, err_cap);
    if (mfd < 0) {
        if (err_errno_out != NULL)
            *err_errno_out = errno != 0 ? errno : EIO;
        return -1;
    }
    if (seen_stat_out != NULL)
        man_stat_to_snap(&mst, seen_stat_out);
    if ((uint64_t)mst.st_size < MANIFEST_HEADER_SIZE + MANIFEST_ENTRY_SIZE ||
        (uint64_t)mst.st_size > MANIFEST_MAX_FILE_SIZE) {
        close(mfd);
        man_set_err(err, err_cap, "manifest size %lld outside valid bounds", (long long)mst.st_size);
        return -1;
    }
    size_t mlen = (size_t)mst.st_size;
    unsigned char *mbuf = sys_malloc(mlen);
    if (mbuf == NULL) {
        if (err_errno_out != NULL)
            *err_errno_out = ENOMEM;
        close(mfd);
        man_set_err(err, err_cap, "out of memory");
        return -1;
    }
    if (man_pread_exact(mfd, mbuf, mlen, 0u) != 0) {
        if (err_errno_out != NULL)
            *err_errno_out = errno != 0 ? errno : EIO;
        free(mbuf);
        close(mfd);
        man_set_err(err, err_cap, "failed reading manifest bytes");
        return -1;
    }
    struct manifest_wire w;
    if (manifest_parse_buf(mbuf, mlen, &w, err, err_cap) != 0) {
        free(mbuf);
        close(mfd);
        return -1;
    }

    int seg_fds[MANIFEST_MAX_SEGMENTS];
    uint64_t seg_sizes[MANIFEST_MAX_SEGMENTS];
    struct tilefile_stat_snap seg_stats[MANIFEST_MAX_SEGMENTS];
    for (uint32_t i = 0u; i < MANIFEST_MAX_SEGMENTS; i++)
        seg_fds[i] = -1;

    for (uint32_t i = 0u; i < w.seg_count; i++) {
        struct stat sst;
        errno = 0;
        int sfd = man_openat_reg(dir_fd, w.entries[i].filename, &sst, err, err_cap);
        if (sfd < 0) {
            int se = errno != 0 ? errno : EIO;
            if (err_errno_out != NULL)
                *err_errno_out = se;
            for (uint32_t j = 0u; j < i; j++)
                close(seg_fds[j]);
            free(mbuf);
            close(mfd);
            return -1;
        }
        seg_fds[i] = sfd;
        seg_sizes[i] = (uint64_t)sst.st_size;
        man_stat_to_snap(&sst, &seg_stats[i]);
    }

    struct manifest *m = NULL;
    int rc = manifest_build_from_wire(mbuf, mlen, &w, seg_fds, seg_sizes, seg_stats, cache, &m, err_errno_out, err,
                                      err_cap);
    free(mbuf);
    if (rc != 0) {
        close(mfd);
        return -1;
    }
    m->manifest_fd = mfd;
    man_stat_to_snap(&mst, &m->manifest_stat);
    *out = m;
    return 0;
}

int manifest_open_at(int dir_fd, const char *base_name, struct blkcache *cache, struct manifest **out, char *err,
                     size_t err_cap)
{
    return manifest_open_at_stat(dir_fd, base_name, cache, out, NULL, NULL, err, err_cap);
}

static int split_dir_base(const char *path, int *dir_fd_out, const char **base_out, char *err, size_t err_cap)
{
    *dir_fd_out = -1;
    *base_out = NULL;
    if (path == NULL || path[0] == '\0') {
        man_set_err(err, err_cap, "empty path");
        return -1;
    }
    const char *slash = strrchr(path, '/');
    const char *base = slash != NULL ? slash + 1 : path;
    if (base[0] == '\0' || strcmp(base, ".") == 0 || strcmp(base, "..") == 0) {
        man_set_err(err, err_cap, "path names a folder, not a file");
        return -1;
    }
    char *dir = NULL;
    if (slash == NULL) {
        dir = sys_strdup(".");
    } else {
        size_t dlen = slash == path ? 1u : (size_t)(slash - path);
        dir = sys_malloc(dlen + 1u);
        if (dir != NULL) {
            memcpy(dir, path, dlen);
            dir[dlen] = '\0';
        }
    }
    if (dir == NULL) {
        man_set_err(err, err_cap, "out of memory");
        return -1;
    }
    int dfd;
    do {
        dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    } while (dfd < 0 && errno == EINTR);
    int e = errno;
    free(dir);
    if (dfd < 0) {
        man_set_err(err, err_cap, "can't open directory (%s)", strerror(e));
        return -1;
    }
    *dir_fd_out = dfd;
    *base_out = base;
    return 0;
}

int manifest_open(const char *path, struct blkcache *cache, struct manifest **out, char *err, size_t err_cap)
{
    int dfd = -1;
    const char *base = NULL;
    if (split_dir_base(path, &dfd, &base, err, err_cap) != 0)
        return -1;
    int rc = manifest_open_at(dfd, base, cache, out, err, err_cap);
    close(dfd);
    return rc;
}

enum tilefile_stat_cmp manifest_check_stat_all(const struct manifest *m, struct tilefile_stat_snap *man_stat,
                                               struct tilefile_stat_snap *seg_stats)
{
    if (m == NULL || m->segs == NULL)
        return TILEFILE_STAT_MUTATED;
    enum tilefile_stat_cmp worst = TILEFILE_STAT_UNCHANGED;
    if (m->manifest_fd >= 0 && man_stat != NULL && man_stat->valid) {
        struct stat st;
        if (fstat(m->manifest_fd, &st) != 0)
            return TILEFILE_STAT_MUTATED;
        struct tilefile_stat_snap cur;
        man_stat_to_snap(&st, &cur);
        enum tilefile_stat_cmp cmp = tilefile_stat_compare(man_stat, &cur);
        if (cmp == TILEFILE_STAT_MUTATED)
            return TILEFILE_STAT_MUTATED;
        if (cmp == TILEFILE_STAT_CTIME_ONLY) {
            *man_stat = cur;
            worst = TILEFILE_STAT_CTIME_ONLY;
        }
    }
    for (uint32_t i = 0u; i < m->seg_count; i++) {
        struct tilefile_stat_snap cur;
        const struct tilefile_stat_snap *base = seg_stats != NULL ? &seg_stats[i] : &m->segs[i].tf.open_stat;
        enum tilefile_stat_cmp cmp = tilefile_check_stat_against(&m->segs[i].tf, base, &cur);
        if (cmp == TILEFILE_STAT_MUTATED)
            return TILEFILE_STAT_MUTATED;
        if (cmp == TILEFILE_STAT_CTIME_ONLY) {
            if (seg_stats != NULL)
                seg_stats[i] = cur;
            worst = TILEFILE_STAT_CTIME_ONLY;
        }
    }
    return worst;
}

int manifest_verify_open_headers(const struct manifest *m)
{
    if (m == NULL || m->segs == NULL)
        return -1;
    if (m->manifest_fd >= 0) {
        uint32_t mlen = m->manifest_size;
        if (mlen < MANIFEST_HEADER_SIZE + MANIFEST_ENTRY_SIZE || mlen > MANIFEST_MAX_FILE_SIZE)
            return -1;
        unsigned char cur[MANIFEST_MAX_FILE_SIZE];
        if (man_pread_exact(m->manifest_fd, cur, mlen, 0u) != 0 ||
            memcmp(cur, m->open_hdr, MANIFEST_HEADER_SIZE) != 0) {
            tilefile_record_error("manifest", "manifest header modified on disk", 0u, 1, 0);
            return -1;
        }
        uint32_t want_ecrc = load_le32(m->open_hdr + 40);
        uint32_t got_ecrc = (uint32_t)crc32(0u, cur + MANIFEST_HEADER_SIZE, (uInt)(mlen - MANIFEST_HEADER_SIZE));
        if (got_ecrc != want_ecrc) {
            tilefile_record_error("manifest", "manifest entries modified on disk", 0u, 1, 0);
            return -1;
        }
    }
    for (uint32_t i = 0u; i < m->seg_count; i++) {
        if (tilefile_verify_open_header(&m->segs[i].tf) != 0)
            return -1;
    }
    return 0;
}
#endif /* !GPSTILES_WASM */

/* ---- Query Engine: Tiles, Counts, Histograms, Hotspots ---- */

static int seg_overlaps_time(const struct manifest_seg *s, int has_time, int64_t t0, int64_t t1)
{
    if (!has_time)
        return 1;
    return !(s->t_data_max_q < t0 || s->t_data_min_q > t1);
}

static int manifest_tile_counts_core(const struct manifest *m, unsigned zoom, uint32_t x, uint32_t y, int has_time,
                                     int64_t t0, int64_t t1, uint64_t counts[256 * 256], uint64_t *points_out)
{
    if (m == NULL || counts == NULL || points_out == NULL || zoom > GEO_MAX_ZOOM ||
        ((uint64_t)x >> zoom) != 0u || ((uint64_t)y >> zoom) != 0u || (has_time && t0 > t1))
        return -1;
    memset(counts, 0, 256u * 256u * sizeof *counts);
    *points_out = 0u;

    uint32_t active[MANIFEST_MAX_SEGMENTS];
    uint32_t na = 0u;
    for (uint32_t i = 0u; i < m->seg_count; i++) {
        if (seg_overlaps_time(&m->segs[i], has_time, t0, t1))
            active[na++] = i;
    }
    if (na == 0u)
        return 0;

    uint64_t *tmp = NULL;
    if (na > 1u) {
        tmp = sys_malloc(256u * 256u * sizeof *tmp);
        if (tmp == NULL)
            return -2;
    }
    uint64_t total = 0u;
    int rc = 0;
    for (uint32_t k = 0u; k < na; k++) {
        const struct tilefile *tf = &m->segs[active[k]].tf;
        uint64_t *dst = (k == 0u) ? counts : tmp;
        uint64_t pts = 0u;
        rc = has_time ? tilefile_tile_counts_time(tf, zoom, x, y, t0, t1, dst, &pts)
                      : tilefile_tile_counts_v2(tf, zoom, x, y, dst, &pts);
        if (rc != 0)
            break;
        total += pts;
        if (k > 0u && pts > 0u) {
            for (size_t p = 0u; p < 256u * 256u; p++)
                counts[p] += tmp[p];
        }
    }
    free(tmp);
    if (rc != 0) {
        memset(counts, 0, 256u * 256u * sizeof *counts);
        return rc;
    }
    *points_out = total;
    return 0;
}

int manifest_tile_counts(const struct manifest *m, unsigned zoom, uint32_t x, uint32_t y, uint64_t counts[256 * 256],
                         uint64_t *points_out)
{
    return manifest_tile_counts_core(m, zoom, x, y, 0, 0, 0, counts, points_out);
}

int manifest_tile_counts_time(const struct manifest *m, unsigned zoom, uint32_t x, uint32_t y, int64_t t0, int64_t t1,
                              uint64_t counts[256 * 256], uint64_t *points_out)
{
    return manifest_tile_counts_core(m, zoom, x, y, 1, t0, t1, counts, points_out);
}

int manifest_count_tile_time(const struct manifest *m, unsigned zoom, uint32_t x, uint32_t y, int has_time, int64_t t0,
                             int64_t t1, uint64_t *count_out)
{
    if (m == NULL || count_out == NULL || zoom > GEO_MAX_ZOOM || ((uint64_t)x >> zoom) != 0u ||
        ((uint64_t)y >> zoom) != 0u || (has_time && t0 > t1))
        return -1;
    uint64_t total = 0u;
    for (uint32_t i = 0u; i < m->seg_count; i++) {
        if (!seg_overlaps_time(&m->segs[i], has_time, t0, t1))
            continue;
        uint64_t pts = 0u;
        int rc = 0;
        if (has_time) {
            rc = tilefile_count_tile_time(&m->segs[i].tf, zoom, x, y, t0, t1, &pts);
        } else {
            uint64_t first = 0u, end = 0u;
            rc = tilefile_find_tile(&m->segs[i].tf, zoom, x, y, &first, &end);
            pts = end - first;
        }
        if (rc != 0)
            return rc;
        total += pts;
    }
    *count_out = total;
    return 0;
}

int manifest_area_count(const struct manifest *m, const struct area_box *box, int has_time, int64_t t0, int64_t t1,
                        uint64_t *count_out)
{
    if (m == NULL || box == NULL || count_out == NULL || (has_time && t0 > t1))
        return AREA_DATA_ERROR;
    uint64_t total = 0u;
    for (uint32_t i = 0u; i < m->seg_count; i++) {
        if (!seg_overlaps_time(&m->segs[i], has_time, t0, t1))
            continue;
        uint64_t pts = 0u;
        int rc = has_time ? area_count_checked_time(&m->segs[i].tf, box, t0, t1, &pts, NULL)
                          : area_count_checked(&m->segs[i].tf, box, &pts, NULL);
        if (rc != AREA_OK)
            return rc;
        total += pts;
    }
    *count_out = total;
    return AREA_OK;
}

/* Prepares global power-of-two histogram bins spanning seg[0].t_epoch .. seg[K-1].t_data_max_q. */
static int manifest_hist_prep(const struct manifest *m, uint32_t req_bins, struct area_histogram *res,
                              uint32_t *g_shift_out, int64_t *g_min_slot_out)
{
    if (m == NULL || m->seg_count == 0u || res == NULL || g_shift_out == NULL || g_min_slot_out == NULL)
        return AREA_DATA_ERROR;
    uint32_t req_levels = 0u;
    if (req_bins == 64u)
        req_levels = 6u;
    else if (req_bins == 128u)
        req_levels = 7u;
    else if (req_bins == 256u)
        req_levels = 8u;
    else
        return AREA_BAD_POLY;

    int64_t min_slot = m->segs[0].slot_index;
    const struct manifest_seg *last = &m->segs[m->seg_count - 1u];
    uint64_t slot_delta_last = (uint64_t)(last->slot_index - min_slot);
    if (slot_delta_last > (UINT64_MAX >> 16))
        return AREA_DATA_ERROR;
    uint64_t last_bkt = ((uint64_t)last->t_data_max_q - (uint64_t)last->t_epoch) / m->grid_step;
    uint64_t g_max_bkt = (slot_delta_last << 16) + last_bkt;
    uint32_t g_bits = bit_width_u64(g_max_bkt);
    uint32_t g_shift = g_bits > req_levels ? g_bits - req_levels : 0u;
    uint64_t bin_buckets = UINT64_C(1) << g_shift;
    uint64_t active64 = (g_max_bkt >> g_shift) + 1u;
    if (active64 == 0u || active64 > AREA_HIST_MAX_BINS)
        return AREA_DATA_ERROR;
    if (bin_buckets > UINT64_MAX / m->grid_step)
        return AREA_DATA_ERROR;

    memset(res, 0, sizeof *res);
    res->requested_bins = req_bins;
    res->bins = req_bins;
    res->active_bins = (uint32_t)active64;
    res->t_epoch = m->segs[0].t_epoch;
    res->t_step = m->grid_step;
    res->t_max = last->t_data_max_q;
    res->max_bucket = g_max_bkt;
    res->bin_buckets = bin_buckets;
    res->bin_seconds = bin_buckets * (uint64_t)m->grid_step;
    *g_shift_out = g_shift;
    *g_min_slot_out = min_slot;
    return AREA_OK;
}

int manifest_area_histogram(const struct manifest *m, const struct area_box *box, uint32_t req_bins,
                            struct area_histogram *out)
{
    if (out != NULL)
        memset(out, 0, sizeof *out);
    if (m == NULL || box == NULL || out == NULL)
        return AREA_DATA_ERROR;
    struct area_histogram res;
    uint32_t g_shift = 0u;
    int64_t min_slot = 0;
    int prc = manifest_hist_prep(m, req_bins, &res, &g_shift, &min_slot);
    if (prc != AREA_OK)
        return prc;

    uint64_t total = 0u;
    for (uint32_t i = 0u; i < m->seg_count; i++) {
        const struct manifest_seg *s = &m->segs[i];
        uint64_t sdelta = (uint64_t)(s->slot_index - min_slot);
        if (g_shift >= 16u) {
            uint64_t bidx = sdelta >> (g_shift - 16u);
            if (bidx >= res.active_bins)
                return AREA_DATA_ERROR;
            uint64_t c = 0u;
            int rc = area_count_checked(&s->tf, box, &c, NULL);
            if (rc != AREA_OK)
                return rc;
            res.counts[bidx] += c;
            total += c;
        } else {
            uint64_t base = sdelta << (16u - g_shift);
            if (base >= res.active_bins)
                return AREA_DATA_ERROR;
            uint64_t seg_tot = 0u;
            int rc = area_histogram_shift_checked(&s->tf, box, g_shift, res.counts + base,
                                                  (size_t)(res.active_bins - base), &seg_tot);
            if (rc != AREA_OK)
                return rc;
            total += seg_tot;
        }
    }
    res.total = total;
    *out = res;
    return AREA_OK;
}

static int hotspot_man_tile_cb(void *ctx, unsigned z, uint32_t tx, uint32_t ty, int has_time, int64_t t0, int64_t t1,
                               uint64_t counts[256 * 256])
{
    const struct manifest *m = (const struct manifest *)ctx;
    uint64_t pts = 0u;
    int rc = manifest_tile_counts_core(m, z, tx, ty, has_time, t0, t1, counts, &pts);
    return rc == 0 ? AREA_OK : rc == -2 ? AREA_NO_MEMORY : rc == -4 ? AREA_IO_ERROR : AREA_DATA_ERROR;
}

static int hotspot_man_box_cb(void *ctx, const struct area_box *box, int has_time, int64_t t0, int64_t t1,
                              uint64_t *count_out)
{
    return manifest_area_count((const struct manifest *)ctx, box, has_time, t0, t1, count_out);
}

int manifest_area_hotspots(const struct manifest *m, const struct area_box *box, int has_time, int64_t t0, int64_t t1,
                           int has_diff, int64_t t0b, int64_t t1b, uint32_t max_k, struct area_hotspots_result *out)
{
    if (m == NULL) {
        if (out != NULL)
            memset(out, 0, sizeof *out);
        return AREA_DATA_ERROR;
    }
    struct area_hotspot_ops ops = {
        .tile_counts = hotspot_man_tile_cb,
        .box_count = hotspot_man_box_cb,
        .ctx = (void *)(uintptr_t)m,
    };
    return area_hotspots_with_ops(m->header.count, 1, box, has_time, t0, t1, has_diff, t0b, t1b, max_k, &ops, out);
}

/* ---- Streaming Global-Order K-Way Bbox Export ---- */

struct box_frame {
    uint64_t start;
    uint64_t first;
    uint64_t end;
    uint64_t lo;
    uint32_t sx, sy;
    uint8_t level;
    uint8_t next_k;
    uint8_t lo_k;
};

struct box_pt {
    uint64_t code;
    int64_t ts_sec;
};

struct seg_box_iter {
    const struct manifest_seg *seg;
    const struct area_box *box;
    struct gpt2_cursor *cur;
    struct wm_cursor *wcur;
    struct wm_time_filter flt;
    struct box_frame stk[34];
    int sp;
    uint64_t sl_pos, sl_end;
    int sl_inside;
    struct box_pt buf[MAN_ITER_BUF];
    size_t head, len;
    int eof;
    enum area_points_status err;
};

static enum area_points_status map_gpt2_pts_err(enum gpt2_err_code c)
{
    return c == GPT2_E_NOMEM ? AREA_POINTS_NO_MEMORY : c == GPT2_E_IO ? AREA_POINTS_IO_ERROR : AREA_POINTS_DATA_ERROR;
}

static enum area_points_status map_wm_pts_err(enum wm_err c)
{
    return c == WM_E_NOMEM ? AREA_POINTS_NO_MEMORY : c == WM_E_IO ? AREA_POINTS_IO_ERROR : AREA_POINTS_DATA_ERROR;
}

struct box_scan_fill {
    struct seg_box_iter *it;
    const uint16_t *bkts;
    uint64_t base_pos;
    uint64_t cur_pos;
};

static int box_scan_fill_cb(const uint64_t *keys, size_t n, void *uctx)
{
    struct box_scan_fill *sf = uctx;
    struct seg_box_iter *it = sf->it;
    const struct area_box *b = it->box;
    int64_t ep = it->seg->t_epoch;
    uint64_t step = (uint64_t)wm_get_params(tilefile_wm(&it->seg->tf))->t_step;
    for (size_t i = 0u; i < n; i++) {
        uint16_t bkt = sf->bkts[sf->cur_pos - sf->base_pos];
        sf->cur_pos++;
        if (it->flt.active && (bkt < it->flt.lo || bkt > it->flt.hi))
            continue;
        uint32_t x = 0u, y = 0u;
        geo_split(keys[i], &x, &y);
        if (!it->sl_inside && (x < b->x0 || x > b->x1 || y < b->y0 || y > b->y1))
            continue;
        it->buf[it->len++] = (struct box_pt){
            .code = keys[i],
            .ts_sec = (int64_t)((uint64_t)ep + (uint64_t)bkt * step),
        };
    }
    return 0;
}

static MAN_NOINLINE int seg_box_iter_refill(struct seg_box_iter *it)
{
    it->head = 0u;
    it->len = 0u;
    uint16_t bkts[MAN_ITER_BUF];
    const struct area_box *b = it->box;

    while (it->len == 0u) {
        if (it->sl_pos < it->sl_end) {
            uint64_t rem = it->sl_end - it->sl_pos;
            uint64_t take = rem > MAN_ITER_BUF ? MAN_ITER_BUF : rem;
            if (it->flt.active && take >= 64u) {
                uint64_t sub = 0u;
                if (wm_range_count(it->wcur, it->sl_pos, it->sl_pos + take, it->flt.lo, it->flt.hi, &sub) != 0) {
                    it->err = map_wm_pts_err(wm_cursor_error(it->wcur));
                    return -1;
                }
                if (sub == 0u) {
                    it->sl_pos += take;
                    continue;
                }
            }
            if (wm_extract(it->wcur, it->sl_pos, it->sl_pos + take, bkts) != 0) {
                it->err = map_wm_pts_err(wm_cursor_error(it->wcur));
                return -1;
            }
            struct box_scan_fill sf = {.it = it, .bkts = bkts, .base_pos = it->sl_pos, .cur_pos = it->sl_pos};
            if (gpt2_scan(it->cur, it->sl_pos, it->sl_pos + take, box_scan_fill_cb, &sf) < 0) {
                it->err = map_gpt2_pts_err(gpt2_cursor_error(it->cur)->code);
                return -1;
            }
            if (sf.cur_pos != it->sl_pos + take) {
                it->err = AREA_POINTS_DATA_ERROR;
                return -1;
            }
            it->sl_pos += take;
            continue;
        }
        if (it->sp <= 0) {
            it->eof = 1;
            return 0;
        }
        struct box_frame *f = &it->stk[it->sp - 1];
        if (f->next_k == 0u) {
            uint32_t span = (uint32_t)((UINT64_C(1) << (32u - f->level)) - 1u);
            uint32_t ex = f->sx + span, ey = f->sy + span;
            if (f->first == f->end || ex < b->x0 || f->sx > b->x1 || ey < b->y0 || f->sy > b->y1) {
                it->sp--;
                continue;
            }
            int inside = (f->sx >= b->x0 && ex <= b->x1 && f->sy >= b->y0 && ey <= b->y1);
            if (it->flt.active && (inside || f->end - f->first > MAN_SCAN_LIMIT)) {
                uint64_t sub = 0u;
                if (wm_range_count(it->wcur, f->first, f->end, it->flt.lo, it->flt.hi, &sub) != 0) {
                    it->err = map_wm_pts_err(wm_cursor_error(it->wcur));
                    return -1;
                }
                if (sub == 0u) {
                    it->sp--;
                    continue;
                }
            }
            if (inside || f->level >= 32u || f->end - f->first <= MAN_SCAN_LIMIT) {
                it->sl_pos = f->first;
                it->sl_end = f->end;
                it->sl_inside = inside;
                it->sp--;
                continue;
            }
        }
        int pushed = 0;
        while (f->next_k < 4u && f->lo < f->end) {
            unsigned k = f->next_k++;
            uint32_t half = UINT32_C(1) << (31u - f->level);
            uint64_t quarter = UINT64_C(1) << (2u * (31u - f->level));
            uint32_t cx = f->sx + ((k & 1u) ? half : 0u);
            uint32_t cy = f->sy + ((k & 2u) ? half : 0u);
            uint32_t cex = cx + (half - 1u), cey = cy + (half - 1u);
            if (cex < b->x0 || cx > b->x1 || cey < b->y0 || cy > b->y1)
                continue;
            uint64_t c_start = f->start + (uint64_t)k * quarter;
            uint64_t c_first = f->lo;
            if (f->lo_k != k) {
                if (gpt2_lower_bound(it->cur, f->lo, f->end, c_start, &c_first, NULL) != 0) {
                    it->err = map_gpt2_pts_err(gpt2_cursor_error(it->cur)->code);
                    return -1;
                }
            }
            uint64_t c_end = f->end;
            if (k < 3u && c_first < f->end) {
                if (gpt2_lower_bound(it->cur, c_first, f->end, c_start + quarter, &c_end, NULL) != 0) {
                    it->err = map_gpt2_pts_err(gpt2_cursor_error(it->cur)->code);
                    return -1;
                }
            }
            f->lo = c_end;
            f->lo_k = (uint8_t)(k + 1u);
            if (c_first < c_end) {
                it->stk[it->sp++] = (struct box_frame){
                    .start = c_start,
                    .first = c_first,
                    .end = c_end,
                    .lo = c_first,
                    .sx = cx,
                    .sy = cy,
                    .level = (uint8_t)(f->level + 1u),
                    .next_k = 0u,
                    .lo_k = 0u,
                };
                pushed = 1;
                break;
            }
        }
        if (!pushed)
            it->sp--;
    }
    return 0;
}

static int box_pt_lt(struct box_pt a, struct box_pt b)
{
    return a.code < b.code || (a.code == b.code && a.ts_sec < b.ts_sec);
}

static void box_heap_sift(size_t *heap, size_t n, const struct seg_box_iter *its, size_t i)
{
    for (;;) {
        size_t sm = i, l = 2u * i + 1u, r = l + 1u;
        if (l < n && box_pt_lt(its[heap[l]].buf[its[heap[l]].head], its[heap[sm]].buf[its[heap[sm]].head]))
            sm = l;
        if (r < n && box_pt_lt(its[heap[r]].buf[its[heap[r]].head], its[heap[sm]].buf[its[heap[sm]].head]))
            sm = r;
        if (sm == i)
            return;
        size_t t = heap[i];
        heap[i] = heap[sm];
        heap[sm] = t;
        i = sm;
    }
}

enum area_points_status manifest_area_points_export(const struct manifest *m, const struct area_box *box, int has_time,
                                                    int64_t t0, int64_t t1, uint64_t limit,
                                                    int (*emit)(uint32_t x, uint32_t y, int64_t ts_sec, void *ctx),
                                                    void *ctx, uint64_t *emitted_out)
{
    if (emitted_out != NULL)
        *emitted_out = 0u;
    if (m == NULL || box == NULL || emit == NULL || (has_time && t0 > t1))
        return AREA_POINTS_DATA_ERROR;
    if (limit == 0u || m->seg_count == 0u)
        return AREA_POINTS_OK;

    struct seg_box_iter *its = sys_calloc(m->seg_count, sizeof *its);
    size_t heap[MANIFEST_MAX_SEGMENTS];
    if (its == NULL)
        return AREA_POINTS_NO_MEMORY;

    size_t hn = 0u;
    enum area_points_status st = AREA_POINTS_OK;
    for (uint32_t i = 0u; i < m->seg_count; i++) {
        if (!seg_overlaps_time(&m->segs[i], has_time, t0, t1))
            continue;
        struct seg_box_iter *it = &its[i];
        it->seg = &m->segs[i];
        it->box = box;
        const struct wm_index *wm = tilefile_wm(&it->seg->tf);
        if (has_time) {
            if (wm_make_filter(wm_get_params(wm), t0, t1, &it->flt) != 0) {
                st = AREA_POINTS_DATA_ERROR;
                goto cleanup;
            }
            if (it->flt.empty)
                continue;
        }
        it->cur = gpt2_cursor_new(it->seg->tf.v2);
        it->wcur = wm_cursor_new(wm);
        if (it->cur == NULL || it->wcur == NULL) {
            st = AREA_POINTS_NO_MEMORY;
            goto cleanup;
        }
        it->stk[0] = (struct box_frame){
            .start = 0u, .first = 0u, .end = it->seg->tf.header.count, .lo = 0u, .sx = 0u, .sy = 0u, .level = 0u};
        it->sp = 1;
        if (seg_box_iter_refill(it) != 0) {
            st = it->err;
            goto cleanup;
        }
        if (!it->eof)
            heap[hn++] = i;
    }
    for (size_t i = hn / 2u; i-- > 0u;)
        box_heap_sift(heap, hn, its, i);

    uint64_t emitted = 0u;
    while (hn > 0u && emitted < limit) {
        size_t idx = heap[0];
        struct seg_box_iter *it = &its[idx];
        struct box_pt pt = it->buf[it->head++];
        uint32_t x = 0u, y = 0u;
        geo_split(pt.code, &x, &y);
        if (emit(x, y, pt.ts_sec, ctx) != 0) {
            st = AREA_POINTS_STOPPED;
            break;
        }
        emitted++;
        if (emitted < limit && it->head == it->len) {
            if (seg_box_iter_refill(it) != 0) {
                st = it->err;
                break;
            }
            if (it->eof)
                heap[0] = heap[--hn];
        }
        if (emitted < limit && hn > 0u)
            box_heap_sift(heap, hn, its, 0u);
    }
    if (emitted_out != NULL)
        *emitted_out = emitted;

cleanup:
    for (uint32_t i = 0u; i < m->seg_count; i++) {
        wm_cursor_free(its[i].wcur);
        gpt2_cursor_free(its[i].cur);
    }
    free(its);
    return st;
}

/* ---- Shared-Budget Polygon Queries Across K Segments ---- */

static enum area_status map_wm_area_err(enum wm_err e)
{
    if (e == WM_E_LIMIT)
        return AREA_LIMIT;
    if (e == WM_E_NOMEM)
        return AREA_NO_MEMORY;
    if (e == WM_E_IO)
        return AREA_IO_ERROR;
    return AREA_DATA_ERROR;
}

static enum area_status map_gpt2_area_err(enum gpt2_err_code e)
{
    if (e == GPT2_E_LIMIT)
        return AREA_LIMIT;
    if (e == GPT2_E_NOMEM)
        return AREA_NO_MEMORY;
    if (e == GPT2_E_IO)
        return AREA_IO_ERROR;
    return AREA_DATA_ERROR;
}

struct seg_poly_iter {
    const struct manifest_seg *seg;
    struct gpt2_cursor *cur;
    struct wm_cursor *wcur;
    struct wm_time_filter flt;
    const struct wm_interval *iv;
    const uint64_t *iv_counts;
    uint32_t iv_len;
    uint32_t iv_idx;
    uint64_t pos;
    int include_time;
    struct box_pt buf[MAN_ITER_BUF];
    size_t head, len;
    int eof;
    enum area_status err;
};

struct poly_fill_ctx {
    struct seg_poly_iter *it;
    const uint16_t *bkts;
    uint64_t base_pos;
    uint64_t cur_pos;
};

static int poly_fill_cb(const uint64_t *keys, size_t n, void *uctx)
{
    struct poly_fill_ctx *pf = uctx;
    struct seg_poly_iter *it = pf->it;
    int64_t ep = it->seg->t_epoch;
    uint64_t step = (uint64_t)wm_get_params(tilefile_wm(&it->seg->tf))->t_step;
    for (size_t i = 0u; i < n; i++) {
        uint16_t bkt = pf->bkts != NULL ? pf->bkts[pf->cur_pos - pf->base_pos] : 0u;
        pf->cur_pos++;
        if (it->flt.active && (bkt < it->flt.lo || bkt > it->flt.hi))
            continue;
        it->buf[it->len++] = (struct box_pt){
            .code = keys[i],
            .ts_sec = pf->bkts != NULL ? (int64_t)((uint64_t)ep + (uint64_t)bkt * step) : ep,
        };
    }
    return 0;
}

static MAN_NOINLINE int seg_poly_iter_refill(struct seg_poly_iter *it, uint64_t *considered_left)
{
    it->head = 0u;
    it->len = 0u;
    uint16_t bkts[MAN_ITER_BUF];
    int need_bkt = it->flt.active || it->include_time;

    while (it->len == 0u) {
        while (it->iv_idx < it->iv_len) {
            if (it->flt.active && it->iv_counts != NULL && it->iv_counts[it->iv_idx] == 0u) {
                it->iv_idx++;
                if (it->iv_idx < it->iv_len)
                    it->pos = it->iv[it->iv_idx].a;
                continue;
            }
            if (it->pos >= it->iv[it->iv_idx].b) {
                it->iv_idx++;
                if (it->iv_idx < it->iv_len)
                    it->pos = it->iv[it->iv_idx].a;
                continue;
            }
            break;
        }
        if (it->iv_idx >= it->iv_len) {
            it->eof = 1;
            return 0;
        }
        uint64_t end = it->iv[it->iv_idx].b;
        uint64_t rem = end - it->pos;
        uint64_t take = rem > MAN_ITER_BUF ? MAN_ITER_BUF : rem;
        if (it->flt.active && take >= 64u && (it->pos > it->iv[it->iv_idx].a || it->pos + take < end)) {
            uint64_t sub = 0u;
            if (wm_range_count(it->wcur, it->pos, it->pos + take, it->flt.lo, it->flt.hi, &sub) != 0) {
                it->err = map_wm_area_err(wm_cursor_error(it->wcur));
                return -1;
            }
            if (sub == 0u) {
                it->pos += take;
                continue;
            }
        }
        if (*considered_left == 0u) {
            it->err = AREA_LIMIT;
            return -1;
        }
        if (take > *considered_left)
            take = *considered_left;
        *considered_left -= take;
        if (need_bkt) {
            if (wm_extract(it->wcur, it->pos, it->pos + take, bkts) != 0) {
                it->err = map_wm_area_err(wm_cursor_error(it->wcur));
                return -1;
            }
        }
        struct poly_fill_ctx pf = {
            .it = it, .bkts = need_bkt ? bkts : NULL, .base_pos = it->pos, .cur_pos = it->pos};
        if (gpt2_scan(it->cur, it->pos, it->pos + take, poly_fill_cb, &pf) < 0) {
            it->err = map_gpt2_area_err(gpt2_cursor_error(it->cur)->code);
            return -1;
        }
        if (pf.cur_pos != it->pos + take) {
            it->err = AREA_DATA_ERROR;
            return -1;
        }
        it->pos += take;
    }
    return 0;
}

static void poly_heap_sift(size_t *heap, size_t n, const struct seg_poly_iter *its, size_t i)
{
    for (;;) {
        size_t sm = i, l = 2u * i + 1u, r = l + 1u;
        if (l < n && box_pt_lt(its[heap[l]].buf[its[heap[l]].head], its[heap[sm]].buf[its[heap[sm]].head]))
            sm = l;
        if (r < n && box_pt_lt(its[heap[r]].buf[its[heap[r]].head], its[heap[sm]].buf[its[heap[sm]].head]))
            sm = r;
        if (sm == i)
            return;
        size_t t = heap[i];
        heap[i] = heap[sm];
        heap[sm] = t;
        i = sm;
    }
}

static uint64_t man_iv_span_sum(const struct wm_interval *iv, uint32_t len)
{
    uint64_t s = 0u;
    for (uint32_t j = 0u; j < len; j++)
        s += iv[j].b - iv[j].a;
    return s;
}

static enum area_status man_poly_wm_run(const struct wm_index *wm, struct wm_work_budget *io_b, int mode,
                                        const struct wm_interval *iv, uint32_t iv_len, uint32_t p1, uint32_t p2,
                                        uint64_t *out_arr, uint64_t *out_val, const char **why_out,
                                        const char *limit_msg)
{
    struct wm_cursor *wcur = wm_cursor_acquire(wm);
    if (wcur == NULL)
        return AREA_NO_MEMORY;
    wm_cursor_set_budget(wcur, io_b);
    int wrc = mode == 0 ? wm_histogram_many(wcur, iv, iv_len, p1, out_arr)
            : mode == 1 ? wm_range_count_total(wcur, iv, iv_len, p1, p2, out_val)
                        : wm_range_count_many(wcur, iv, iv_len, p1, p2, out_arr);
    enum wm_err we = wm_cursor_error(wcur);
    wm_cursor_release(wcur);
    if (wrc != 0) {
        enum area_status st = map_wm_area_err(we);
        if (st == AREA_LIMIT && why_out != NULL)
            *why_out = limit_msg;
        return st;
    }
    return AREA_OK;
}

enum area_status manifest_poly_query_limits(const struct manifest *m, const struct area_polygon *poly,
                                            const struct area_poly_request *req, const struct area_poly_limits *limits,
                                            struct manifest_poly_result *out, const char **why_out)
{
    if (out != NULL)
        memset(out, 0, sizeof *out);
    if (why_out != NULL)
        *why_out = NULL;
    if (m == NULL || poly == NULL || req == NULL || out == NULL || m->seg_count == 0u ||
        poly->n < AREA_POLY_MIN_VERTS || poly->n > AREA_POLY_MAX_VERTS)
        return AREA_BAD_POLY;
    if (req->bins != 0u && (req->has_time || req->export_rows || req->include_time))
        return AREA_BAD_POLY;
    if (req->bins != 0u && req->bins != 64u && req->bins != 128u && req->bins != 256u)
        return AREA_BAD_POLY;
    if (req->has_time && req->t0 > req->t1)
        return AREA_BAD_POLY;

    struct area_poly_limits rem;
    if (limits != NULL)
        rem = *limits;
    else
        area_poly_default_limits(&rem);

    uint64_t val_pairs = (uint64_t)poly->n * (uint64_t)(poly->n - 3u) / 2u;
    if (val_pairs > rem.max_geom_ops) {
        if (why_out != NULL)
            *why_out = "polygon query exceeded work limit";
        return AREA_LIMIT;
    }
    rem.max_geom_ops -= val_pairs;

    struct manifest_poly_result local;
    memset(&local, 0, sizeof local);
    uint32_t g_shift = 0u;
    int64_t min_slot = 0;
    if (req->bins != 0u) {
        int hrc = manifest_hist_prep(m, req->bins, &local.hist, &g_shift, &min_slot);
        if (hrc != AREA_OK)
            return (enum area_status)hrc;
    }

    struct wm_interval *seg_iv[MANIFEST_MAX_SEGMENTS];
    uint32_t seg_iv_len[MANIFEST_MAX_SEGMENTS];
    uint64_t *seg_iv_cnts[MANIFEST_MAX_SEGMENTS];
    struct wm_time_filter seg_flt[MANIFEST_MAX_SEGMENTS];
    int seg_active[MANIFEST_MAX_SEGMENTS];
    memset(seg_iv, 0, sizeof seg_iv);
    memset(seg_iv_len, 0, sizeof seg_iv_len);
    memset(seg_iv_cnts, 0, sizeof seg_iv_cnts);
    memset(seg_flt, 0, sizeof seg_flt);
    memset(seg_active, 0, sizeof seg_active);

    enum area_status st = AREA_OK;
    struct manifest_poly_row *rows = NULL;
    struct seg_poly_iter *its = NULL;

    /* Phase 1: shared spatial walk across all time-overlapping segments using ONE request-wide budget. */
    uint32_t any_iv = 0u;
    for (uint32_t i = 0u; i < m->seg_count; i++) {
        if (!seg_overlaps_time(&m->segs[i], req->has_time, req->t0, req->t1))
            continue;
        if (req->has_time) {
            const struct wm_index *wm = tilefile_wm(&m->segs[i].tf);
            if (wm_make_filter(wm_get_params(wm), req->t0, req->t1, &seg_flt[i]) != 0) {
                st = AREA_BAD_POLY;
                goto cleanup;
            }
            if (seg_flt[i].empty)
                continue;
        }
        seg_active[i] = 1;
        st = area_poly_walk_budget(&m->segs[i].tf, poly, &rem, &seg_iv[i], &seg_iv_len[i], why_out);
        if (st != AREA_OK)
            goto cleanup;
        if (seg_iv_len[i] > 0u)
            any_iv = 1u;
    }

    if (!any_iv) {
        *out = local;
        goto cleanup;
    }

    struct wm_work_budget io_b = {
        .wm_positions_left = rem.max_wm_positions,
        .payload_bytes_left = rem.max_payload_bytes,
    };

    /* Phase 2a: Aligned cross-segment histogram. */
    if (req->bins != 0u) {
        uint64_t sum = 0u;
        for (uint32_t i = 0u; i < m->seg_count; i++) {
            if (seg_iv_len[i] == 0u)
                continue;
            const struct manifest_seg *s = &m->segs[i];
            const struct wm_index *wm = tilefile_wm(&s->tf);
            const struct wm_params *wp = wm_get_params(wm);
            uint64_t sdelta = (uint64_t)(s->slot_index - min_slot);
            if (g_shift >= 16u || g_shift >= wp->wm_bits) {
                uint64_t bidx = g_shift >= 16u ? (sdelta >> (g_shift - 16u)) : (sdelta << (16u - g_shift));
                if (bidx >= local.hist.active_bins) {
                    st = AREA_DATA_ERROR;
                    goto cleanup;
                }
                uint64_t c = man_iv_span_sum(seg_iv[i], seg_iv_len[i]);
                local.hist.counts[bidx] += c;
                sum += c;
            } else {
                uint64_t base = sdelta << (16u - g_shift);
                uint32_t depth = wp->wm_bits - g_shift;
                if (depth == 0u || depth > 8u || base >= local.hist.active_bins) {
                    st = AREA_DATA_ERROR;
                    goto cleanup;
                }
                uint64_t batch[AREA_HIST_MAX_BINS];
                st = man_poly_wm_run(wm, &io_b, 0, seg_iv[i], seg_iv_len[i], depth, 0u, batch, NULL, why_out,
                                     "polygon query exceeded work limit");
                if (st != AREA_OK)
                    goto cleanup;
                size_t nraw = (size_t)1u << depth;
                for (size_t p = 0u; p < nraw; p++) {
                    if (base + p >= local.hist.active_bins) {
                        if (batch[p] != 0u) {
                            st = AREA_DATA_ERROR;
                            goto cleanup;
                        }
                        continue;
                    }
                    local.hist.counts[base + p] += batch[p];
                    sum += batch[p];
                }
            }
        }
        local.hist.total = sum;
        local.total = sum;
        *out = local;
        goto cleanup;
    }

    /* Phase 2b: Count only. */
    if (!req->export_rows) {
        uint64_t total = 0u;
        for (uint32_t i = 0u; i < m->seg_count; i++) {
            if (seg_iv_len[i] == 0u)
                continue;
            if (req->has_time && seg_flt[i].active) {
                uint64_t c = 0u;
                st = man_poly_wm_run(tilefile_wm(&m->segs[i].tf), &io_b, 1, seg_iv[i], seg_iv_len[i], seg_flt[i].lo,
                                     seg_flt[i].hi, NULL, &c, why_out, "polygon query exceeded work limit");
                if (st != AREA_OK)
                    goto cleanup;
                total += c;
            } else {
                total += man_iv_span_sum(seg_iv[i], seg_iv_len[i]);
            }
        }
        local.total = total;
        *out = local;
        goto cleanup;
    }

    /* Phase 2c: Pre-header staged CSV export in exact global (code, ts_sec) order (<= 65,536 rows). */
    uint64_t global_total = 0u;
    for (uint32_t i = 0u; i < m->seg_count; i++) {
        if (seg_iv_len[i] == 0u)
            continue;
        if (req->has_time && seg_flt[i].active) {
            size_t iv_cnt = (size_t)seg_iv_len[i];
            if (iv_cnt > SIZE_MAX / sizeof(uint64_t)) {
                st = AREA_NO_MEMORY;
                goto cleanup;
            }
            seg_iv_cnts[i] = sys_malloc(iv_cnt * sizeof(uint64_t));
            if (seg_iv_cnts[i] == NULL) {
                st = AREA_NO_MEMORY;
                goto cleanup;
            }
            st = man_poly_wm_run(tilefile_wm(&m->segs[i].tf), &io_b, 2, seg_iv[i], seg_iv_len[i], seg_flt[i].lo,
                                 seg_flt[i].hi, seg_iv_cnts[i], NULL, why_out,
                                 "polygon export exceeded row or scan limit");
            if (st != AREA_OK)
                goto cleanup;
            for (uint32_t j = 0u; j < seg_iv_len[i]; j++)
                global_total += seg_iv_cnts[i][j];
        } else {
            global_total += man_iv_span_sum(seg_iv[i], seg_iv_len[i]);
        }
    }

    uint64_t want64 = global_total < (uint64_t)req->limit ? global_total : (uint64_t)req->limit;
    if (want64 > (uint64_t)rem.max_export_rows) {
        st = AREA_LIMIT;
        if (why_out != NULL)
            *why_out = "polygon export exceeded row or scan limit";
        goto cleanup;
    }
    local.total = global_total;
    if (want64 == 0u) {
        *out = local;
        goto cleanup;
    }

    size_t want_sz = (size_t)want64;
    if (want64 > (uint64_t)UINT32_MAX || want_sz > SIZE_MAX / sizeof *rows) {
        st = AREA_NO_MEMORY;
        goto cleanup;
    }
    uint32_t want = (uint32_t)want64;
    rows = sys_malloc(want_sz * sizeof *rows);
    its = sys_calloc(m->seg_count, sizeof *its);
    if (rows == NULL || its == NULL) {
        st = AREA_NO_MEMORY;
        goto cleanup;
    }

    uint64_t considered_left = rem.max_export_considered;
    size_t heap[MANIFEST_MAX_SEGMENTS];
    size_t hn = 0u;
    for (uint32_t i = 0u; i < m->seg_count; i++) {
        if (seg_iv_len[i] == 0u)
            continue;
        struct seg_poly_iter *it = &its[i];
        it->seg = &m->segs[i];
        it->flt = seg_flt[i];
        it->iv = seg_iv[i];
        it->iv_counts = seg_iv_cnts[i];
        it->iv_len = seg_iv_len[i];
        it->iv_idx = 0u;
        it->pos = seg_iv[i][0].a;
        it->include_time = req->include_time;
        it->cur = gpt2_cursor_new(it->seg->tf.v2);
        if (it->cur == NULL) {
            st = AREA_NO_MEMORY;
            goto cleanup;
        }
        gpt2_cursor_set_budget(it->cur, &io_b);
        if (it->flt.active || req->include_time) {
            it->wcur = wm_cursor_new(tilefile_wm(&it->seg->tf));
            if (it->wcur == NULL) {
                st = AREA_NO_MEMORY;
                goto cleanup;
            }
            wm_cursor_set_budget(it->wcur, &io_b);
        }
        if (seg_poly_iter_refill(it, &considered_left) != 0) {
            st = it->err;
            if (st == AREA_LIMIT && why_out != NULL)
                *why_out = "polygon export exceeded row or scan limit";
            goto cleanup;
        }
        if (!it->eof)
            heap[hn++] = i;
    }
    for (size_t i = hn / 2u; i-- > 0u;)
        poly_heap_sift(heap, hn, its, i);

    uint32_t staged = 0u;
    while (hn > 0u && staged < want) {
        size_t idx = heap[0];
        struct seg_poly_iter *it = &its[idx];
        struct box_pt pt = it->buf[it->head++];
        uint32_t x = 0u, y = 0u;
        geo_split(pt.code, &x, &y);
        rows[staged++] = (struct manifest_poly_row){.x = x, .y = y, .ts_sec = pt.ts_sec};
        if (it->head == it->len && staged < want) {
            if (seg_poly_iter_refill(it, &considered_left) != 0) {
                st = it->err;
                if (st == AREA_LIMIT && why_out != NULL)
                    *why_out = "polygon export exceeded row or scan limit";
                goto cleanup;
            }
            if (it->eof)
                heap[0] = heap[--hn];
        } else if (it->head == it->len) {
            heap[0] = heap[--hn];
        }
        if (hn > 0u)
            poly_heap_sift(heap, hn, its, 0u);
    }
    if (staged != want) {
        st = AREA_DATA_ERROR;
        goto cleanup;
    }
    local.rows = rows;
    local.nrows = staged;
    rows = NULL;
    *out = local;

cleanup:
    if (its != NULL) {
        for (uint32_t i = 0u; i < m->seg_count; i++) {
            wm_cursor_free(its[i].wcur);
            gpt2_cursor_free(its[i].cur);
        }
        free(its);
    }
    free(rows);
    for (uint32_t i = 0u; i < m->seg_count; i++) {
        free(seg_iv[i]);
        free(seg_iv_cnts[i]);
    }
    return st;
}

/* ============================================================================
 * POSIX CLI Operations: Global K-Way Stats, Verify, Add, Drop, GC, Compaction
 * ============================================================================ */

#ifndef GPSTILES_WASM

struct kway_code_src {
    struct gpt2_cursor *cur;
    uint64_t total_blocks;
    uint64_t next_block;
    uint64_t keys[FOR64_SUPER];
    size_t have;
    size_t pos;
};

static int kway_code_refill(struct kway_code_src *s)
{
    s->pos = 0u;
    s->have = 0u;
    if (s->next_block >= s->total_blocks)
        return 0;
    if (gpt2_read_block_keys(s->cur, s->next_block, s->keys, &s->have) != 0)
        return -1;
    s->next_block++;
    return 0;
}

static void kway_code_sift(size_t *heap, size_t n, const struct kway_code_src *srcs, size_t i)
{
    for (;;) {
        size_t sm = i, l = 2u * i + 1u, r = l + 1u;
        if (l < n && srcs[heap[l]].keys[srcs[heap[l]].pos] < srcs[heap[sm]].keys[srcs[heap[sm]].pos])
            sm = l;
        if (r < n && srcs[heap[r]].keys[srcs[heap[r]].pos] < srcs[heap[sm]].keys[srcs[heap[sm]].pos])
            sm = r;
        if (sm == i)
            return;
        size_t t = heap[i];
        heap[i] = heap[sm];
        heap[sm] = t;
        i = sm;
    }
}

static uint32_t man_bucket_of_rank(const uint64_t *hist, uint64_t rank)
{
    uint64_t seen = 0u;
    uint32_t b = 0u;
    for (; b < MAN_HIST_BUCKETS - 1u; b++) {
        seen += hist[b];
        if (seen > rank)
            break;
    }
    return b;
}

/* Streaming exact K-way Morton merge over open v2 .gpt2 handles -> exact global build_header stats. */
static MAN_NOINLINE int compute_global_stats(const struct tilefile *const *tfs, uint32_t nseg, struct build_header *out,
                                             char *err, size_t err_cap)
{
    memset(out, 0, sizeof *out);
    struct kway_code_src *srcs = sys_calloc(nseg, sizeof *srcs);
    uint64_t *hx = sys_calloc(MAN_HIST_BUCKETS, sizeof *hx);
    uint64_t *hy = sys_calloc(MAN_HIST_BUCKETS, sizeof *hy);
    size_t *heap = sys_calloc(nseg, sizeof *heap);
    if (srcs == NULL || hx == NULL || hy == NULL || heap == NULL) {
        free(srcs);
        free(hx);
        free(hy);
        free(heap);
        man_set_err(err, err_cap, "out of memory computing manifest global stats");
        return -2;
    }
    int rc = 0;
    size_t hn = 0u;
    for (uint32_t i = 0u; i < nseg; i++) {
        srcs[i].cur = gpt2_cursor_new(tfs[i]->v2);
        if (srcs[i].cur == NULL) {
            man_set_err(err, err_cap, "out of memory");
            rc = -2;
            goto done;
        }
        srcs[i].total_blocks = gpt2_block_count(tfs[i]->v2);
        if (kway_code_refill(&srcs[i]) != 0) {
            man_set_err(err, err_cap, "corrupt segment superblock during global stats merge");
            rc = -1;
            goto done;
        }
        if (srcs[i].have > 0u)
            heap[hn++] = i;
    }
    for (size_t i = hn / 2u; i-- > 0u;)
        kway_code_sift(heap, hn, srcs, i);

    uint64_t pixel[GEO_MAX_ZOOM + 1];
    uint64_t same[GEO_MAX_ZOOM + 1];
    memset(pixel, 0, sizeof pixel);
    memset(same, 0, sizeof same);

    while (hn > 0u) {
        struct kway_code_src *s = &srcs[heap[0]];
        uint64_t code = s->keys[s->pos++];
        uint32_t x = 0u, y = 0u;
        geo_split(code, &x, &y);
        if (out->count == 0u) {
            out->min_x = out->max_x = x;
            out->min_y = out->max_y = y;
        } else {
            if (x < out->min_x)
                out->min_x = x;
            if (x > out->max_x)
                out->max_x = x;
            if (y < out->min_y)
                out->min_y = y;
            if (y > out->max_y)
                out->max_y = y;
        }
        hx[x >> 16]++;
        hy[y >> 16]++;
        for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++) {
            uint64_t px = code >> (48u - 2u * z);
            if (out->count > 0u && px == pixel[z]) {
                same[z]++;
            } else {
                pixel[z] = px;
                same[z] = 1u;
            }
            if (same[z] > out->max_pixel_count[z])
                out->max_pixel_count[z] = same[z];
        }
        out->count++;

        if (s->pos == s->have) {
            if (kway_code_refill(s) != 0) {
                man_set_err(err, err_cap, "corrupt segment superblock during global stats merge");
                rc = -1;
                goto done;
            }
            if (s->have == 0u)
                heap[0] = heap[--hn];
        }
        if (hn > 0u)
            kway_code_sift(heap, hn, srcs, 0u);
    }
    if (out->count > 0u) {
        uint64_t cut = out->count / 20u;
        out->view_min_x = man_bucket_of_rank(hx, cut) << 16;
        out->view_min_y = man_bucket_of_rank(hy, cut) << 16;
        out->view_max_x = (man_bucket_of_rank(hx, out->count - 1u - cut) << 16) | 0xFFFFu;
        out->view_max_y = (man_bucket_of_rank(hy, out->count - 1u - cut) << 16) | 0xFFFFu;
    }

done:
    for (uint32_t i = 0u; i < nseg; i++)
        gpt2_cursor_free(srcs[i].cur);
    free(srcs);
    free(hx);
    free(hy);
    free(heap);
    return rc;
}

static int man_sync_fd(int fd)
{
    int rc;
    while ((rc = sys_fsync(fd)) != 0 && errno == EINTR)
        ;
    return rc;
}

static int man_dir_sync_unsupported(int e)
{
#if defined(EOPNOTSUPP) && EOPNOTSUPP != ENOTSUP
    return e == EINVAL || e == ENOTSUP || e == EOPNOTSUPP;
#else
    return e == EINVAL || e == ENOTSUP;
#endif
}

static int man_sync_dir_checked(int dir_fd, const char *what, char *err, size_t err_cap)
{
    if (man_sync_fd(dir_fd) == 0)
        return 0;
    int de = errno != 0 ? errno : EIO;
    if (man_dir_sync_unsupported(de))
        return 0;
    man_set_err(err, err_cap, "%s: directory sync failed (%s)", what != NULL ? what : "manifest", strerror(de));
    return -1;
}

static int man_create_tmp_at(int dir_fd, const char *base, char *tmp_name, size_t tmp_cap)
{
    static const char alpha[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    static uint64_t seq;
    struct timespec tr = {0, 0}, tm = {0, 0};
    clock_gettime(CLOCK_REALTIME, &tr);
    clock_gettime(CLOCK_MONOTONIC, &tm);
    uint64_t rng = (uint64_t)tr.tv_sec ^ ((uint64_t)tr.tv_nsec << 17) ^ ((uint64_t)tm.tv_nsec << 31) ^
                   ((uint64_t)getpid() * UINT64_C(0x9E3779B97F4A7C15)) ^ (++seq * UINT64_C(0xBF58476D1CE4E5B9));

    size_t blen = strlen(base);
    if (blen + 13u >= tmp_cap) {
        errno = ENAMETOOLONG;
        return -1;
    }
    for (int att = 0; att < 128; att++) {
        char suf[7];
        for (int k = 0; k < 6; k++) {
            rng += UINT64_C(0x9E3779B97F4A7C15);
            uint64_t z = man_mix64(rng);
            suf[k] = alpha[z % 62u];
        }
        suf[6] = '\0';
        snprintf(tmp_name, tmp_cap, "%s.mtmp-%s", base, suf);
        int fd = openat(dir_fd, tmp_name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0)
            return fd;
        if (errno != EEXIST)
            return -1;
    }
    errno = EEXIST;
    return -1;
}

/* Acquires an exclusive POSIX fcntl lock on .gpstiles-manifest.lock inside dir_fd so concurrent
 * manifest writers (add/drop/merge --compact) and manifest gc never race. */
int manifest_dir_lock(int dir_fd, char *err, size_t err_cap)
{
    int lfd;
    do {
        lfd = openat(dir_fd, ".gpstiles-manifest.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0666);
    } while (lfd < 0 && errno == EINTR);
    if (lfd < 0) {
        man_set_err(err, err_cap, "cannot open manifest directory lock (%s)", strerror(errno));
        return -1;
    }
    struct flock fl;
    memset(&fl, 0, sizeof fl);
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    int rc;
    do {
        rc = fcntl(lfd, F_SETLKW, &fl);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0) {
        int e = errno;
        close(lfd);
        man_set_err(err, err_cap, "cannot lock manifest directory (%s)", strerror(e));
        return -1;
    }
    return lfd;
}

static int man_dir_lock(int dir_fd, char *err, size_t err_cap)
{
    return manifest_dir_lock(dir_fd, err, err_cap);
}

static mode_t man_default_mode(void)
{
    mode_t u = umask(0);
    umask(u);
    return (mode_t)(0644 & ~u);
}

static mode_t man_target_mode(int dir_fd, const char *name, mode_t fallback)
{
    struct stat st;
    if (fstatat(dir_fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode))
        return (mode_t)(st.st_mode & 0777);
    return fallback;
}

/* Atomically writes buf[0..len) to (dir_fd, base_name) via 0600 temp -> fflush -> fsync -> fchmod -> renameat -> dir fsync. */
static MAN_NOINLINE int man_write_atomic_at(int dir_fd, const char *base_name, const unsigned char *buf, size_t len,
                                            char *err, size_t err_cap)
{
    mode_t mode = man_target_mode(dir_fd, base_name, man_default_mode());
    char tmp_name[256];
    int fd = man_create_tmp_at(dir_fd, base_name, tmp_name, sizeof tmp_name);
    if (fd < 0) {
        man_set_err(err, err_cap, "cannot create temp file for %s (%s)", base_name, strerror(errno));
        return -1;
    }
    FILE *fp = sys_fdopen(fd, "wb");
    if (fp == NULL) {
        int e = errno;
        close(fd);
        (void)unlinkat(dir_fd, tmp_name, 0);
        man_set_err(err, err_cap, "fdopen failed for %s (%s)", base_name, strerror(e));
        return -1;
    }
    int ok = (sys_fwrite(buf, 1u, len, fp) == len) && (sys_fflush(fp) == 0) && (man_sync_fd(fileno(fp)) == 0);
    if (ok && fchmod(fileno(fp), mode) != 0)
        ok = 0;
    int werr = errno != 0 ? errno : EIO;
    if (sys_fclose(fp) != 0 && ok) {
        ok = 0;
        werr = errno != 0 ? errno : EIO;
    }
    if (!ok) {
        (void)unlinkat(dir_fd, tmp_name, 0);
        man_set_err(err, err_cap, "writing %s failed (%s)", base_name, strerror(werr));
        return -1;
    }
    if (sys_renameat(dir_fd, tmp_name, dir_fd, base_name) != 0) {
        int re = errno;
        (void)unlinkat(dir_fd, tmp_name, 0);
        man_set_err(err, err_cap, "atomic rename to %s failed (%s)", base_name, strerror(re));
        return -1;
    }
    if (man_sync_dir_checked(dir_fd, base_name, err, err_cap) != 0)
        return -2; /* renameat already committed base_name; caller MUST NOT unlink referenced segments */
    return 0;
}

/* Stages a copy of src_fd[0..size) into a new 0600 temp file inside dir_fd (flushed & fsynced). */
static int man_stage_copy_fd_at(int src_fd, uint64_t size, int dir_fd, const char *prefix, char tmp_name[256],
                                char *err, size_t err_cap)
{
    int fd = man_create_tmp_at(dir_fd, prefix, tmp_name, 256u);
    if (fd < 0) {
        man_set_err(err, err_cap, "cannot create temp copy for %s (%s)", prefix, strerror(errno));
        return -1;
    }
    FILE *fp = sys_fdopen(fd, "wb");
    unsigned char *cbuf = fp != NULL ? sys_malloc(MAN_COPY_BUF) : NULL;
    if (fp == NULL || cbuf == NULL) {
        int e = errno != 0 ? errno : ENOMEM;
        free(cbuf);
        if (fp != NULL)
            sys_fclose(fp);
        else
            close(fd);
        (void)unlinkat(dir_fd, tmp_name, 0);
        man_set_err(err, err_cap, "copy setup failed for %s (%s)", prefix, strerror(e));
        return -1;
    }
    int ok = 1;
    int werr = 0;
    uint64_t off = 0u;
    while (off < size) {
        size_t take = (size - off) > MAN_COPY_BUF ? MAN_COPY_BUF : (size_t)(size - off);
        if (man_pread_exact(src_fd, cbuf, take, off) != 0) {
            ok = 0;
            werr = errno != 0 ? errno : EIO;
            break;
        }
        if (sys_fwrite(cbuf, 1u, take, fp) != take) {
            ok = 0;
            werr = errno != 0 ? errno : EIO;
            break;
        }
        off += (uint64_t)take;
    }
    free(cbuf);
    if (ok && (sys_fflush(fp) != 0 || man_sync_fd(fileno(fp)) != 0)) {
        ok = 0;
        werr = errno != 0 ? errno : EIO;
    }
    if (sys_fclose(fp) != 0 && ok) {
        ok = 0;
        werr = errno != 0 ? errno : EIO;
    }
    if (!ok) {
        (void)unlinkat(dir_fd, tmp_name, 0);
        man_set_err(err, err_cap, "staging segment %s failed (%s)", prefix, strerror(werr));
        return -1;
    }
    return 0;
}

/* Checks if immutable segment cname already exists in dir_fd with identical size, fingerprint, AND full payload integrity.
 * Returns 1 if reusable verified match, 0 if absent, 2 if existing regular file is corrupt (caller should replace),
 * or -1 if non-regular / conflicting valid segment / I/O error. */
static int man_check_existing_seg(int dir_fd, const char *cname, uint64_t want_size, uint64_t want_fp1,
                                  uint64_t want_fp2, char *err, size_t err_cap)
{
    struct stat est;
    if (fstatat(dir_fd, cname, &est, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT)
            return 0;
        man_set_err(err, err_cap, "stat %s failed (%s)", cname, strerror(errno));
        return -1;
    }
    if (!S_ISREG(est.st_mode)) {
        man_set_err(err, err_cap, "existing %s is not a regular file", cname);
        return -1;
    }
    struct stat ost;
    int fd = man_openat_reg(dir_fd, cname, &ost, err, err_cap);
    if (fd < 0)
        return -1;
    struct verify_result vr;
    enum verify_status vs = tilefile_verify_fd(fd, (uint64_t)ost.st_size, &vr);
    close(fd);
    if (vs == VERIFY_NO_MEMORY || vs == VERIFY_IO_ERROR) {
        man_set_err(err, err_cap, "cannot verify existing %s: %s", cname, vr.message);
        return -1;
    }
    if (vs != VERIFY_OK)
        return 2; /* Existing regular file at cname is corrupt — replace atomically with verified staged copy. */
    if ((uint64_t)ost.st_size != want_size || vr.fp1 != want_fp1 || vr.fp2 != want_fp2) {
        man_set_err(err, err_cap, "existing valid %s conflicts with staged segment", cname);
        return -1;
    }
    return 1;
}

/* Installs staged tmp_name into immutable cname inside dir_fd without replacing any pre-existing verified matching file.
 * Sets *created_out = 1 iff cname did not exist prior to this call (safe to unlink on pre-rename rollback). */
static int man_install_staged_seg_at(int dir_fd, const char *tmp_name, int staged_fd, const char *cname, uint64_t size,
                                     uint64_t fp1, uint64_t fp2, mode_t mode, int *created_out, char *err,
                                     size_t err_cap)
{
    *created_out = 0;
    int ex = man_check_existing_seg(dir_fd, cname, size, fp1, fp2, err, err_cap);
    if (ex < 0) {
        (void)unlinkat(dir_fd, tmp_name, 0);
        return -1;
    }
    if (ex == 1) {
        (void)unlinkat(dir_fd, tmp_name, 0);
        return 0;
    }
    if (staged_fd >= 0 && fchmod(staged_fd, mode) != 0) {
        int e = errno;
        (void)unlinkat(dir_fd, tmp_name, 0);
        man_set_err(err, err_cap, "chmod %s failed (%s)", cname, strerror(e));
        return -1;
    }
    if (sys_renameat(dir_fd, tmp_name, dir_fd, cname) != 0) {
        int re = errno;
        (void)unlinkat(dir_fd, tmp_name, 0);
        man_set_err(err, err_cap, "atomic rename of segment %s failed (%s)", cname, strerror(re));
        return -1;
    }
    if (ex == 0)
        *created_out = 1;
    return man_sync_dir_checked(dir_fd, cname, err, err_cap);
}

static int man_copy_fd_install_at(int src_fd, uint64_t size, uint64_t fp1, uint64_t fp2, int dir_fd,
                                  const char *dst_name, mode_t mode, int *created_out, char *err, size_t err_cap)
{
    *created_out = 0;
    int ex = man_check_existing_seg(dir_fd, dst_name, size, fp1, fp2, err, err_cap);
    if (ex < 0)
        return -1;
    if (ex == 1)
        return 0;
    char tmp_name[256];
    if (man_stage_copy_fd_at(src_fd, size, dir_fd, dst_name, tmp_name, err, err_cap) != 0)
        return -1;
    struct stat tst;
    int tfd = man_openat_reg(dir_fd, tmp_name, &tst, err, err_cap);
    if (tfd < 0) {
        (void)unlinkat(dir_fd, tmp_name, 0);
        return -1;
    }
    struct verify_result vr;
    if (tilefile_verify_fd(tfd, (uint64_t)tst.st_size, &vr) != VERIFY_OK || vr.fp1 != fp1 || vr.fp2 != fp2) {
        close(tfd);
        (void)unlinkat(dir_fd, tmp_name, 0);
        man_set_err(err, err_cap, "copied segment %s failed verification", dst_name);
        return -1;
    }
    int rc = man_install_staged_seg_at(dir_fd, tmp_name, tfd, dst_name, size, fp1, fp2, mode, created_out, err,
                                       err_cap);
    close(tfd);
    return rc;
}

static int extract_manifest_id(const char *base_name, char id_out[33], char *err, size_t err_cap)
{
    size_t len = strlen(base_name);
    if (len < 6u || strcmp(base_name + len - 5u, ".gpsm") != 0 || len - 5u > 32u) {
        man_set_err(err, err_cap, "manifest filename must be NAME.gpsm (NAME 1..32 of a-z 0-9 - _)");
        return -1;
    }
    size_t idlen = len - 5u;
    for (size_t i = 0u; i < idlen; i++) {
        char c = base_name[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!ok) {
            man_set_err(err, err_cap, "manifest dataset id must use only a-z 0-9 - _");
            return -1;
        }
    }
    memcpy(id_out, base_name, idlen);
    id_out[idlen] = '\0';
    return 0;
}

static int format_canon_seg_name(const char *id, int64_t slot, uint64_t fp1, char out[MANIFEST_NAME_MAX], char *err,
                                 size_t err_cap)
{
    int n = snprintf(out, MANIFEST_NAME_MAX, "%s.s%" PRId64 ".%016" PRIx64 ".gpt2", id, slot, fp1);
    if (n <= 0 || (size_t)n >= MANIFEST_NAME_MAX || !manifest_valid_filename(out)) {
        man_set_err(err, err_cap, "content-addressed segment filename exceeds 63-byte limit");
        return -1;
    }
    return 0;
}

enum verify_status manifest_verify_path(const char *path, struct manifest_verify_result *out)
{
    memset(out, 0, sizeof *out);
    out->status = VERIFY_OK;
    char err[192] = "";
    int dfd = -1;
    const char *base = NULL;
    if (split_dir_base(path, &dfd, &base, err, sizeof err) != 0) {
        out->status = VERIFY_IO_ERROR;
        snprintf(out->section, sizeof out->section, "manifest");
        snprintf(out->message, sizeof out->message, "%s", err);
        return out->status;
    }

    struct manifest *m = NULL;
    int open_err = 0;
    if (manifest_open_at_stat(dfd, base, NULL, &m, NULL, &open_err, err, sizeof err) != 0) {
        close(dfd);
        out->status = open_err == ENOMEM ? VERIFY_NO_MEMORY : open_err != 0 ? VERIFY_IO_ERROR : VERIFY_CORRUPT;
        snprintf(out->section, sizeof out->section, "manifest");
        snprintf(out->message, sizeof out->message, "%s", err);
        return out->status;
    }
    close(dfd);

    struct tilefile_stat_snap man_st = m->manifest_stat;
    struct tilefile_stat_snap seg_sts[MANIFEST_MAX_SEGMENTS];
    const struct tilefile *tfs[MANIFEST_MAX_SEGMENTS];
    for (uint32_t i = 0u; i < m->seg_count; i++) {
        seg_sts[i] = m->segs[i].tf.open_stat;
        tfs[i] = &m->segs[i].tf;
        struct verify_result vr;
        enum verify_status vs = tilefile_verify_fd(gpt2_fd(m->segs[i].tf.v2), m->segs[i].file_size, &vr);
        if (vs != VERIFY_OK) {
            out->status = vs;
            snprintf(out->section, sizeof out->section, "segment[%u]", (unsigned)i);
            snprintf(out->message, sizeof out->message, "%.63s: %.120s", m->segs[i].filename, vr.message);
            manifest_close(m);
            return out->status;
        }
        if (vr.fp1 != m->segs[i].fp1 || vr.fp2 != m->segs[i].fp2 || vr.count != m->segs[i].count) {
            out->status = VERIFY_CORRUPT;
            snprintf(out->section, sizeof out->section, "segment[%u]", (unsigned)i);
            snprintf(out->message, sizeof out->message, "%s: verified fingerprint/count differs from manifest",
                     m->segs[i].filename);
            manifest_close(m);
            return out->status;
        }
    }

    struct build_header got_hdr;
    int gsrc = compute_global_stats(tfs, m->seg_count, &got_hdr, err, sizeof err);
    if (gsrc != 0) {
        out->status = gsrc == -2 ? VERIFY_NO_MEMORY : VERIFY_CORRUPT;
        snprintf(out->section, sizeof out->section, "stats");
        snprintf(out->message, sizeof out->message, "%s", err);
        manifest_close(m);
        return out->status;
    }
    if (memcmp(&got_hdr, &m->header, sizeof got_hdr) != 0) {
        out->status = VERIFY_CORRUPT;
        snprintf(out->section, sizeof out->section, "stats");
        snprintf(out->message, sizeof out->message, "manifest global bounds/view/max_pixel_count disagrees with segments");
        manifest_close(m);
        return out->status;
    }
    if (manifest_check_stat_all(m, &man_st, seg_sts) == TILEFILE_STAT_MUTATED ||
        manifest_verify_open_headers(m) != 0) {
        out->status = VERIFY_CORRUPT;
        snprintf(out->section, sizeof out->section, "manifest");
        snprintf(out->message, sizeof out->message, "manifest or segment changed concurrently during verify");
        manifest_close(m);
        return out->status;
    }

    out->generation = m->generation;
    out->seg_count = m->seg_count;
    out->total_points = m->header.count;
    out->total_bytes = m->total_bytes;
    out->fp1 = m->fp1;
    out->fp2 = m->fp2;
    manifest_close(m);
    return VERIFY_OK;
}

struct cand_seg {
    struct manifest_wire_entry entry;
    struct tilefile tf;
    int owned_tf;
    int need_copy;
};

static int cmp_cand_seg(const void *a, const void *b)
{
    const struct cand_seg *ca = a;
    const struct cand_seg *cb = b;
    if (ca->entry.t_data_min_q < cb->entry.t_data_min_q)
        return -1;
    if (ca->entry.t_data_min_q > cb->entry.t_data_min_q)
        return 1;
    if (ca->entry.t_data_max_q < cb->entry.t_data_max_q)
        return -1;
    if (ca->entry.t_data_max_q > cb->entry.t_data_max_q)
        return 1;
    return 0;
}

static MAN_NOINLINE int commit_manifest_from_cands(int dir_fd, const char *base_name, uint64_t next_gen,
                                                   int64_t grid_anchor, uint32_t grid_step, struct cand_seg *cands,
                                                   uint32_t nc, struct manifest_commit_info *info_out, char *err,
                                                   size_t err_cap)
{
    if (nc == 0u || nc > MANIFEST_MAX_SEGMENTS) {
        man_set_err(err, err_cap, "segment count %" PRIu32 " outside [1, %u]", nc, MANIFEST_MAX_SEGMENTS);
        return -1;
    }
    qsort(cands, nc, sizeof *cands, cmp_cand_seg);

    uint64_t total_pts = 0u, total_bytes = 0u;
    const struct tilefile *tfs[MANIFEST_MAX_SEGMENTS];
    for (uint32_t i = 0u; i < nc; i++) {
        if (i > 0u) {
            if (cands[i].entry.slot_index < cands[i - 1u].entry.slot_index ||
                cands[i].entry.t_data_min_q <= cands[i - 1u].entry.t_data_max_q) {
                man_set_err(err, err_cap, "segments overlap in quantized time (%" PRId64 " <= %" PRId64 ")",
                            cands[i].entry.t_data_min_q, cands[i - 1u].entry.t_data_max_q);
                return -1;
            }
        }
        for (uint32_t j = 0u; j < i; j++) {
            if (strcmp(cands[j].entry.filename, cands[i].entry.filename) == 0) {
                man_set_err(err, err_cap, "duplicate segment filename %s", cands[i].entry.filename);
                return -1;
            }
        }
        if (cands[i].entry.count > UINT64_MAX - total_pts || cands[i].entry.file_size > UINT64_MAX - total_bytes) {
            man_set_err(err, err_cap, "manifest totals overflow");
            return -1;
        }
        total_pts += cands[i].entry.count;
        total_bytes += cands[i].entry.file_size;
        tfs[i] = &cands[i].tf;
    }

    struct build_header ghdr;
    if (compute_global_stats(tfs, nc, &ghdr, err, err_cap) != 0)
        return -1;
    if (ghdr.count != total_pts) {
        man_set_err(err, err_cap, "merged point count mismatch");
        return -1;
    }

    /* Copy any remaining singleton segments not already present in dir_fd BEFORE atomic manifest commit. */
    uint32_t copied_idx[MANIFEST_MAX_SEGMENTS];
    uint32_t ncopied = 0u;
    for (uint32_t i = 0u; i < nc; i++) {
        if (!cands[i].need_copy)
            continue;
        struct stat src_st;
        mode_t mode =
            (fstat(gpt2_fd(cands[i].tf.v2), &src_st) == 0) ? (mode_t)(src_st.st_mode & 0666) : man_default_mode();
        int created = 0;
        if (man_copy_fd_install_at(gpt2_fd(cands[i].tf.v2), cands[i].entry.file_size, cands[i].entry.fp1,
                                   cands[i].entry.fp2, dir_fd, cands[i].entry.filename, mode, &created, err,
                                   err_cap) != 0) {
            if (created)
                (void)unlinkat(dir_fd, cands[i].entry.filename, 0);
            for (uint32_t j = 0u; j < ncopied; j++)
                (void)unlinkat(dir_fd, cands[copied_idx[j]].entry.filename, 0);
            return -1;
        }
        if (created)
            copied_idx[ncopied++] = i;
    }

    struct manifest_wire w;
    memset(&w, 0, sizeof w);
    w.generation = next_gen;
    w.seg_count = nc;
    w.grid_step = grid_step;
    w.grid_anchor = grid_anchor;
    w.t_min_q = cands[0].entry.t_data_min_q;
    w.t_max_q = cands[nc - 1u].entry.t_data_max_q;
    w.total_bytes = total_bytes;
    w.header = ghdr;
    for (uint32_t i = 0u; i < nc; i++)
        w.entries[i] = cands[i].entry;

    unsigned char wire_buf[MANIFEST_MAX_FILE_SIZE];
    size_t wire_len = 0u;
    manifest_encode_wire(&w, wire_buf, &wire_len);

    int wrc = man_write_atomic_at(dir_fd, base_name, wire_buf, wire_len, err, err_cap);
    if (wrc == -1) {
        for (uint32_t j = 0u; j < ncopied; j++)
            (void)unlinkat(dir_fd, cands[copied_idx[j]].entry.filename, 0);
        return -1;
    }
    if (wrc != 0)
        return wrc;
    if (info_out != NULL) {
        info_out->generation = next_gen;
        info_out->seg_count = nc;
        info_out->total_points = total_pts;
        info_out->total_bytes = total_bytes;
    }
    return 0;
}

static void cand_fill_from_seg(struct cand_seg *dst, const struct manifest_seg *s, const char *name_override,
                               int need_copy)
{
    dst->entry = (struct manifest_wire_entry){
        .slot_index = s->slot_index,
        .t_epoch = s->t_epoch,
        .t_data_min_q = s->t_data_min_q,
        .t_data_max_q = s->t_data_max_q,
        .count = s->count,
        .file_size = s->file_size,
        .fp1 = s->fp1,
        .fp2 = s->fp2,
    };
    memcpy(dst->entry.filename, name_override != NULL ? name_override : s->filename, sizeof dst->entry.filename);
    dst->tf = s->tf;
    dst->owned_tf = 0;
    dst->need_copy = need_copy;
}

static void cand_fill_from_tf(struct cand_seg *dst, const struct tilefile *tf, const struct gpt2_epoch_slot *es,
                              int64_t t_ep, uint64_t fp1, uint64_t fp2, const char cname[MANIFEST_NAME_MAX],
                              int need_copy)
{
    dst->entry = (struct manifest_wire_entry){
        .slot_index = es->slot_index,
        .t_epoch = t_ep,
        .t_data_min_q = es->t_data_min_q,
        .t_data_max_q = es->t_data_max_q,
        .count = tf->header.count,
        .file_size = tf->size,
        .fp1 = fp1,
        .fp2 = fp2,
    };
    memcpy(dst->entry.filename, cname, sizeof dst->entry.filename);
    dst->tf = *tf;
    dst->owned_tf = 1;
    dst->need_copy = need_copy;
}

/* Verifies (optional), opens, validates grid compatibility, installs a staged temp segment into dfd
 * under its canonical name, records created_names if newly created, and populates *cand_out. */
static int man_finalize_staged_seg(int dfd, const char *tmp_name, const char *label, const char *ds_id, int verify_full,
                                   int *have_grid_io, int64_t *grid_anchor_io, uint32_t *grid_step_io, mode_t mode,
                                   char created_names[MANIFEST_MAX_SEGMENTS][MANIFEST_NAME_MAX], uint32_t *ncreated_io,
                                   struct cand_seg *cand_out, char *err, size_t err_cap)
{
    struct stat tst;
    int rfd = man_openat_reg(dfd, tmp_name, &tst, err, err_cap);
    if (rfd < 0) {
        (void)unlinkat(dfd, tmp_name, 0);
        return -1;
    }
    if (verify_full) {
        struct verify_result vr;
        if (tilefile_verify_fd(rfd, (uint64_t)tst.st_size, &vr) != VERIFY_OK) {
            close(rfd);
            (void)unlinkat(dfd, tmp_name, 0);
            man_set_err(err, err_cap, "%.63s: %.120s", label,
                        vr.message[0] != '\0' ? vr.message : "failed full .gpt2 verification");
            return -1;
        }
    }
    struct tilefile_stat_snap snap;
    man_stat_to_snap(&tst, &snap);
    struct tilefile tf;
    if (tilefile_open_v2_fd(rfd, (uint64_t)tst.st_size, &snap, &tf) != TILEFILE_OK) {
        close(rfd);
        (void)unlinkat(dfd, tmp_name, 0);
        man_set_err(err, err_cap, "%s: failed to open staged .gpt2", label);
        return -1;
    }
    struct gpt2_epoch_slot es;
    int64_t t_ep = 0;
    uint32_t t_step = 0u;
    uint64_t fp1 = 0u, fp2 = 0u;
    if (tf.format != TILEFILE_FORMAT_V2 || !tilefile_has_time(&tf) || !tilefile_epoch_slot_info(&tf, &es) ||
        tilefile_time_info(&tf, &t_ep, NULL, &t_step, NULL) != 0 || tf.header.count == 0u ||
        tilefile_header_fingerprint(&tf, &fp1, &fp2) != 0) {
        tilefile_close(&tf);
        (void)unlinkat(dfd, tmp_name, 0);
        man_set_err(err, err_cap, "%s: must be a non-empty .gpt2 built with --grid A:S", label);
        return -1;
    }
    if (have_grid_io != NULL) {
        if (!*have_grid_io) {
            *have_grid_io = 1;
            *grid_anchor_io = es.grid_anchor;
            *grid_step_io = t_step;
        } else if (es.grid_anchor != *grid_anchor_io || t_step != *grid_step_io) {
            tilefile_close(&tf);
            (void)unlinkat(dfd, tmp_name, 0);
            man_set_err(err, err_cap, "%s: grid (%" PRId64 ":%" PRIu32 ") disagrees with manifest (%" PRId64 ":%" PRIu32 ")",
                        label, es.grid_anchor, t_step, *grid_anchor_io, *grid_step_io);
            return -1;
        }
    }
    char cname[MANIFEST_NAME_MAX];
    if (format_canon_seg_name(ds_id, es.slot_index, fp1, cname, err, err_cap) != 0) {
        tilefile_close(&tf);
        (void)unlinkat(dfd, tmp_name, 0);
        return -1;
    }
    int created = 0;
    if (man_install_staged_seg_at(dfd, tmp_name, gpt2_fd(tf.v2), cname, tf.size, fp1, fp2, mode, &created, err,
                                  err_cap) != 0) {
        if (created)
            (void)unlinkat(dfd, cname, 0);
        tilefile_close(&tf);
        return -1;
    }
    if (created)
        memcpy(created_names[(*ncreated_io)++], cname, sizeof cname);
    cand_fill_from_tf(cand_out, &tf, &es, t_ep, fp1, fp2, cname, 0);
    return 0;
}

static int man_open_dir_lock(const char *path, char ds_id_out[33], int *dfd_out, const char **base_out,
                             int *lock_fd_out, char *err, size_t err_cap)
{
    int dfd = -1;
    const char *base = NULL;
    if (split_dir_base(path, &dfd, &base, err, err_cap) != 0)
        return -1;
    if (ds_id_out != NULL && extract_manifest_id(base, ds_id_out, err, err_cap) != 0) {
        close(dfd);
        return -1;
    }
    int lock_fd = man_dir_lock(dfd, err, err_cap);
    if (lock_fd < 0) {
        close(dfd);
        return -1;
    }
    *dfd_out = dfd;
    *base_out = base;
    *lock_fd_out = lock_fd;
    return 0;
}

int manifest_cmd_add(const char *manifest_path, const char *const *seg_paths, size_t seg_n,
                     struct manifest_commit_info *info_out, char *err, size_t err_cap)
{
    if (seg_n == 0u || seg_n > MANIFEST_MAX_SEGMENTS) {
        man_set_err(err, err_cap, "need 1..%u segments to add", MANIFEST_MAX_SEGMENTS);
        return -1;
    }
    int dfd = -1, lock_fd = -1;
    const char *base = NULL;
    char ds_id[33];
    if (man_open_dir_lock(manifest_path, ds_id, &dfd, &base, &lock_fd, err, err_cap) != 0)
        return -1;

    struct manifest *existing = NULL;
    struct cand_seg *cands = NULL;
    uint32_t nc = 0u, ncreated = 0u;
    int have_grid = 0, rc = -1;
    int64_t grid_anchor = 0;
    uint32_t grid_step = 0u;
    uint64_t next_gen = 1u;
    char created_names[MANIFEST_MAX_SEGMENTS][MANIFEST_NAME_MAX];

    struct stat mst;
    if (fstatat(dfd, base, &mst, AT_SYMLINK_NOFOLLOW) == 0) {
        if (manifest_open_at(dfd, base, NULL, &existing, err, err_cap) != 0)
            goto done;
    } else if (errno != ENOENT) {
        man_set_err(err, err_cap, "%s: %s", manifest_path, strerror(errno));
        goto done;
    }

    cands = sys_calloc(MANIFEST_MAX_SEGMENTS, sizeof *cands);
    if (cands == NULL) {
        man_set_err(err, err_cap, "out of memory");
        goto done;
    }

    if (existing != NULL) {
        if (existing->generation == UINT64_MAX) {
            man_set_err(err, err_cap, "manifest generation overflow");
            goto done;
        }
        if ((size_t)existing->seg_count + seg_n > MANIFEST_MAX_SEGMENTS) {
            man_set_err(err, err_cap, "manifest cannot exceed %u segments", MANIFEST_MAX_SEGMENTS);
            goto done;
        }
        have_grid = 1;
        grid_anchor = existing->grid_anchor;
        grid_step = existing->grid_step;
        next_gen = existing->generation + 1u;
        for (uint32_t i = 0u; i < existing->seg_count; i++)
            cand_fill_from_seg(&cands[nc++], &existing->segs[i], NULL, 0);
    }

    /* Stage each source into dir_fd FIRST, then run full cryptographic/structural verification
     * on that exact staged fd before installing & deriving manifest metadata. */
    for (size_t i = 0u; i < seg_n; i++) {
        if (nc >= MANIFEST_MAX_SEGMENTS) {
            man_set_err(err, err_cap, "manifest cannot exceed %u segments", MANIFEST_MAX_SEGMENTS);
            goto done;
        }
        int sfd;
        do {
            sfd = open(seg_paths[i], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        } while (sfd < 0 && errno == EINTR);
        if (sfd < 0) {
            man_set_err(err, err_cap, "%s: %s", seg_paths[i], strerror(errno));
            goto done;
        }
        struct stat sst;
        if (fstat(sfd, &sst) != 0 || !S_ISREG(sst.st_mode) || sst.st_size < 512) {
            close(sfd);
            man_set_err(err, err_cap, "%s: not a valid regular .gpt2 file", seg_paths[i]);
            goto done;
        }
        mode_t src_mode = (mode_t)(sst.st_mode & 0666);
        char tmp_name[256];
        int stg_rc = man_stage_copy_fd_at(sfd, (uint64_t)sst.st_size, dfd, ds_id, tmp_name, err, err_cap);
        close(sfd);
        if (stg_rc != 0)
            goto done;
        if (man_finalize_staged_seg(dfd, tmp_name, seg_paths[i], ds_id, 1, &have_grid, &grid_anchor, &grid_step,
                                    src_mode, created_names, &ncreated, &cands[nc], err, err_cap) != 0)
            goto done;
        nc++;
    }

    rc = commit_manifest_from_cands(dfd, base, next_gen, grid_anchor, grid_step, cands, nc, info_out, err, err_cap);

done:
    if (rc == -1) {
        for (uint32_t k = 0u; k < ncreated; k++)
            (void)unlinkat(dfd, created_names[k], 0);
    } else if (rc != 0) {
        rc = -1;
    }
    if (cands != NULL) {
        for (uint32_t i = 0u; i < nc; i++) {
            if (cands[i].owned_tf)
                tilefile_close(&cands[i].tf);
        }
        free(cands);
    }
    manifest_close(existing);
    close(lock_fd);
    close(dfd);
    return rc;
}

int manifest_cmd_drop(const char *manifest_path, enum manifest_drop_kind kind, int64_t num_arg, const char *file_arg,
                      struct manifest_commit_info *info_out, uint32_t *dropped_out, char *err, size_t err_cap)
{
    if (dropped_out != NULL)
        *dropped_out = 0u;
    int dfd = -1, lock_fd = -1;
    const char *base = NULL;
    if (man_open_dir_lock(manifest_path, NULL, &dfd, &base, &lock_fd, err, err_cap) != 0)
        return -1;
    struct manifest *m = NULL;
    struct cand_seg *cands = NULL;
    int rc = -1;
    if (manifest_open_at(dfd, base, NULL, &m, err, err_cap) != 0)
        goto done;
    if (m->generation == UINT64_MAX) {
        man_set_err(err, err_cap, "manifest generation overflow");
        goto done;
    }
    cands = sys_calloc(MANIFEST_MAX_SEGMENTS, sizeof *cands);
    if (cands == NULL) {
        man_set_err(err, err_cap, "out of memory");
        goto done;
    }

    uint32_t kept = 0u, dropped = 0u;
    for (uint32_t i = 0u; i < m->seg_count; i++) {
        const struct manifest_seg *s = &m->segs[i];
        int drop = 0;
        if (kind == MANIFEST_DROP_BEFORE)
            drop = (s->t_data_max_q < num_arg);
        else if (kind == MANIFEST_DROP_SLOT)
            drop = (s->slot_index == num_arg);
        else if (kind == MANIFEST_DROP_FILE)
            drop = (file_arg != NULL && strcmp(s->filename, file_arg) == 0);
        if (drop) {
            dropped++;
            continue;
        }
        cand_fill_from_seg(&cands[kept++], s, NULL, 0);
    }

    if (dropped == 0u) {
        man_set_err(err, err_cap, "no segments matched drop criteria");
    } else if (kept == 0u) {
        man_set_err(err, err_cap, "cannot drop all segments (manifest requires at least 1 segment)");
    } else {
        rc = commit_manifest_from_cands(dfd, base, m->generation + 1u, m->grid_anchor, m->grid_step, cands, kept,
                                        info_out, err, err_cap);
        if (rc == 0 && dropped_out != NULL)
            *dropped_out = dropped;
        else if (rc != 0)
            rc = -1;
    }
done:
    free(cands);
    manifest_close(m);
    close(lock_fd);
    close(dfd);
    return rc;
}

static int is_owned_segment_file(const char *ds_id, const char *name)
{
    size_t idlen = strlen(ds_id);
    size_t nlen = strlen(name);
    if (nlen < idlen + 25u || strncmp(name, ds_id, idlen) != 0 || name[idlen] != '.' || name[idlen + 1u] != 's')
        return 0;
    if (strcmp(name + nlen - 5u, ".gpt2") != 0)
        return 0;
    size_t pos = idlen + 2u;
    if (name[pos] == '-')
        pos++;
    size_t dig_start = pos;
    while (pos < nlen && name[pos] >= '0' && name[pos] <= '9')
        pos++;
    if (pos == dig_start || pos >= nlen || name[pos] != '.')
        return 0;
    pos++;
    if (pos + 16u + 5u != nlen)
        return 0;
    for (size_t k = 0u; k < 16u; k++) {
        char c = name[pos + k];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return 0;
    }
    return 1;
}

static int is_six_alnum(const char *s)
{
    for (int k = 0; k < 6; k++) {
        char c = s[k];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')))
            return 0;
    }
    return s[6] == '\0';
}

static int is_owned_tmp_file(const char *ds_id, const char *name)
{
    size_t idlen = strlen(ds_id);
    if (strncmp(name, ds_id, idlen) != 0)
        return 0;
    const char *rest = name + idlen;
    if (strncmp(rest, ".mtmp-", 6u) == 0)
        return is_six_alnum(rest + 6);
    if (strncmp(rest, ".gpsm.mtmp-", 11u) == 0)
        return is_six_alnum(rest + 11);
    const char *mp = strstr(rest, ".mtmp-");
    if (mp != NULL && is_six_alnum(mp + 6)) {
        size_t base_len = (size_t)(mp - name);
        if (base_len < MANIFEST_NAME_MAX) {
            char base_seg[MANIFEST_NAME_MAX];
            memcpy(base_seg, name, base_len);
            base_seg[base_len] = '\0';
            if (is_owned_segment_file(ds_id, base_seg))
                return 1;
        }
    }
    return 0;
}

struct gc_ref {
    char name[MANIFEST_NAME_MAX];
    int has_stat;
    uint64_t dev;
    uint64_t ino;
};

static int gc_collect_manifest_refs(int dfd, const char *mname, struct gc_ref **refs_io, size_t *n_io, size_t *cap_io,
                                    char *err, size_t err_cap)
{
    struct stat mst;
    int mfd = man_openat_reg(dfd, mname, &mst, err, err_cap);
    if (mfd < 0)
        return -1;
    if ((uint64_t)mst.st_size < MANIFEST_HEADER_SIZE + MANIFEST_ENTRY_SIZE ||
        (uint64_t)mst.st_size > MANIFEST_MAX_FILE_SIZE) {
        close(mfd);
        man_set_err(err, err_cap, "cannot inspect peer manifest %s (invalid size); refusing gc", mname);
        return -1;
    }
    unsigned char buf[MANIFEST_MAX_FILE_SIZE];
    size_t mlen = (size_t)mst.st_size;
    int prc = man_pread_exact(mfd, buf, mlen, 0u);
    close(mfd);
    if (prc != 0) {
        man_set_err(err, err_cap, "cannot read peer manifest %s; refusing gc", mname);
        return -1;
    }
    struct manifest_wire w;
    if (manifest_parse_buf(buf, mlen, &w, err, err_cap) != 0) {
        man_set_err(err, err_cap, "peer manifest %s is invalid; refusing gc", mname);
        return -1;
    }
    for (uint32_t i = 0u; i < w.seg_count; i++) {
        if (*n_io >= *cap_io) {
            size_t ncap = *cap_io == 0u ? 64u : (*cap_io * 2u);
            struct gc_ref *next = sys_realloc(*refs_io, ncap * sizeof *next);
            if (next == NULL) {
                man_set_err(err, err_cap, "out of memory");
                return -1;
            }
            *refs_io = next;
            *cap_io = ncap;
        }
        struct gc_ref *gr = &(*refs_io)[(*n_io)++];
        memset(gr, 0, sizeof *gr);
        memcpy(gr->name, w.entries[i].filename, MANIFEST_NAME_MAX);
        struct stat rst;
        if (fstatat(dfd, gr->name, &rst, AT_SYMLINK_NOFOLLOW) == 0) {
            gr->has_stat = 1;
            gr->dev = (uint64_t)rst.st_dev;
            gr->ino = (uint64_t)rst.st_ino;
        }
    }
    return 0;
}

static int gc_scan_dir_refs(int dfd, DIR *dir, struct gc_ref **refs_out, size_t *nrefs_out, char *err, size_t err_cap)
{
    struct gc_ref *refs = NULL;
    size_t nrefs = 0u, refs_cap = 0u;
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(dir);
        if (de == NULL) {
            if (errno != 0) {
                free(refs);
                man_set_err(err, err_cap, "readdir failed (%s)", strerror(errno));
                return -1;
            }
            break;
        }
        size_t nl = strlen(de->d_name);
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0 || nl < 6u ||
            strcmp(de->d_name + nl - 5u, ".gpsm") != 0)
            continue;
        if (gc_collect_manifest_refs(dfd, de->d_name, &refs, &nrefs, &refs_cap, err, err_cap) != 0) {
            free(refs);
            return -1;
        }
    }
    *refs_out = refs;
    *nrefs_out = nrefs;
    return 0;
}

static int gc_ref_matches(const struct gc_ref *refs, size_t nrefs, const char *name, int has_st, const struct stat *st)
{
    for (size_t i = 0u; i < nrefs; i++) {
        if (strcmp(refs[i].name, name) == 0 ||
            (has_st && refs[i].has_stat && refs[i].dev == (uint64_t)st->st_dev && refs[i].ino == (uint64_t)st->st_ino))
            return 1;
    }
    return 0;
}

int manifest_cmd_gc(const char *manifest_path, int dry_run, uint32_t *removed_out, uint32_t *kept_out, char *err,
                    size_t err_cap)
{
    if (removed_out != NULL)
        *removed_out = 0u;
    if (kept_out != NULL)
        *kept_out = 0u;
    int dfd = -1, lock_fd = -1;
    const char *base = NULL;
    char ds_id[33];
    if (dry_run) {
        if (split_dir_base(manifest_path, &dfd, &base, err, err_cap) != 0)
            return -1;
        if (extract_manifest_id(base, ds_id, err, err_cap) != 0) {
            close(dfd);
            return -1;
        }
    } else if (man_open_dir_lock(manifest_path, ds_id, &dfd, &base, &lock_fd, err, err_cap) != 0) {
        return -1;
    }
    struct manifest *m = NULL;
    DIR *dir = NULL;
    struct gc_ref *refs = NULL;
    int rc = -1;
    if (manifest_open_at(dfd, base, NULL, &m, err, err_cap) != 0)
        goto done;
    int scan_fd = dup(dfd);
    if (scan_fd < 0) {
        man_set_err(err, err_cap, "dup failed (%s)", strerror(errno));
        goto done;
    }
    dir = fdopendir(scan_fd);
    if (dir == NULL) {
        man_set_err(err, err_cap, "fdopendir failed (%s)", strerror(errno));
        close(scan_fd);
        goto done;
    }

    size_t nrefs = 0u;
    if (gc_scan_dir_refs(dfd, dir, &refs, &nrefs, err, err_cap) != 0)
        goto done;

    /* Pass 2: unlink ONLY unreferenced owned segments and stale owned .mtmp-XXXXXX files. */
    rewinddir(dir);
    uint32_t removed = 0u;
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(dir);
        if (de == NULL) {
            if (errno != 0) {
                man_set_err(err, err_cap, "readdir failed (%s)", strerror(errno));
                goto done;
            }
            break;
        }
        int is_seg = is_owned_segment_file(ds_id, de->d_name);
        int is_tmp = !is_seg && is_owned_tmp_file(ds_id, de->d_name);
        if (!is_seg && !is_tmp)
            continue;
        struct stat st;
        if (fstatat(dfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode))
            continue;
        if (gc_ref_matches(refs, nrefs, de->d_name, 1, &st))
            continue;
        if (!dry_run && unlinkat(dfd, de->d_name, 0) != 0) {
            man_set_err(err, err_cap, "unlink %s failed (%s)", de->d_name, strerror(errno));
            goto done;
        }
        removed++;
    }
    if (!dry_run && removed > 0u && man_sync_dir_checked(dfd, "gc", err, err_cap) != 0)
        goto done;
    if (removed_out != NULL)
        *removed_out = removed;
    if (kept_out != NULL)
        *kept_out = m->seg_count;
    rc = 0;
done:
    free(refs);
    if (dir != NULL)
        closedir(dir);
    manifest_close(m);
    if (lock_fd >= 0)
        close(lock_fd);
    close(dfd);
    return rc;
}

int manifest_dir_refuses_clobber(int dir_fd, const char *base_name, char *err, size_t err_cap)
{
    if (base_name == NULL || base_name[0] == '\0')
        return -1;
    size_t bl = strlen(base_name);
    if (bl >= 5u && strcmp(base_name + bl - 5u, ".gpsm") == 0) {
        man_set_err(err, err_cap, "refusing to overwrite manifest %s", base_name);
        return 1;
    }
    struct stat out_st;
    int has_out = (fstatat(dir_fd, base_name, &out_st, AT_SYMLINK_NOFOLLOW) == 0);
    int scan_fd = dup(dir_fd);
    if (scan_fd < 0) {
        man_set_err(err, err_cap, "dup failed (%s)", strerror(errno));
        return -1;
    }
    DIR *dir = fdopendir(scan_fd);
    if (dir == NULL) {
        man_set_err(err, err_cap, "fdopendir failed (%s)", strerror(errno));
        close(scan_fd);
        return -1;
    }
    struct gc_ref *refs = NULL;
    size_t nrefs = 0u;
    int rc = gc_scan_dir_refs(dir_fd, dir, &refs, &nrefs, err, err_cap);
    closedir(dir);
    if (rc == 0 && gc_ref_matches(refs, nrefs, base_name, has_out, &out_st)) {
        man_set_err(err, err_cap, "refusing to overwrite live manifest segment %s", base_name);
        rc = 1;
    }
    free(refs);
    return rc;
}

/* ---- Streaming M-Way .gpt2 Compaction & Merge ---- */

struct merge_src {
    const struct tilefile *tf;
    struct gpt2_cursor *cur;
    struct wm_cursor *wcur;
    int64_t t_epoch;
    uint32_t t_step;
    uint64_t total_blocks;
    uint64_t next_block;
    uint64_t keys[FOR64_SUPER];
    uint16_t bkts[FOR64_SUPER];
    size_t have;
    size_t pos;
};

static int merge_src_refill(struct merge_src *s, int timed)
{
    s->pos = 0u;
    s->have = 0u;
    if (s->next_block >= s->total_blocks)
        return 0;
    uint64_t blk = s->next_block;
    if (gpt2_read_block_keys(s->cur, blk, s->keys, &s->have) != 0)
        return -1;
    if (timed && s->have > 0u) {
        uint64_t a = blk * FOR64_SUPER;
        if (wm_extract(s->wcur, a, a + (uint64_t)s->have, s->bkts) != 0)
            return -1;
    }
    s->next_block++;
    return 0;
}

static int64_t merge_src_ts(const struct merge_src *s)
{
    return (int64_t)((uint64_t)s->t_epoch + (uint64_t)s->bkts[s->pos] * (uint64_t)s->t_step);
}

static int merge_src_lt(const struct merge_src *a, const struct merge_src *b, int timed)
{
    uint64_t ka = a->keys[a->pos], kb = b->keys[b->pos];
    if (ka != kb)
        return ka < kb;
    return timed && merge_src_ts(a) < merge_src_ts(b);
}

static void merge_heap_sift(size_t *heap, size_t n, const struct merge_src *srcs, int timed, size_t i)
{
    for (;;) {
        size_t sm = i, l = 2u * i + 1u, r = l + 1u;
        if (l < n && merge_src_lt(&srcs[heap[l]], &srcs[heap[sm]], timed))
            sm = l;
        if (r < n && merge_src_lt(&srcs[heap[r]], &srcs[heap[sm]], timed))
            sm = r;
        if (sm == i)
            return;
        size_t t = heap[i];
        heap[i] = heap[sm];
        heap[sm] = t;
        i = sm;
    }
}

struct merge_tmp_ctx {
    int dfd;
};

static FILE *merge_open_tmp(void *ctx)
{
    const struct merge_tmp_ctx *tc = ctx;
    if (tc == NULL || tc->dfd < 0)
        return sys_tmpfile();
    char tmp_name[128];
    int fd = man_create_tmp_at(tc->dfd, "gpstiles-wm", tmp_name, sizeof tmp_name);
    if (fd < 0)
        return NULL;
    if (unlinkat(tc->dfd, tmp_name, 0) != 0) {
        close(fd);
        return NULL;
    }
    FILE *fp = sys_fdopen(fd, "w+b");
    if (fp == NULL)
        close(fd);
    return fp;
}

/* Streams `n_in` open v2 .gpt2 files directly into an open seekable `out_fp` (zero external sort). */
static MAN_NOINLINE int merge_gpt2_stream(const struct tilefile *const *tfs, size_t n_in, FILE *out_fp,
                                          int default_tmp_dfd, const struct manifest_merge_opts *opts, int force_slot,
                                          int64_t slot_anchor, uint32_t slot_step, int64_t slot_idx,
                                          struct build_header *hdr_out, char *err, size_t err_cap)
{
    if (n_in == 0u) {
        man_set_err(err, err_cap, "no inputs to merge");
        return -1;
    }
    int timed = tilefile_has_time(tfs[0]);
    if (!timed && (force_slot || (opts != NULL && opts->has_grid))) {
        man_set_err(err, err_cap, "--grid requires timed .gpt2 inputs");
        return -1;
    }
    uint64_t total_points = 0u;
    int have_tb = 0;
    int64_t t_min_q_all = 0, t_max_q_all = 0;
    int64_t raw_t_min_all = 0, raw_t_max_all = 0;
    int64_t common_ep = 0, common_anchor = 0;
    uint32_t common_step = 0u;
    int all_same_step = 1, all_same_phase = 1, all_epoch_slot = 1, all_same_anchor = 1;

    for (size_t i = 0u; i < n_in; i++) {
        if (tfs[i]->format != TILEFILE_FORMAT_V2) {
            man_set_err(err, err_cap, "merge requires v2 .gpt2 inputs");
            return -1;
        }
        if (tilefile_has_time(tfs[i]) != timed) {
            man_set_err(err, err_cap, "cannot mix timed and untimed .gpt2 inputs in merge");
            return -1;
        }
        if (tfs[i]->header.count > UINT64_MAX - total_points) {
            man_set_err(err, err_cap, "merged point count overflow");
            return -1;
        }
        total_points += tfs[i]->header.count;
        if (timed && tfs[i]->header.count > 0u) {
            const struct wm_index *wm = tilefile_wm(tfs[i]);
            const struct wm_params *wp = wm != NULL ? wm_get_params(wm) : NULL;
            struct gpt2_epoch_slot es;
            int64_t ep = 0, tmax_q = 0;
            uint32_t stp = 0u;
            tilefile_time_info(tfs[i], &ep, &tmax_q, &stp, NULL);
            int is_es = tilefile_epoch_slot_info(tfs[i], &es);
            int64_t tmin_q = is_es ? es.t_data_min_q : ep;
            int64_t rmin = is_es ? es.t_data_min : (wp != NULL ? wp->t_min : tmin_q);
            int64_t rmax = wp != NULL ? wp->t_max : tmax_q;
            if (!is_es)
                all_epoch_slot = 0;
            if (!have_tb) {
                t_min_q_all = tmin_q;
                t_max_q_all = tmax_q;
                raw_t_min_all = rmin;
                raw_t_max_all = rmax;
                common_ep = ep;
                common_step = stp;
                if (is_es)
                    common_anchor = es.grid_anchor;
                have_tb = 1;
            } else {
                if (tmin_q < t_min_q_all)
                    t_min_q_all = tmin_q;
                if (tmax_q > t_max_q_all)
                    t_max_q_all = tmax_q;
                if (rmin < raw_t_min_all)
                    raw_t_min_all = rmin;
                if (rmax > raw_t_max_all)
                    raw_t_max_all = rmax;
                if (stp != common_step) {
                    all_same_step = 0;
                    all_same_phase = 0;
                } else {
                    uint64_t diff = ep >= common_ep ? (uint64_t)ep - (uint64_t)common_ep
                                                    : (uint64_t)common_ep - (uint64_t)ep;
                    if (diff % (uint64_t)common_step != 0u)
                        all_same_phase = 0;
                }
                if (is_es && es.grid_anchor != common_anchor)
                    all_same_anchor = 0;
            }
        }
    }

    int own_tmp_dfd = -1;
    int tmp_dfd = default_tmp_dfd;
    if (opts != NULL && opts->tmp_dir != NULL && opts->tmp_dir[0] != '\0') {
        do {
            own_tmp_dfd = open(opts->tmp_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        } while (own_tmp_dfd < 0 && errno == EINTR);
        if (own_tmp_dfd < 0) {
            man_set_err(err, err_cap, "--tmp %s: %s", opts->tmp_dir, strerror(errno));
            return -1;
        }
        tmp_dfd = own_tmp_dfd;
    }

    struct wm_params wm_p;
    const struct wm_params *wm_ptr = NULL;
    int write_slot = 0;
    int64_t out_anchor = 0, out_slot = 0, out_t_data_min = t_min_q_all;
    if (timed && total_points > 0u) {
        if (force_slot || (opts != NULL && opts->has_grid)) {
            int64_t target_anchor = force_slot ? slot_anchor : opts->grid_anchor;
            uint32_t target_step = force_slot ? slot_step : opts->grid_step;
            int64_t ep = 0, target_slot = slot_idx;
            if (force_slot) {
                if (gpt2_slot_epoch(target_anchor, target_step, target_slot, &ep) != 0 || t_min_q_all < ep ||
                    ((uint64_t)t_max_q_all - (uint64_t)ep) / target_step > 65535u) {
                    if (own_tmp_dfd >= 0)
                        close(own_tmp_dfd);
                    man_set_err(err, err_cap, "merged time range does not fit inside target epoch slot");
                    return -1;
                }
            } else {
                int64_t smax = 0;
                if (gpt2_compute_epoch_slot(target_anchor, target_step, t_min_q_all, &target_slot, &ep) != 0 ||
                    gpt2_compute_epoch_slot(target_anchor, target_step, t_max_q_all, &smax, NULL) != 0 ||
                    target_slot != smax) {
                    if (own_tmp_dfd >= 0)
                        close(own_tmp_dfd);
                    man_set_err(err, err_cap, "merged inputs span multiple slots on requested --grid");
                    return -1;
                }
            }
            int64_t out_tmax = t_max_q_all;
            int same_grid = (all_epoch_slot && all_same_step && all_same_anchor && common_step == target_step &&
                             common_anchor == target_anchor);
            if (same_grid && raw_t_max_all >= t_max_q_all && raw_t_max_all <= IMPORT_TIME_MAX &&
                ((uint64_t)raw_t_max_all - (uint64_t)ep) / target_step ==
                    ((uint64_t)t_max_q_all - (uint64_t)ep) / target_step)
                out_tmax = raw_t_max_all;
            if (same_grid && raw_t_min_all >= t_min_q_all && raw_t_min_all <= out_tmax &&
                ((uint64_t)raw_t_min_all - (uint64_t)ep) / target_step ==
                    ((uint64_t)t_min_q_all - (uint64_t)ep) / target_step)
                out_t_data_min = raw_t_min_all;
            uint32_t mb = (uint32_t)(((uint64_t)out_tmax - (uint64_t)ep) / target_step);
            wm_p = (struct wm_params){
                .t_min = ep,
                .t_max = out_tmax,
                .t_epoch = ep,
                .t_step = target_step,
                .wm_bits = bit_width_u64(mb),
                .max_bucket = mb,
            };
            wm_ptr = &wm_p;
            write_slot = 1;
            out_anchor = target_anchor;
            out_slot = target_slot;
        } else {
            if (!all_same_step || !all_same_phase) {
                if (own_tmp_dfd >= 0)
                    close(own_tmp_dfd);
                man_set_err(err, err_cap,
                            "inputs have different time steps or epoch phases; pass --grid A:S to requantize explicitly");
                return -1;
            }
            if (wm_choose_params(t_min_q_all, t_max_q_all, common_step, &wm_p, NULL) != 0) {
                if (own_tmp_dfd >= 0)
                    close(own_tmp_dfd);
                man_set_err(err, err_cap,
                            "merged span exceeds 65,536 buckets at step %" PRIu32
                            "s; pass --grid A:S with a larger step or keep a .gpsm manifest",
                            common_step);
                return -1;
            }
            wm_ptr = &wm_p;
        }
    }

    struct merge_tmp_ctx tctx = {.dfd = tmp_dfd};
    struct wm_tmp_factory tfac = {.open = merge_open_tmp, .ctx = &tctx};
    uint64_t mem_budget = (opts != NULL && opts->mem_bytes > 0u) ? opts->mem_bytes : (256u * 1024u * 1024u);
    struct gpt2_writer *w = NULL;
    enum build_status bst = gpt2_writer_start_timed(out_fp, total_points, 0u, wm_ptr, &tfac, mem_budget, &w);
    if (bst != BUILD_OK) {
        if (own_tmp_dfd >= 0)
            close(own_tmp_dfd);
        man_set_err(err, err_cap, "failed starting .gpt2 merge writer");
        return -1;
    }
    if (write_slot)
        gpt2_writer_set_epoch_slot(w, out_anchor, out_slot, out_t_data_min);

    struct merge_src *srcs = sys_calloc(n_in, sizeof *srcs);
    size_t *heap = sys_calloc(n_in, sizeof *heap);
    uint64_t *hx = sys_calloc(MAN_HIST_BUCKETS, sizeof *hx);
    uint64_t *hy = sys_calloc(MAN_HIST_BUCKETS, sizeof *hy);
    int rc = -1;
    if (srcs == NULL || heap == NULL || hx == NULL || hy == NULL) {
        man_set_err(err, err_cap, "out of memory allocating merge state");
        goto cleanup;
    }

    size_t hn = 0u;
    for (size_t i = 0u; i < n_in; i++) {
        srcs[i].tf = tfs[i];
        srcs[i].cur = gpt2_cursor_new(tfs[i]->v2);
        if (srcs[i].cur == NULL) {
            man_set_err(err, err_cap, "out of memory");
            goto cleanup;
        }
        if (timed) {
            const struct wm_index *wm = tilefile_wm(tfs[i]);
            const struct wm_params *wp = wm_get_params(wm);
            srcs[i].t_epoch = wp->t_epoch;
            srcs[i].t_step = wp->t_step;
            srcs[i].wcur = wm_cursor_new(wm);
            if (srcs[i].wcur == NULL) {
                man_set_err(err, err_cap, "out of memory");
                goto cleanup;
            }
        }
        srcs[i].total_blocks = gpt2_block_count(tfs[i]->v2);
        if (merge_src_refill(&srcs[i], timed) != 0) {
            man_set_err(err, err_cap, "corrupt input .gpt2 while merging");
            goto cleanup;
        }
        if (srcs[i].have > 0u)
            heap[hn++] = i;
    }
    for (size_t i = hn / 2u; i-- > 0u;)
        merge_heap_sift(heap, hn, srcs, timed, i);

    struct build_header ghdr;
    memset(&ghdr, 0, sizeof ghdr);
    uint64_t pixel[GEO_MAX_ZOOM + 1];
    uint64_t same[GEO_MAX_ZOOM + 1];
    memset(pixel, 0, sizeof pixel);
    memset(same, 0, sizeof same);

    while (hn > 0u) {
        struct merge_src *s = &srcs[heap[0]];
        uint64_t code = s->keys[s->pos];
        int64_t ts = timed ? merge_src_ts(s) : 0;
        s->pos++;

        uint32_t x = 0u, y = 0u;
        geo_split(code, &x, &y);
        if (ghdr.count == 0u) {
            ghdr.min_x = ghdr.max_x = x;
            ghdr.min_y = ghdr.max_y = y;
        } else {
            if (x < ghdr.min_x)
                ghdr.min_x = x;
            if (x > ghdr.max_x)
                ghdr.max_x = x;
            if (y < ghdr.min_y)
                ghdr.min_y = y;
            if (y > ghdr.max_y)
                ghdr.max_y = y;
        }
        hx[x >> 16]++;
        hy[y >> 16]++;
        for (unsigned z = 0u; z <= GEO_MAX_ZOOM; z++) {
            uint64_t px = code >> (48u - 2u * z);
            if (ghdr.count > 0u && px == pixel[z]) {
                same[z]++;
            } else {
                pixel[z] = px;
                same[z] = 1u;
            }
            if (same[z] > ghdr.max_pixel_count[z])
                ghdr.max_pixel_count[z] = same[z];
        }
        ghdr.count++;

        if (wm_ptr != NULL) {
            bst = gpt2_writer_push_timed(w, code, wm_bucket_of(wm_ptr, ts));
        } else {
            bst = gpt2_writer_push(w, code);
        }
        if (bst != BUILD_OK) {
            man_set_err(err, err_cap, "failed writing merged .gpt2 points");
            goto cleanup;
        }

        if (s->pos == s->have) {
            if (merge_src_refill(s, timed) != 0) {
                man_set_err(err, err_cap, "corrupt input .gpt2 while merging");
                goto cleanup;
            }
            if (s->have == 0u)
                heap[0] = heap[--hn];
        }
        if (hn > 0u)
            merge_heap_sift(heap, hn, srcs, timed, 0u);
    }

    if (ghdr.count > 0u) {
        uint64_t cut = ghdr.count / 20u;
        ghdr.view_min_x = man_bucket_of_rank(hx, cut) << 16;
        ghdr.view_min_y = man_bucket_of_rank(hy, cut) << 16;
        ghdr.view_max_x = (man_bucket_of_rank(hx, ghdr.count - 1u - cut) << 16) | 0xFFFFu;
        ghdr.view_max_y = (man_bucket_of_rank(hy, ghdr.count - 1u - cut) << 16) | 0xFFFFu;
    }
    if (gpt2_writer_finish(w, &ghdr) != BUILD_OK) {
        man_set_err(err, err_cap, "failed finalizing merged .gpt2");
        goto cleanup;
    }
    if (hdr_out != NULL)
        *hdr_out = ghdr;
    rc = 0;

cleanup:
    if (srcs != NULL) {
        for (size_t i = 0u; i < n_in; i++) {
            wm_cursor_free(srcs[i].wcur);
            gpt2_cursor_free(srcs[i].cur);
        }
        free(srcs);
    }
    free(heap);
    free(hx);
    free(hy);
    gpt2_writer_free(w);
    if (own_tmp_dfd >= 0)
        close(own_tmp_dfd);
    return rc;
}

int manifest_cmd_merge_compact(const char *in_manifest, const char *out_manifest,
                               const struct manifest_merge_opts *opts, struct manifest_commit_info *info_out,
                               uint32_t *before_segs_out, char *err, size_t err_cap)
{
    const char *dst_path = out_manifest != NULL ? out_manifest : in_manifest;
    int in_dfd = -1, dst_dfd = -1, own_in_dfd = 0;
    const char *in_base = NULL, *dst_base = NULL;
    int same_dir = 0;
    if (strcmp(in_manifest, dst_path) == 0) {
        /* In-place compaction: open parent directory ONCE so replacement cannot split in/dst. */
        if (split_dir_base(dst_path, &dst_dfd, &dst_base, err, err_cap) != 0)
            return -1;
        in_dfd = dst_dfd;
        in_base = dst_base;
        same_dir = 1;
    } else {
        if (split_dir_base(in_manifest, &in_dfd, &in_base, err, err_cap) != 0)
            return -1;
        own_in_dfd = 1;
        if (split_dir_base(dst_path, &dst_dfd, &dst_base, err, err_cap) != 0) {
            close(in_dfd);
            return -1;
        }
        struct stat in_dst, dst_dst;
        if (fstat(in_dfd, &in_dst) != 0 || fstat(dst_dfd, &dst_dst) != 0) {
            man_set_err(err, err_cap, "fstat manifest directory failed (%s)", strerror(errno));
            close(dst_dfd);
            close(in_dfd);
            return -1;
        }
        same_dir = (in_dst.st_dev == dst_dst.st_dev && in_dst.st_ino == dst_dst.st_ino);
    }
    char ds_id[33];
    if (extract_manifest_id(dst_base, ds_id, err, err_cap) != 0) {
        close(dst_dfd);
        if (own_in_dfd)
            close(in_dfd);
        return -1;
    }

    /* Lock only the writable destination directory (read-only input mounts remain compactable out-of-place). */
    int lock1 = -1;
    struct manifest *m = NULL;
    struct cand_seg *cands = NULL;
    int rc = -1;
    uint32_t nc = 0u, ncreated = 0u;
    char created_names[MANIFEST_MAX_SEGMENTS][MANIFEST_NAME_MAX];

    lock1 = man_dir_lock(dst_dfd, err, err_cap);
    if (lock1 < 0)
        goto done;

    /* Open input strictly through the pinned directory fd (dst_dfd when same_dir!). */
    if (manifest_open_at(same_dir ? dst_dfd : in_dfd, in_base, NULL, &m, err, err_cap) != 0)
        goto done;
    if (before_segs_out != NULL)
        *before_segs_out = m->seg_count;

    /* Determine monotonic destination generation under the destination directory lock. */
    uint64_t next_gen = 1u;
    struct stat existing_dst_st;
    if (same_dir && strcmp(in_base, dst_base) == 0) {
        if (m->generation == UINT64_MAX) {
            man_set_err(err, err_cap, "manifest generation overflow");
            goto done;
        }
        next_gen = m->generation + 1u;
    } else if (fstatat(dst_dfd, dst_base, &existing_dst_st, AT_SYMLINK_NOFOLLOW) == 0) {
        struct manifest *dst_existing = NULL;
        if (manifest_open_at(dst_dfd, dst_base, NULL, &dst_existing, err, err_cap) != 0)
            goto done;
        uint64_t dg = dst_existing->generation;
        manifest_close(dst_existing);
        if (dg == UINT64_MAX) {
            man_set_err(err, err_cap, "destination manifest generation overflow");
            goto done;
        }
        next_gen = dg + 1u;
    } else if (errno != ENOENT) {
        man_set_err(err, err_cap, "%s: %s", dst_path, strerror(errno));
        goto done;
    }

    cands = sys_calloc(MANIFEST_MAX_SEGMENTS, sizeof *cands);
    if (cands == NULL) {
        man_set_err(err, err_cap, "out of memory");
        goto done;
    }

    mode_t base_mode = man_default_mode();
    {
        struct stat mst;
        if (m->manifest_fd >= 0 && fstat(m->manifest_fd, &mst) == 0)
            base_mode = (mode_t)(mst.st_mode & 0666);
    }
    uint32_t i = 0u;
    while (i < m->seg_count) {
        uint32_t j = i + 1u;
        while (j < m->seg_count && m->segs[j].slot_index == m->segs[i].slot_index)
            j++;
        if (j - i == 1u) {
            const struct manifest_seg *s = &m->segs[i];
            char cname[MANIFEST_NAME_MAX];
            if (format_canon_seg_name(ds_id, s->slot_index, s->fp1, cname, err, err_cap) != 0)
                goto done;
            cand_fill_from_seg(&cands[nc++], s, cname, (!same_dir || strcmp(cname, s->filename) != 0));
        } else {
            const struct tilefile *grp[MANIFEST_MAX_SEGMENTS];
            mode_t seg_mode = base_mode;
            for (uint32_t k = i; k < j; k++) {
                grp[k - i] = &m->segs[k].tf;
                struct stat sst;
                if (m->segs[k].tf.v2 != NULL && fstat(gpt2_fd(m->segs[k].tf.v2), &sst) == 0)
                    seg_mode &= (mode_t)(sst.st_mode & 0666);
            }
            if ((seg_mode & 0600) == 0)
                seg_mode |= 0600;
            char tmp_name[256];
            int tfd = man_create_tmp_at(dst_dfd, ds_id, tmp_name, sizeof tmp_name);
            if (tfd < 0) {
                man_set_err(err, err_cap, "cannot create compaction temp file (%s)", strerror(errno));
                goto done;
            }
            FILE *tfp = sys_fdopen(tfd, "w+b");
            if (tfp == NULL) {
                int e = errno;
                close(tfd);
                (void)unlinkat(dst_dfd, tmp_name, 0);
                man_set_err(err, err_cap, "fdopen failed (%s)", strerror(e));
                goto done;
            }
            struct build_header chdr;
            int mrc = merge_gpt2_stream(grp, (size_t)(j - i), tfp, dst_dfd, opts, 1, m->grid_anchor, m->grid_step,
                                        m->segs[i].slot_index, &chdr, err, err_cap);
            int ok = (mrc == 0) && (sys_fflush(tfp) == 0) && (man_sync_fd(fileno(tfp)) == 0);
            if (sys_fclose(tfp) != 0)
                ok = 0;
            if (!ok) {
                (void)unlinkat(dst_dfd, tmp_name, 0);
                if (err != NULL && err[0] == '\0')
                    man_set_err(err, err_cap, "failed flushing compacted segment");
                goto done;
            }
            if (man_finalize_staged_seg(dst_dfd, tmp_name, "compacted segment", ds_id, 0, NULL, NULL, NULL, seg_mode,
                                        created_names, &ncreated, &cands[nc], err, err_cap) != 0)
                goto done;
            nc++;
        }
        i = j;
    }

    rc = commit_manifest_from_cands(dst_dfd, dst_base, next_gen, m->grid_anchor, m->grid_step, cands, nc, info_out, err,
                                    err_cap);

done:
    if (rc == -1) {
        /* Unlink ONLY segments newly installed by this invocation when manifest rename did NOT commit. */
        for (uint32_t k = 0u; k < ncreated; k++)
            (void)unlinkat(dst_dfd, created_names[k], 0);
    } else if (rc != 0) {
        rc = -1;
    }
    if (cands != NULL) {
        for (uint32_t k = 0u; k < nc; k++) {
            if (cands[k].owned_tf)
                tilefile_close(&cands[k].tf);
        }
        free(cands);
    }
    manifest_close(m);
    if (lock1 >= 0)
        close(lock1);
    close(dst_dfd);
    if (own_in_dfd)
        close(in_dfd);
    return rc;
}

static int man_out_aliases_inputs(int out_dfd, const char *out_base, const char *out_gpt2,
                                  struct manifest *const *mans, size_t mans_n, const struct tilefile *const *tfs,
                                  size_t tfs_n, char *err, size_t err_cap)
{
    struct stat st;
    if (fstatat(out_dfd, out_base, &st, AT_SYMLINK_NOFOLLOW) != 0)
        return 0;
    for (size_t i = 0u; i < mans_n; i++) {
        if (mans[i]->manifest_stat.valid && (uint64_t)st.st_dev == mans[i]->manifest_stat.dev &&
            (uint64_t)st.st_ino == mans[i]->manifest_stat.ino) {
            man_set_err(err, err_cap, "refusing to overwrite input manifest %s", out_gpt2);
            return -1;
        }
    }
    for (size_t i = 0u; i < tfs_n; i++) {
        if (tfs[i]->open_stat.valid && (uint64_t)st.st_dev == tfs[i]->open_stat.dev &&
            (uint64_t)st.st_ino == tfs[i]->open_stat.ino) {
            man_set_err(err, err_cap, "refusing to overwrite input segment %s", out_gpt2);
            return -1;
        }
    }
    return 0;
}

int manifest_cmd_merge_to_gpt2(const char *const *inputs, size_t input_n, const char *out_gpt2,
                               const struct manifest_merge_opts *opts, uint64_t *points_out, uint64_t *bytes_out,
                               char *err, size_t err_cap)
{
    if (input_n == 0u || out_gpt2 == NULL) {
        man_set_err(err, err_cap, "missing merge inputs or -o output");
        return -1;
    }
    int out_dfd = -1;
    const char *out_base = NULL;
    if (split_dir_base(out_gpt2, &out_dfd, &out_base, err, err_cap) != 0)
        return -1;

    struct manifest *opened_mans[MANIFEST_MAX_SEGMENTS];
    size_t opened_mans_n = 0u;
    struct tilefile *owned_tfs = sys_calloc(MANIFEST_MAX_SEGMENTS, sizeof *owned_tfs);
    const struct tilefile **all_tfs = sys_malloc(MANIFEST_MAX_SEGMENTS * sizeof *all_tfs);
    size_t owned_n = 0u, all_n = 0u;
    int rc = -1;
    if (owned_tfs == NULL || all_tfs == NULL) {
        man_set_err(err, err_cap, "out of memory");
        goto done;
    }

    for (size_t i = 0u; i < input_n; i++) {
        size_t slen = strlen(inputs[i]);
        if (slen >= 5u && strcmp(inputs[i] + slen - 5u, ".gpsm") == 0) {
            if (opened_mans_n >= MANIFEST_MAX_SEGMENTS) {
                man_set_err(err, err_cap, "at most %u input manifests per merge", MANIFEST_MAX_SEGMENTS);
                goto done;
            }
            struct manifest *om = NULL;
            if (manifest_open(inputs[i], NULL, &om, err, err_cap) != 0)
                goto done;
            opened_mans[opened_mans_n++] = om;
            if (all_n + om->seg_count > MANIFEST_MAX_SEGMENTS) {
                man_set_err(err, err_cap, "total merged segments cannot exceed %u", MANIFEST_MAX_SEGMENTS);
                goto done;
            }
            for (uint32_t k = 0u; k < om->seg_count; k++)
                all_tfs[all_n++] = &om->segs[k].tf;
        } else {
            if (all_n >= MANIFEST_MAX_SEGMENTS || owned_n >= MANIFEST_MAX_SEGMENTS) {
                man_set_err(err, err_cap, "total merged segments cannot exceed %u", MANIFEST_MAX_SEGMENTS);
                goto done;
            }
            if (tilefile_open(inputs[i], &owned_tfs[owned_n]) != TILEFILE_OK) {
                man_set_err(err, err_cap, "%s: failed to open as valid .gpt2", inputs[i]);
                goto done;
            }
            all_tfs[all_n++] = &owned_tfs[owned_n];
            owned_n++;
        }
    }

    /* Refuse to overwrite any live input manifest or segment (checked by exact device + inode). */
    if (man_out_aliases_inputs(out_dfd, out_base, out_gpt2, opened_mans, opened_mans_n, all_tfs, all_n, err,
                               err_cap) != 0)
        goto done;

    mode_t out_mode = man_target_mode(out_dfd, out_base, man_default_mode());
    char tmp_name[256];
    int tfd = man_create_tmp_at(out_dfd, out_base, tmp_name, sizeof tmp_name);
    if (tfd < 0) {
        man_set_err(err, err_cap, "cannot create temp output for %s (%s)", out_gpt2, strerror(errno));
        goto done;
    }
    FILE *tfp = sys_fdopen(tfd, "w+b");
    if (tfp == NULL) {
        int e = errno;
        close(tfd);
        (void)unlinkat(out_dfd, tmp_name, 0);
        man_set_err(err, err_cap, "fdopen failed (%s)", strerror(e));
        goto done;
    }

    struct build_header ghdr;
    int mrc = merge_gpt2_stream(all_tfs, all_n, tfp, out_dfd, opts, 0, 0, 0u, 0, &ghdr, err, err_cap);
    int ok = (mrc == 0) && (sys_fflush(tfp) == 0) && (man_sync_fd(fileno(tfp)) == 0);
    struct stat out_st;
    memset(&out_st, 0, sizeof out_st);
    if (ok && (fstat(fileno(tfp), &out_st) != 0 || fchmod(fileno(tfp), out_mode) != 0))
        ok = 0;
    if (sys_fclose(tfp) != 0)
        ok = 0;
    if (!ok) {
        (void)unlinkat(out_dfd, tmp_name, 0);
        if (err != NULL && err[0] == '\0')
            man_set_err(err, err_cap, "failed writing %s", out_gpt2);
        goto done;
    }
    /* Verify finished temp .gpt2 opens cleanly before publishing via atomic rename. */
    {
        struct stat vst;
        int vfd = man_openat_reg(out_dfd, tmp_name, &vst, err, err_cap);
        if (vfd < 0) {
            (void)unlinkat(out_dfd, tmp_name, 0);
            goto done;
        }
        struct tilefile_stat_snap vsnap;
        man_stat_to_snap(&vst, &vsnap);
        struct tilefile vtf;
        if (tilefile_open_v2_fd(vfd, (uint64_t)vst.st_size, &vsnap, &vtf) != TILEFILE_OK) {
            close(vfd);
            (void)unlinkat(out_dfd, tmp_name, 0);
            man_set_err(err, err_cap, "merged output %s failed open verification", out_gpt2);
            goto done;
        }
        tilefile_close(&vtf);
    }
    /* Serialize publication with any manifest writer sharing out_dfd and re-check clobbering under lock. */
    int out_lock = -1;
    struct stat out_dir_st;
    if (opened_mans_n > 0u && fstat(out_dfd, &out_dir_st) == 0) {
        int in_man_dir = 0;
        for (size_t i = 0u; i < opened_mans_n; i++) {
            if (opened_mans[i]->manifest_stat.valid &&
                opened_mans[i]->manifest_stat.dev == (uint64_t)out_dir_st.st_dev) {
                in_man_dir = 1;
                break;
            }
        }
        if (in_man_dir) {
            out_lock = man_dir_lock(out_dfd, err, err_cap);
            if (out_lock < 0) {
                (void)unlinkat(out_dfd, tmp_name, 0);
                goto done;
            }
            if (manifest_dir_refuses_clobber(out_dfd, out_base, err, err_cap) != 0 ||
                man_out_aliases_inputs(out_dfd, out_base, out_gpt2, opened_mans, opened_mans_n, all_tfs, all_n, err,
                                       err_cap) != 0) {
                close(out_lock);
                (void)unlinkat(out_dfd, tmp_name, 0);
                goto done;
            }
        }
    }
    if (sys_renameat(out_dfd, tmp_name, out_dfd, out_base) != 0) {
        int re = errno;
        if (out_lock >= 0)
            close(out_lock);
        (void)unlinkat(out_dfd, tmp_name, 0);
        man_set_err(err, err_cap, "atomic rename to %s failed (%s)", out_gpt2, strerror(re));
        goto done;
    }
    if (out_lock >= 0)
        close(out_lock);
    if (man_sync_dir_checked(out_dfd, out_gpt2, err, err_cap) != 0)
        goto done;
    if (points_out != NULL)
        *points_out = ghdr.count;
    if (bytes_out != NULL)
        *bytes_out = out_st.st_size >= 0 ? (uint64_t)out_st.st_size : 0u;
    rc = 0;

done:
    for (size_t i = 0u; i < owned_n; i++)
        tilefile_close(&owned_tfs[i]);
    free(owned_tfs);
    free((void *)all_tfs);
    for (size_t i = 0u; i < opened_mans_n; i++)
        manifest_close(opened_mans[i]);
    close(out_dfd);
    return rc;
}

#endif /* !GPSTILES_WASM */
