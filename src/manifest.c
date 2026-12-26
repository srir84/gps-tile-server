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
#include <pthread.h>
#include <signal.h>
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
#include "mapstats.h"
#include "parallel.h"
#include "remote.h"
#include "sys.h"
#include "tempfile.h"
#include "wm.h"
#include "zones.h"
#include "ztable.h"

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

static uint32_t count_bits(uint64_t v)
{
    uint32_t n = 0u;
    for (; v != 0u; v &= v - 1u)
        n++;
    return n;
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

static void man_compute_fp(struct manifest *m)
{
    uint64_t a = UINT64_C(0x736f6d6570736575);
    uint64_t b = UINT64_C(0x646f72616e646f6d);
    for (size_t i = 0u; i < MANIFEST_HEADER_SIZE; i += 8u)
        man_fp_u64(&a, &b, load_le64(m->open_hdr + i));
    man_fp_u64(&a, &b, (uint64_t)m->seg_count);
    for (uint32_t i = 0u; i < m->file_count; i++) {
        const struct manifest_seg *f = &m->segs[i];
        man_fp_u64(&a, &b, i < m->seg_count ? (uint64_t)f->slot_index : m->rollup_covers);
        man_fp_u64(&a, &b, (uint64_t)f->t_data_min_q);
        man_fp_u64(&a, &b, (uint64_t)f->t_data_max_q);
        man_fp_u64(&a, &b, f->count);
        man_fp_u64(&a, &b, f->file_size);
        man_fp_u64(&a, &b, f->fp1);
        man_fp_u64(&a, &b, f->fp2);
    }
    m->fp1 = man_mix64(a ^ (b >> 13));
    m->fp2 = man_mix64(b ^ (a << 7));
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

/* The half of an entry that segments and a rollup share: the file's size, points, fingerprint and name. */
static int parse_entry_file(const unsigned char *ep, uint32_t i, uint32_t seg_count, struct manifest_wire_entry *entries,
                            char *err, size_t err_cap)
{
    char who[24] = "the rollup";
    if (i < seg_count)
        snprintf(who, sizeof who, "segment %" PRIu32, i);
    struct manifest_wire_entry *e = &entries[i];
    e->count = load_le64(ep + 32);
    e->file_size = load_le64(ep + 40);
    e->fp1 = load_le64(ep + 48);
    e->fp2 = load_le64(ep + 56);
    if (e->count == 0u || e->file_size < GPT2_HEADER_SIZE || e->file_size > (uint64_t)INT64_MAX) {
        man_set_err(err, err_cap, "%s: invalid point count or file size", who);
        return -1;
    }
    const unsigned char *fn = ep + 64;
    size_t nlen = 0u;
    while (nlen < MANIFEST_NAME_MAX && fn[nlen] != 0u)
        nlen++;
    if (nlen == MANIFEST_NAME_MAX) {
        man_set_err(err, err_cap, "%s: filename not NUL-terminated", who);
        return -1;
    }
    for (size_t k = nlen; k < MANIFEST_NAME_MAX; k++) {
        if (fn[k] != 0u) {
            man_set_err(err, err_cap, "%s: non-zero filename padding", who);
            return -1;
        }
    }
    memcpy(e->filename, fn, nlen + 1u);
    if (!manifest_valid_filename(e->filename)) {
        man_set_err(err, err_cap, "%s: unsafe or invalid filename", who);
        return -1;
    }
    for (uint32_t j = 0u; j < i; j++) {
        if (strcmp(entries[j].filename, e->filename) == 0) {
            man_set_err(err, err_cap, "%s: duplicate segment filename in manifest", who);
            return -1;
        }
    }
    return 0;
}

/* The other half of a rollup's entry: which segments it covers, two at least, whose points add up to its own. */
static int parse_rollup_covers(const unsigned char *ep, uint32_t seg_count, struct manifest_wire *out, char *err,
                               size_t err_cap)
{
    const uint64_t covers = load_le64(ep);
    uint64_t points = 0u; /* can't overflow: the sum over all segments didn't */
    for (uint32_t i = 0u; i < seg_count; i++)
        points += ((covers >> i) & 1u) != 0u ? out->entries[i].count : 0u;
    if ((covers & (covers - 1u)) == 0u || (seg_count < 64u && (covers >> seg_count) != 0u) ||
        (load_le64(ep + 8) | load_le64(ep + 16) | load_le64(ep + 24)) != 0u ||
        points != out->entries[seg_count].count) {
        man_set_err(err, err_cap, "the rollup's entry doesn't match the segments");
        return -1;
    }
    out->rollup_covers = covers;
    return 0;
}

static void load_notes(const unsigned char *p, struct mapstats_notes *notes)
{
    for (size_t i = 0u; i < MAPSTATS_NOTES_WORDS; i++) {
        const uint64_t v = load_le64(p + 8u * i);
        memcpy((unsigned char *)notes + 8u * i, &v, sizeof v);
    }
}

/* 1 if the notes at p lead to the statistics in the header. */
static NOINLINE int notes_agree(const unsigned char *p, const struct build_header *h)
{
    struct mapstats_notes notes;
    struct build_header got = *h;
    load_notes(p, &notes);
    return mapstats_from_notes(&notes, &got) == 0 && memcmp(&got, h, sizeof got) == 0;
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
        return MANIFEST_NEWER;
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
    uint32_t flags = load_le32(buf + 20);
    if ((flags & ~(MANIFEST_FLAG_ROLLUP | MANIFEST_FLAG_NOTES)) != 0u) {
        man_set_err(err, err_cap, "unknown manifest header flags");
        return MANIFEST_NEWER;
    }
    const int has_notes = (flags & MANIFEST_FLAG_NOTES) != 0u;
    for (size_t i = has_notes ? 324u : 320u; i < MANIFEST_HEADER_SIZE; i++) {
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
    uint32_t file_count = seg_count + ((flags & MANIFEST_FLAG_ROLLUP) != 0u ? 1u : 0u);
    const size_t notes_at = MANIFEST_HEADER_SIZE + (size_t)file_count * MANIFEST_ENTRY_SIZE;
    size_t want_len = notes_at + (has_notes ? MAPSTATS_NOTES_SIZE : 0u);
    if (len != want_len) {
        man_set_err(err, err_cap, "manifest size %zu does not match seg_count %" PRIu32 " (want %zu)", len, seg_count,
                    want_len);
        return -1;
    }
    uint32_t got_ecrc = (uint32_t)crc32(0u, buf + MANIFEST_HEADER_SIZE, (uInt)(file_count * MANIFEST_ENTRY_SIZE));
    if (got_ecrc != entries_crc) {
        man_set_err(err, err_cap, "manifest entries CRC-32 mismatch");
        return -1;
    }
    if (has_notes && (uint32_t)crc32(0u, buf + notes_at, MAPSTATS_NOTES_SIZE) != load_le32(buf + 320)) {
        man_set_err(err, err_cap, "manifest notes CRC-32 mismatch");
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
    if (has_notes && !notes_agree(buf + notes_at, &hdr)) {
        man_set_err(err, err_cap, "manifest notes disagree with its global stats");
        return -1;
    }

    uint64_t sum_pts = 0u, sum_bytes = 0u;
    for (uint32_t i = 0u; i < file_count; i++) {
        const unsigned char *ep = buf + MANIFEST_HEADER_SIZE + (size_t)i * MANIFEST_ENTRY_SIZE;
        struct manifest_wire_entry *e = &out->entries[i];
        if (parse_entry_file(ep, i, seg_count, out->entries, err, err_cap) != 0)
            return -1;
        if (i == seg_count) {
            if (parse_rollup_covers(ep, seg_count, out, err, err_cap) != 0)
                return -1;
            if (e->file_size > UINT64_MAX - sum_bytes) {
                man_set_err(err, err_cap, "manifest totals overflow");
                return -1;
            }
            break;
        }
        e->slot_index = (int64_t)load_le64(ep + 0);
        e->t_epoch = (int64_t)load_le64(ep + 8);
        e->t_data_min_q = (int64_t)load_le64(ep + 16);
        e->t_data_max_q = (int64_t)load_le64(ep + 24);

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
    out->file_count = file_count;
    out->grid_step = grid_step;
    out->grid_anchor = grid_anchor;
    out->t_min_q = t_min_q;
    out->t_max_q = t_max_q;
    out->total_bytes = total_bytes;
    out->header = hdr;
    out->has_notes = has_notes;
    return 0;
}

const struct mapstats_notes *manifest_load_notes(const struct manifest_wire *w, const unsigned char *buf, size_t len,
                                                 struct mapstats_notes *room)
{
    if (!w->has_notes)
        return NULL;
    load_notes(buf + len - MAPSTATS_NOTES_SIZE, room);
    return room;
}

void manifest_encode_wire(const struct manifest_wire *w, const struct mapstats_notes *notes, unsigned char *out_buf,
                          size_t *out_len)
{
    size_t entries_bytes = (size_t)w->file_count * MANIFEST_ENTRY_SIZE;
    memset(out_buf, 0, MANIFEST_HEADER_SIZE + entries_bytes);
    unsigned char *np = out_buf + MANIFEST_HEADER_SIZE + entries_bytes;
    for (size_t i = 0u; i < MAPSTATS_NOTES_WORDS && notes != NULL; i++) {
        uint64_t v = 0u;
        memcpy(&v, (const unsigned char *)notes + 8u * i, sizeof v);
        store_le64(np + 8u * i, v);
    }
    for (uint32_t i = 0u; i < w->file_count; i++) {
        unsigned char *ep = out_buf + MANIFEST_HEADER_SIZE + (size_t)i * MANIFEST_ENTRY_SIZE;
        const struct manifest_wire_entry *e = &w->entries[i];
        store_le64(ep + 0, i < w->seg_count ? (uint64_t)e->slot_index : w->rollup_covers);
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
    store_le32(out_buf + 20, (w->file_count > w->seg_count ? MANIFEST_FLAG_ROLLUP : 0u) | (notes != NULL ? MANIFEST_FLAG_NOTES : 0u));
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
    if (notes != NULL)
        store_le32(out_buf + 320, (uint32_t)crc32(0u, np, MAPSTATS_NOTES_SIZE));
    uint32_t hcrc = (uint32_t)crc32(0u, out_buf, MANIFEST_HEADER_SIZE);
    store_le32(out_buf + 16, hcrc);
    if (out_len != NULL)
        *out_len = MANIFEST_HEADER_SIZE + entries_bytes + (notes != NULL ? MAPSTATS_NOTES_SIZE : 0u);
}

/* ---- Cross-Validation & Open / Close ---- */

static int validate_segment_time(const struct manifest_wire *w, const struct manifest_wire_entry *e,
                                 const struct tilefile *tf, char *err, size_t err_cap)
{
    struct gpt2_epoch_slot es;
    if (!tilefile_epoch_slot_info(tf, &es)) {
        man_set_err(err, err_cap, "segment %s missing GPT2_FLAG_EPOCH_SLOT metadata", e->filename);
        return -1;
    }
    uint32_t t_step = 0u;
    if (tilefile_time_info(tf, NULL, NULL, &t_step, NULL) != 0) {
        man_set_err(err, err_cap, "segment %s missing time parameters", e->filename);
        return -1;
    }
    if (es.grid_anchor != w->grid_anchor || t_step != w->grid_step || es.slot_index != e->slot_index ||
        es.t_epoch != e->t_epoch || es.t_data_min_q != e->t_data_min_q || es.t_data_max_q != e->t_data_max_q) {
        man_set_err(err, err_cap, "segment %s grid/slot/time bounds mismatch vs manifest", e->filename);
        return -1;
    }
    return 0;
}

static int validate_open_segment(const struct manifest_wire *w, uint32_t idx, const struct tilefile *tf, char *err,
                                 size_t err_cap)
{
    const struct manifest_wire_entry *e = &w->entries[idx];
    const int timed = idx < w->seg_count;
    if (tf->format != TILEFILE_FORMAT_V2 || tilefile_has_time(tf) != timed) {
        man_set_err(err, err_cap, timed ? "segment %s is not a timed v2 .gpt2" : "rollup %s is not an untimed v2 .gpt2",
                    e->filename);
        return -1;
    }
    if (timed && validate_segment_time(w, e, tf, err, err_cap) != 0)
        return -1;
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

/* A rollup with other points than its segments' would give wrong counts. Only `gpstiles verify` compares all points, but
 * the boxes around them are at hand. */
static int rollup_has_the_box_of_its_segments(const struct manifest *m)
{
    uint32_t min_x = UINT32_MAX, min_y = UINT32_MAX, max_x = 0u, max_y = 0u;
    for (uint32_t i = 0u; i < m->seg_count; i++) {
        const struct build_header *h = &m->segs[i].tf.header;
        if (((m->rollup_covers >> i) & 1u) == 0u)
            continue;
        min_x = h->min_x < min_x ? h->min_x : min_x;
        min_y = h->min_y < min_y ? h->min_y : min_y;
        max_x = h->max_x > max_x ? h->max_x : max_x;
        max_y = h->max_y > max_y ? h->max_y : max_y;
    }
    const struct build_header *r = &m->segs[m->seg_count].tf.header;
    return r->min_x == min_x && r->min_y == min_y && r->max_x == max_x && r->max_y == max_y;
}

static int manifest_build_from_wire(const unsigned char *man_buf, size_t man_len, const struct manifest_wire *w,
                                    const int *seg_fds, const uint64_t *seg_sizes,
                                    const struct tilefile_stat_snap *seg_stats, struct blkcache *cache,
                                    struct manifest **out, int *err_errno_out, char *err, size_t err_cap)
{
    *out = NULL;
    int rc = -1;
    uint32_t opened = 0u;
    struct manifest *m = sys_calloc(1, sizeof *m);
    if (m == NULL) {
        if (err_errno_out != NULL)
            *err_errno_out = ENOMEM;
        man_set_err(err, err_cap, "out of memory");
        goto close_fds;
    }
    m->manifest_fd = -1;
    m->segs = sys_calloc(w->file_count, sizeof *m->segs);
    if (m->segs == NULL) {
        free(m);
        if (err_errno_out != NULL)
            *err_errno_out = ENOMEM;
        man_set_err(err, err_cap, "out of memory");
        goto close_fds;
    }
    m->generation = w->generation;
    m->seg_count = w->seg_count;
    m->file_count = w->file_count;
    m->rollup_covers = w->rollup_covers;
    m->grid_step = w->grid_step;
    m->grid_anchor = w->grid_anchor;
    m->t_min_q = w->t_min_q;
    m->t_max_q = w->t_max_q;
    m->total_bytes = w->total_bytes;
    m->header = w->header;
    m->has_notes = manifest_load_notes(w, man_buf, man_len, &m->notes) != NULL;
    memcpy(m->open_hdr, man_buf, MANIFEST_HEADER_SIZE);

    for (uint32_t i = 0u; i < w->file_count; i++) {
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
                *err_errno_out = MANIFEST_RETRY;
            man_set_err(err, err_cap, "segment %s size %" PRIu64 " != manifest %" PRIu64, e->filename, seg_sizes[i],
                        e->file_size);
            goto fail;
        }
        errno = 0;
        const uint64_t noted_before = remote_noted();
        enum tilefile_status st =
            tilefile_open_v2_fd(seg_fds[i], seg_sizes[i], seg_stats != NULL ? &seg_stats[i] : NULL, &s->tf);
        const int open_errno = errno;
        if (st != TILEFILE_OK && remote_noted() != noted_before)
            continue; /* it lies on a server, and something isn't here yet, so this is no verdict: what do the others need? */
        if (st != TILEFILE_OK) {
            if (err_errno_out != NULL) {
                if (st == TILEFILE_NO_MEMORY)
                    *err_errno_out = ENOMEM;
                else if (st == TILEFILE_OPEN_ERROR)
                    *err_errno_out = open_errno != 0 ? open_errno : EIO;
                else
                    *err_errno_out = MANIFEST_RETRY;
            }
            man_set_err(err, err_cap, "segment %s failed to open as valid v2 .gpt2", e->filename);
            if (st == TILEFILE_BAD_VERSION || st == TILEFILE_BAD_HEADER)
                rc = MANIFEST_NEWER;
            goto fail;
        }
        opened = i + 1u; /* tilefile_close() now owns seg_fds[0..opened-1] */
        if (validate_open_segment(w, i, &s->tf, err, err_cap) != 0) {
            if (err_errno_out != NULL)
                *err_errno_out = MANIFEST_RETRY;
            goto fail;
        }
        if (cache == MANIFEST_UNASKED)
            gpt2_drop_time_order(s->tf.v2); /* before the next one comes */
    }
    if (remote_noted() != 0u) {
        man_set_err(err, err_cap, "not all of the files' indexes are here yet");
        goto fail;
    }
    int seconds = 1;
    for (uint32_t i = 0u; i < m->seg_count; i++)
        seconds &= wm_get_params(tilefile_wm(&m->segs[i].tf))->seconds;
    for (uint32_t i = 0u; i < m->seg_count; i++) { /* one rule for all points: or else a window would mean two things */
        gpt2_use_seconds(m->segs[i].tf.v2, seconds);
        tilefile_time_limits(&m->segs[i].tf, &m->segs[i].t_first, &m->segs[i].t_last);
    }
    if (m->rollup_covers != 0u && !rollup_has_the_box_of_its_segments(m)) {
        if (err_errno_out != NULL)
            *err_errno_out = MANIFEST_RETRY;
        man_set_err(err, err_cap, "rollup %s doesn't hold the points of its segments", m->segs[m->seg_count].filename);
        goto fail;
    }

    man_compute_fp(m);
    if (cache != NULL && cache != MANIFEST_UNASKED)
        manifest_set_cache(m, cache);
    *out = m;
    return 0;

fail:
    for (uint32_t i = opened; i < w->file_count; i++) {
        if (seg_fds[i] >= 0)
            sys_close(seg_fds[i]);
    }
    m->file_count = opened;
    manifest_close(m);
    return rc;

close_fds:
    for (uint32_t i = 0u; i < w->file_count; i++) {
        if (seg_fds[i] >= 0)
            sys_close(seg_fds[i]);
    }
    return -1;
}

int manifest_open_handles(const unsigned char *man_buf, size_t man_len, const int *fds, const uint64_t *sizes,
                          uint32_t file_count, struct blkcache *cache, struct manifest **out, char *err, size_t err_cap)
{
    if (out != NULL)
        *out = NULL;
    if (err != NULL && err_cap > 0u)
        err[0] = '\0';
    struct manifest_wire w;
    int parse_ok =
        (fds != NULL && sizes != NULL && out != NULL && manifest_parse_buf(man_buf, man_len, &w, err, err_cap) == 0);
    if (!parse_ok || file_count != w.file_count) {
        if (fds != NULL) {
            for (uint32_t i = 0u; i < file_count; i++) {
                if (fds[i] >= 0)
                    sys_close(fds[i]);
            }
        }
        if (parse_ok)
            man_set_err(err, err_cap, "%u file handles for a manifest of %u files", file_count, w.file_count);
        else if (err != NULL && err_cap > 0u && err[0] == '\0')
            man_set_err(err, err_cap, "invalid manifest handle arguments");
        return -1;
    }
    return manifest_build_from_wire(man_buf, man_len, &w, fds, sizes, NULL, cache, out, NULL, err, err_cap);
}

void manifest_close(struct manifest *m)
{
    if (m == NULL)
        return;
    if (m->segs != NULL) {
        for (uint32_t i = 0u; i < m->file_count; i++)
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
    for (uint32_t i = 0u; i < m->file_count; i++)
        tilefile_set_cache(&m->segs[i].tf, cache);
}

void manifest_set_bypass_cache(const struct manifest *m, int bypass)
{
    if (m == NULL || m->segs == NULL)
        return;
    for (uint32_t i = 0u; i < m->file_count; i++)
        tilefile_set_bypass_cache(&m->segs[i].tf, bypass);
}

uint32_t manifest_cache_ids(const struct manifest *m, uint64_t ids[MANIFEST_MAX_FILES])
{
    for (uint32_t i = 0u; i < m->file_count; i++)
        ids[i] = tilefile_dataset_id(&m->segs[i].tf);
    return m->file_count;
}

void manifest_rotate_cache_epoch(const struct manifest *m, uint64_t prev_ids_out[MANIFEST_MAX_FILES], uint32_t *n_out)
{
    if (n_out != NULL)
        *n_out = 0u;
    if (m == NULL || m->segs == NULL)
        return;
    for (uint32_t i = 0u; i < m->file_count; i++) {
        uint64_t prev = tilefile_rotate_cache_epoch(&m->segs[i].tf);
        if (prev_ids_out != NULL)
            prev_ids_out[i] = prev;
    }
    if (n_out != NULL)
        *n_out = m->file_count;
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

const struct manifest_seg *manifest_rollup(const struct manifest *m, uint32_t *segments_out)
{
    *segments_out = count_bits(m->rollup_covers);
    return m->file_count > m->seg_count ? &m->segs[m->seg_count] : NULL;
}

void manifest_time_limits(const struct manifest *m, int64_t *first, int64_t *last)
{
    *first = m->segs[0].t_first;
    *last = m->segs[m->seg_count - 1u].t_last; /* they are in the order of time */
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

int manifest_shown_times(const struct manifest *m, const struct tilefile *tf, struct shown_times *out)
{
    struct gpt2_epoch_slot slot;
    *out = (struct shown_times){0};
    if (m != NULL) {
        (void)manifest_time_info(m, &out->grid, NULL, &out->step, &out->bits);
        manifest_time_limits(m, &out->min, &out->max);
    } else {
        if (tilefile_time_info(tf, &out->grid, NULL, &out->step, &out->bits) != 0)
            return -1;
        if (tilefile_epoch_slot_info(tf, &slot))
            out->grid = slot.t_data_min_q;
        tilefile_time_limits(tf, &out->min, &out->max);
    }
    for (uint32_t i = 0u; i < (m != NULL ? m->seg_count : 1u); i++) {
        const struct tilefile *f = m != NULL ? &m->segs[i].tf : tf;
        out->seconds = wm_get_params(tilefile_wm(f))->seconds;
        out->seconds_bytes += out->seconds ? wm_seconds_bytes(f->header.count, out->step) : 0u;
    }
    return 0;
}

#ifndef GPSTILES_WASM
/* 0; or -1, and errno is 0 if the file ends before that. */
static int man_pread_exact(int fd, unsigned char *dst, size_t len, uint64_t off)
{
    size_t done = 0u;
    while (done < len) {
        ssize_t r = sys_pread(fd, dst + done, len - done, (off_t)(off + done));
        if (r < 0 && errno == EINTR)
            continue;
        if (r == 0)
            errno = 0;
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
    if (sys_fstat(fd, st_out) != 0) {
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
        tilefile_stat_take(&mst, seen_stat_out);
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
            *err_errno_out = errno != 0 ? errno : MANIFEST_RETRY;
        free(mbuf);
        close(mfd);
        man_set_err(err, err_cap, "failed reading manifest bytes");
        return -1;
    }
    struct manifest_wire w;
    int rc = manifest_parse_buf(mbuf, mlen, &w, err, err_cap);
    if (rc != 0) {
        free(mbuf);
        close(mfd);
        return rc;
    }

    int seg_fds[MANIFEST_MAX_FILES];
    uint64_t seg_sizes[MANIFEST_MAX_FILES];
    struct tilefile_stat_snap seg_stats[MANIFEST_MAX_FILES];
    for (uint32_t i = 0u; i < MANIFEST_MAX_FILES; i++)
        seg_fds[i] = -1;

    for (uint32_t i = 0u; i < w.file_count; i++) {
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
        tilefile_stat_take(&sst, &seg_stats[i]);
    }

    struct manifest *m = NULL;
    rc = manifest_build_from_wire(mbuf, mlen, &w, seg_fds, seg_sizes, seg_stats, cache, &m, err_errno_out, err, err_cap);
    free(mbuf);
    if (rc != 0) {
        close(mfd);
        return rc;
    }
    m->manifest_fd = mfd;
    tilefile_stat_take(&mst, &m->manifest_stat);
    *out = m;
    return 0;
}

int manifest_open_at(int dir_fd, const char *base_name, struct blkcache *cache, struct manifest **out, char *err,
                     size_t err_cap)
{
    return manifest_open_at_stat(dir_fd, base_name, cache, out, NULL, NULL, err, err_cap);
}

int manifest_open_folder(const char *path, int *dir_fd_out, const char **base_out, char *err, size_t err_cap)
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
        errno = EISDIR;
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
        errno = e;
        return -1;
    }
    *dir_fd_out = dfd;
    *base_out = base;
    return 0;
}

int manifest_open(const char *path, struct blkcache *cache, struct manifest **out, char *err, size_t err_cap)
{
    int dfd = -1, reason = 0;
    const char *base = NULL;
    if (manifest_open_folder(path, &dfd, &base, err, err_cap) != 0)
        return -1;
    int rc = manifest_open_at_stat(dfd, base, cache, out, NULL, &reason, err, err_cap);
    close(dfd);
    errno = reason == MANIFEST_RETRY ? 0 : reason;
    return rc;
}

/* A second handle for an open file, and what the file is like now. Returns it, or -1 and errno. */
static int man_dup_stat(int fd, uint64_t *size_out, struct tilefile_stat_snap *snap_out)
{
    struct stat st;
    const int d = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (d < 0 || sys_fstat(d, &st) != 0) {
        const int e = errno;
        if (d >= 0)
            close(d);
        errno = e;
        return -1;
    }
    tilefile_stat_take(&st, snap_out);
    *size_out = snap_out->size;
    return d;
}

int manifest_reopen(const struct manifest *m, struct manifest **out, char *err, size_t err_cap)
{
    *out = NULL;
    const size_t len = MANIFEST_HEADER_SIZE + (size_t)m->file_count * MANIFEST_ENTRY_SIZE + (m->has_notes ? MAPSTATS_NOTES_SIZE : 0u);
    int fds[MANIFEST_MAX_FILES], rc = -1, reason = 0;
    uint64_t sizes[MANIFEST_MAX_FILES], man_size = 0u;
    struct tilefile_stat_snap snaps[MANIFEST_MAX_FILES], man_snap;
    struct manifest_wire w;
    unsigned char *buf = sys_malloc(len);
    const int mfd = buf != NULL ? man_dup_stat(m->manifest_fd, &man_size, &man_snap) : -1;
    if (buf == NULL) {
        reason = ENOMEM;
    } else if (mfd < 0 || man_pread_exact(mfd, buf, len, 0u) != 0) {
        reason = errno;
        man_set_err(err, err_cap, "the manifest is shorter than it was");
    } else if (man_size != len) {
        man_set_err(err, err_cap, "the manifest has another size than when it was opened");
    } else if (manifest_parse_buf(buf, len, &w, err, err_cap) == 0) {
        if (w.file_count != m->file_count) {
            man_set_err(err, err_cap, "the manifest has another number of files than when it was opened");
        } else {
            uint32_t n = 0u;
            for (; n < w.file_count && (fds[n] = man_dup_stat(gpt2_fd(m->segs[n].tf.v2), &sizes[n], &snaps[n])) >= 0; n++)
                ;
            if (n == w.file_count) {
                rc = manifest_build_from_wire(buf, len, &w, fds, sizes, snaps, MANIFEST_UNASKED, out, &reason, err, err_cap);
            } else {
                reason = errno;
                while (n > 0u)
                    close(fds[--n]);
            }
        }
    }
    if (rc == 0) {
        (*out)->manifest_fd = mfd;
        (*out)->manifest_stat = man_snap;
    } else if (mfd >= 0) {
        close(mfd);
    }
    free(buf);
    if (reason == MANIFEST_RETRY)
        reason = 0;
    if (reason != 0)
        man_set_err(err, err_cap, "%s", strerror(reason));
    errno = reason;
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
        if (sys_fstat(m->manifest_fd, &st) != 0)
            return TILEFILE_STAT_MUTATED;
        struct tilefile_stat_snap cur;
        tilefile_stat_take(&st, &cur);
        enum tilefile_stat_cmp cmp = tilefile_stat_compare(man_stat, &cur);
        if (cmp == TILEFILE_STAT_MUTATED)
            return TILEFILE_STAT_MUTATED;
        if (cmp == TILEFILE_STAT_CTIME_ONLY) {
            *man_stat = cur;
            worst = TILEFILE_STAT_CTIME_ONLY;
        }
    }
    for (uint32_t i = 0u; i < m->file_count; i++) {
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
        unsigned char cur[MANIFEST_MAX_FILE_SIZE];
        const size_t notes_at = MANIFEST_HEADER_SIZE + (size_t)m->file_count * MANIFEST_ENTRY_SIZE;
        const size_t notes_bytes = m->has_notes ? MAPSTATS_NOTES_SIZE : 0u;
        if (m->file_count > MANIFEST_MAX_FILES || man_pread_exact(m->manifest_fd, cur, notes_at + notes_bytes, 0u) != 0 ||
            memcmp(cur, m->open_hdr, MANIFEST_HEADER_SIZE) != 0) {
            tilefile_record_error("manifest", "manifest header modified on disk", 0u, 1, 0);
            return -1;
        }
        if ((uint32_t)crc32(0u, cur + MANIFEST_HEADER_SIZE, (uInt)(notes_at - MANIFEST_HEADER_SIZE)) != load_le32(m->open_hdr + 40) ||
            (m->has_notes && (uint32_t)crc32(0u, cur + notes_at, (uInt)notes_bytes) != load_le32(m->open_hdr + 320))) {
            tilefile_record_error("manifest", "manifest entries or notes modified on disk", 0u, 1, 0);
            return -1;
        }
    }
    for (uint32_t i = 0u; i < m->file_count; i++) {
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
    return !(s->t_last < t0 || s->t_first > t1);
}

uint32_t manifest_files_to_ask(const struct manifest *m, int by_time, int has_time, int64_t t0, int64_t t1,
                               uint32_t files[MANIFEST_MAX_FILES])
{
    uint64_t covers = by_time ? 0u : m->rollup_covers;
    for (uint32_t i = 0u; has_time && i < m->seg_count; i++) {
        if (((covers >> i) & 1u) != 0u && (m->segs[i].t_first < t0 || m->segs[i].t_last > t1))
            covers = 0u;
    }
    uint32_t n = 0u;
    if (covers != 0u)
        files[n++] = m->seg_count;
    for (uint32_t i = 0u; i < m->seg_count; i++) {
        if (((covers >> i) & 1u) == 0u && seg_overlaps_time(&m->segs[i], has_time, t0, t1))
            files[n++] = i;
    }
    return n;
}

static int manifest_tile_counts_core(const struct manifest *m, unsigned zoom, uint32_t x, uint32_t y, int has_time,
                                     int64_t t0, int64_t t1, uint64_t counts[256 * 256], uint64_t *points_out)
{
    if (m == NULL || counts == NULL || points_out == NULL || zoom > GEO_MAX_ZOOM ||
        ((uint64_t)x >> zoom) != 0u || ((uint64_t)y >> zoom) != 0u || (has_time && t0 > t1))
        return -1;
    memset(counts, 0, 256u * 256u * sizeof *counts);
    *points_out = 0u;

    uint32_t active[MANIFEST_MAX_FILES];
    const uint32_t na = manifest_files_to_ask(m, 0, has_time, t0, t1, active);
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
        rc = has_time && active[k] < m->seg_count ? tilefile_tile_counts_time(tf, zoom, x, y, t0, t1, dst, &pts)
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
    uint32_t files[MANIFEST_MAX_FILES];
    const uint32_t n = manifest_files_to_ask(m, 0, has_time, t0, t1, files);
    for (uint32_t k = 0u; k < n; k++) {
        const struct tilefile *tf = &m->segs[files[k]].tf;
        uint64_t pts = 0u;
        int rc = 0;
        if (has_time && files[k] < m->seg_count) {
            rc = tilefile_count_tile_time(tf, zoom, x, y, t0, t1, &pts);
        } else {
            uint64_t first = 0u, end = 0u;
            rc = tilefile_find_tile(tf, zoom, x, y, &first, &end);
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
    uint32_t files[MANIFEST_MAX_FILES];
    const uint32_t n = manifest_files_to_ask(m, 0, has_time, t0, t1, files);
    for (uint32_t k = 0u; k < n; k++) {
        const struct tilefile *tf = &m->segs[files[k]].tf;
        uint64_t pts = 0u;
        int rc = has_time && files[k] < m->seg_count ? area_count_checked_time(tf, box, t0, t1, &pts, NULL)
                                                     : area_count_checked(tf, box, &pts, NULL);
        if (rc != AREA_OK)
            return rc;
        total += pts;
    }
    *count_out = total;
    return AREA_OK;
}

/* Segment i on the manifest's time grid, whose bucket 0 is where the first segment's slot starts. */
static int manifest_seg_grid(const struct manifest *m, uint32_t i, struct area_time_grid *out)
{
    int rc = area_file_grid(&m->segs[i].tf, out);
    if (rc != AREA_OK)
        return rc;
    uint64_t slots = (uint64_t)(m->segs[i].slot_index - m->segs[0].slot_index);
    if (slots > (UINT64_MAX >> 17))
        return AREA_DATA_ERROR;
    out->epoch = m->segs[0].t_epoch;
    out->base += slots << 16;
    out->lo += slots << 16;
    out->hi += slots << 16;
    return AREA_OK;
}

/* The bins of a histogram over all segments, and where each segment's points go in them. */
static int manifest_hist_prep(const struct manifest *m, uint32_t req_bins, struct area_histogram *res,
                              struct area_hist_map map[MANIFEST_MAX_SEGMENTS])
{
    if (m->seg_count == 0u || m->seg_count > MANIFEST_MAX_SEGMENTS)
        return AREA_DATA_ERROR;
    struct area_time_grid first, last;
    uint32_t shift = 0u;
    int rc = manifest_seg_grid(m, 0u, &first);
    if (rc == AREA_OK)
        rc = manifest_seg_grid(m, m->seg_count - 1u, &last);
    if (rc == AREA_OK)
        rc = area_hist_shape(first.lo, last.hi, req_bins, first.epoch, m->grid_step, res, &shift);
    for (uint32_t i = 0u; rc == AREA_OK && i < m->seg_count; i++) {
        struct area_time_grid f;
        rc = manifest_seg_grid(m, i, &f);
        if (rc == AREA_OK)
            rc = area_hist_map(&m->segs[i].tf, &f, shift, first.lo >> shift, res->active_bins, &map[i]);
    }
    return rc;
}

#ifdef GPSTILES_WASM
int manifest_histogram_bins(const struct manifest *m, uint32_t req_bins, struct area_histogram *out)
{
    struct area_hist_map map[MANIFEST_MAX_SEGMENTS];
    return manifest_hist_prep(m, req_bins, out, map);
}
#endif

int manifest_area_histogram(const struct manifest *m, const struct area_box *box, uint32_t req_bins,
                            struct area_histogram *out)
{
    if (out != NULL)
        memset(out, 0, sizeof *out);
    if (m == NULL || box == NULL || out == NULL)
        return AREA_DATA_ERROR;
    struct area_histogram res;
    struct area_hist_map map[MANIFEST_MAX_SEGMENTS];
    int rc = manifest_hist_prep(m, req_bins, &res, map);
    for (uint32_t i = 0u; rc == AREA_OK && i < m->seg_count; i++)
        rc = area_histogram_add(&m->segs[i].tf, box, &map[i], &res, NULL);
    if (rc == AREA_OK)
        *out = res;
    return rc;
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
    int include_time;
    uint32_t step; /* how many points to look at next: no more than rows are wanted, at first */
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
    const int64_t *times; /* NULL: not asked for */
    uint64_t base_pos;
    uint64_t cur_pos;
};

static int box_scan_fill_cb(const uint64_t *keys, size_t n, void *uctx)
{
    struct box_scan_fill *sf = uctx;
    struct seg_box_iter *it = sf->it;
    const struct area_box *b = it->box;
    for (size_t i = 0u; i < n; i++) {
        const int64_t time = sf->times != NULL ? sf->times[sf->cur_pos - sf->base_pos] : 0;
        sf->cur_pos++;
        if (time == WM_NEVER)
            continue;
        uint32_t x = 0u, y = 0u;
        geo_split(keys[i], &x, &y);
        if (!it->sl_inside && (x < b->x0 || x > b->x1 || y < b->y0 || y > b->y1))
            continue;
        it->buf[it->len++] = (struct box_pt){keys[i], time};
    }
    return 0;
}

static NOINLINE int seg_box_iter_refill(struct seg_box_iter *it)
{
    it->head = 0u;
    it->len = 0u;
    int64_t times[MAN_ITER_BUF];
    const struct area_box *b = it->box;
    const int need_times = it->flt.active || it->include_time;

    while (it->len == 0u) {
        if (it->sl_pos < it->sl_end) {
            uint64_t rem = it->sl_end - it->sl_pos;
            uint64_t take = rem > it->step ? it->step : rem;
            it->step = it->step > MAN_ITER_BUF / 2u ? MAN_ITER_BUF : it->step * 2u;
            if (it->flt.active && take >= 64u) {
                uint64_t sub = 0u;
                if (wm_window_count(it->wcur, it->sl_pos, it->sl_pos + take, &it->flt, &sub) != 0) {
                    it->err = map_wm_pts_err(wm_cursor_error(it->wcur));
                    return -1;
                }
                if (sub == 0u) {
                    it->sl_pos += take;
                    continue;
                }
            }
            if (need_times && wm_times(it->wcur, it->sl_pos, it->sl_pos + take, &it->flt, it->include_time, times) != 0) {
                it->err = map_wm_pts_err(wm_cursor_error(it->wcur));
                return -1;
            }
            struct box_scan_fill sf = {
                .it = it, .times = need_times ? times : NULL, .base_pos = it->sl_pos, .cur_pos = it->sl_pos};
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
                if (wm_window_count(it->wcur, f->first, f->end, &it->flt, &sub) != 0) {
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
                                                    int64_t t0, int64_t t1, int include_time, uint64_t limit,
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
        it->include_time = include_time;
        it->step = limit < MAN_ITER_BUF ? (uint32_t)limit : MAN_ITER_BUF;
        const struct wm_index *wm = tilefile_wm(&it->seg->tf);
        if (has_time) {
            if (wm_make_filter(wm_get_params(wm), t0, t1, &it->flt) != 0) {
                st = AREA_POINTS_DATA_ERROR;
                goto cleanup;
            }
            if (it->flt.empty)
                continue;
        } else {
            it->flt.hi = UINT16_MAX;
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
    const int64_t *times; /* NULL: not asked for */
    uint64_t base_pos;
    uint64_t cur_pos;
};

static int poly_fill_cb(const uint64_t *keys, size_t n, void *uctx)
{
    struct poly_fill_ctx *pf = uctx;
    struct seg_poly_iter *it = pf->it;
    for (size_t i = 0u; i < n; i++) {
        const int64_t time = pf->times != NULL ? pf->times[pf->cur_pos - pf->base_pos] : 0;
        pf->cur_pos++;
        if (time != WM_NEVER)
            it->buf[it->len++] = (struct box_pt){keys[i], time};
    }
    return 0;
}

static NOINLINE int seg_poly_iter_refill(struct seg_poly_iter *it, uint64_t *considered_left)
{
    it->head = 0u;
    it->len = 0u;
    int64_t times[MAN_ITER_BUF];
    const int need_times = it->flt.active || it->include_time;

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
            if (wm_window_count(it->wcur, it->pos, it->pos + take, &it->flt, &sub) != 0) {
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
        if (need_times && wm_times(it->wcur, it->pos, it->pos + take, &it->flt, it->include_time, times) != 0) {
            it->err = map_wm_area_err(wm_cursor_error(it->wcur));
            return -1;
        }
        struct poly_fill_ctx pf = {
            .it = it, .times = need_times ? times : NULL, .base_pos = it->pos, .cur_pos = it->pos};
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

/* One time-index query over a polygon's intervals: a histogram (map given), else counts of the points in a window, in total
 * (total given) or per interval. */
static enum area_status man_poly_wm_run(const struct wm_index *wm, struct wm_work_budget *io_b,
                                        const struct wm_interval *iv, uint32_t iv_len, const struct area_hist_map *map,
                                        const struct wm_time_filter *in, uint64_t *counts, uint64_t *total, const char **why_out,
                                        const char *limit_msg)
{
    struct wm_cursor *wcur = wm_cursor_acquire(wm);
    if (wcur == NULL)
        return AREA_NO_MEMORY;
    wm_cursor_set_budget(wcur, io_b);
    int wrc = map != NULL     ? wm_histogram_window(wcur, iv, iv_len, map->depth, map->first, map->n, counts)
              : total != NULL ? wm_window_count_total(wcur, iv, iv_len, in, total)
                              : wm_window_count_many(wcur, iv, iv_len, in, counts);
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
                                            struct area_poly_result *out, const char **why_out)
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

    struct area_poly_result local;
    memset(&local, 0, sizeof local);
    struct area_hist_map map[MANIFEST_MAX_SEGMENTS];
    if (req->bins != 0u) {
        int hrc = manifest_hist_prep(m, req->bins, &local.hist, map);
        if (hrc != AREA_OK)
            return (enum area_status)hrc;
    }

    struct wm_interval *seg_iv[MANIFEST_MAX_FILES];
    uint32_t seg_iv_len[MANIFEST_MAX_FILES];
    uint64_t *seg_iv_cnts[MANIFEST_MAX_FILES];
    struct wm_time_filter seg_flt[MANIFEST_MAX_FILES];
    memset(seg_iv, 0, sizeof seg_iv);
    memset(seg_iv_len, 0, sizeof seg_iv_len);
    memset(seg_iv_cnts, 0, sizeof seg_iv_cnts);
    memset(seg_flt, 0, sizeof seg_flt);

    enum area_status st = AREA_OK;
    struct area_poly_row *rows = NULL;
    struct seg_poly_iter *its = NULL;

    /* Phase 1: shared spatial walk across the files that hold the points, using ONE request-wide budget. Histograms and
     * exports need each point's time or segment, which a rollup doesn't have. */
    uint32_t files[MANIFEST_MAX_FILES];
    const uint32_t n = manifest_files_to_ask(m, req->bins != 0u || req->export_rows, req->has_time, req->t0, req->t1, files);
    if (limits == NULL)
        area_poly_grow_limits(&rem, n, req->effort);
    if (area_poly_charge_shape(poly, &rem.max_geom_ops) != 0) {
        if (why_out != NULL)
            *why_out = "polygon query exceeded work limit";
        return AREA_LIMIT;
    }
    uint32_t any_iv = 0u;
    for (uint32_t k = 0u; k < n; k++) {
        const uint32_t i = files[k];
        if (req->has_time && i < m->seg_count) {
            const struct wm_index *wm = tilefile_wm(&m->segs[i].tf);
            if (wm_make_filter(wm_get_params(wm), req->t0, req->t1, &seg_flt[i]) != 0) {
                st = AREA_BAD_POLY;
                goto cleanup;
            }
            if (seg_flt[i].empty)
                continue;
        }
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
            uint64_t batch[AREA_HIST_MAX_BINS];
            if (map[i].depth == 0u) {
                batch[0] = man_iv_span_sum(seg_iv[i], seg_iv_len[i]);
            } else {
                st = man_poly_wm_run(tilefile_wm(&m->segs[i].tf), &io_b, seg_iv[i], seg_iv_len[i], &map[i], NULL, batch, NULL,
                                     why_out, "polygon query exceeded work limit");
                if (st != AREA_OK)
                    goto cleanup;
            }
            for (uint32_t j = 0u; j < map[i].n; j++) {
                local.hist.counts[map[i].at + j] += batch[j];
                sum += batch[j];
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
        for (uint32_t i = 0u; i < m->file_count; i++) {
            if (seg_iv_len[i] == 0u)
                continue;
            if (req->has_time && seg_flt[i].active) {
                uint64_t c = 0u;
                st = man_poly_wm_run(tilefile_wm(&m->segs[i].tf), &io_b, seg_iv[i], seg_iv_len[i], NULL, &seg_flt[i], NULL, &c,
                                     why_out, "polygon query exceeded work limit");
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
            st = man_poly_wm_run(tilefile_wm(&m->segs[i].tf), &io_b, seg_iv[i], seg_iv_len[i], NULL, &seg_flt[i], seg_iv_cnts[i],
                                 NULL, why_out, "polygon export exceeded row or scan limit");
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
        if (!req->has_time)
            it->flt.hi = UINT16_MAX;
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
        rows[staged++] = (struct area_poly_row){x, y, pt.ts_sec};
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
    for (uint32_t i = 0u; i < m->file_count; i++) {
        free(seg_iv[i]);
        free(seg_iv_cnts[i]);
    }
    return st;
}

/* ============================================================================
 * POSIX CLI Operations: Global K-Way Stats, Verify, Add, Drop, GC, Compaction
 * ============================================================================ */

#ifndef GPSTILES_WASM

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
    const int n = snprintf(tmp_name, tmp_cap, "%s.mtmp-XXXXXX", base);
    if (n < 0 || (size_t)n >= tmp_cap) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return temp_create(dir_fd, tmp_name, tmp_name + n - 6);
}

/* Acquires an exclusive POSIX fcntl lock on .gpstiles-manifest.lock inside dir_fd so concurrent
 * manifest writers (add/drop/merge --compact) and manifest gc never race. */
int manifest_lock_folder(int dir_fd, char *err, size_t err_cap)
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

/* 1 if the first len bytes of fd are these. */
static int man_holds(int fd, const unsigned char *buf, size_t len)
{
    unsigned char got[4096];
    for (size_t at = 0u, n; at < len; at += n) {
        n = len - at < sizeof got ? len - at : sizeof got;
        if (man_pread_exact(fd, got, n, at) != 0 || memcmp(got, buf + at, n) != 0)
            return 0;
    }
    return 1;
}

/* Atomically writes buf[0..len) to (dir_fd, base_name) via 0600 temp -> fflush -> fsync -> read back -> fchmod -> renameat
 * -> dir fsync. */
static NOINLINE int man_write_atomic_at(int dir_fd, const char *base_name, const unsigned char *buf, size_t len,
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
    errno = 0;
    int ok = (sys_fwrite(buf, 1u, len, fp) == len) && (sys_fflush(fp) == 0) && (man_sync_fd(fileno(fp)) == 0) &&
             man_holds(fileno(fp), buf, len);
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
    if (vs == VERIFY_NO_MEMORY || vs == VERIFY_IO_ERROR || vs == VERIFY_UNKNOWN) {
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

/* The name of a segment, or of a rollup (slot NULL). */
static int format_canon_seg_name(const char *id, const int64_t *slot, uint64_t fp1, char out[MANIFEST_NAME_MAX],
                                 char *err, size_t err_cap)
{
    int n = slot != NULL ? snprintf(out, MANIFEST_NAME_MAX, "%s.s%" PRId64 ".%016" PRIx64 ".gpt2", id, *slot, fp1)
                         : snprintf(out, MANIFEST_NAME_MAX, "%s.rollup.%016" PRIx64 ".gpt2", id, fp1);
    if (n <= 0 || (size_t)n >= MANIFEST_NAME_MAX || !manifest_valid_filename(out)) {
        man_set_err(err, err_cap, "content-addressed segment filename exceeds 63-byte limit");
        return -1;
    }
    return 0;
}

static void verify_name_file(struct manifest_verify_result *out, const struct manifest *m, uint32_t i)
{
    if (i < m->seg_count)
        snprintf(out->section, sizeof out->section, "segment[%u]", (unsigned)i);
    else
        snprintf(out->section, sizeof out->section, "rollup");
}

/* A file isn't what it was when the verification began; or, with e, can't be read or looked at again. */
static enum verify_status verify_moved(struct manifest_verify_result *out, int e)
{
    out->status = e != 0 ? VERIFY_IO_ERROR : VERIFY_CORRUPT;
    out->sys_errno = e;
    snprintf(out->section, sizeof out->section, "manifest");
    snprintf(out->message, sizeof out->message, "manifest or segment %s%s",
             e != 0 ? "can't be read again: " : "changed concurrently during verify", e != 0 ? strerror(e) : "");
    return out->status;
}

/* Reads and checks everything once. */
static enum verify_status verify_files(const struct manifest *m, struct manifest_verify_result *out)
{
    memset(out, 0, sizeof *out);
    out->status = VERIFY_OK;
    char err[192] = "";
    const struct tilefile *tfs[MANIFEST_MAX_FILES];
    for (uint32_t i = 0u; i < m->file_count; i++) {
        tfs[i] = &m->segs[i].tf;
        struct verify_result vr;
        enum verify_status vs = tilefile_verify_fd(gpt2_fd(m->segs[i].tf.v2), m->segs[i].file_size, &vr);
        if (vs != VERIFY_OK) {
            out->status = vs;
            out->sys_errno = vr.sys_errno;
            verify_name_file(out, m, i);
            snprintf(out->message, sizeof out->message, "%.63s: %.120s", m->segs[i].filename, vr.message);
            return out->status;
        }
        if (vr.fp1 != m->segs[i].fp1 || vr.fp2 != m->segs[i].fp2 || vr.count != m->segs[i].count) {
            out->status = VERIFY_CORRUPT;
            verify_name_file(out, m, i);
            snprintf(out->message, sizeof out->message, "%s: verified fingerprint/count differs from manifest",
                     m->segs[i].filename);
            return out->status;
        }
    }

    struct build_header got_hdr;
    struct mapstats_notes notes;
    int gsrc = mapstats_read_all(tfs, m->seg_count, m->file_count > m->seg_count ? tfs[m->seg_count] : NULL,
                                 m->rollup_covers, m->has_notes ? &m->notes : NULL, &notes, &got_hdr, err, sizeof err);
    if (gsrc != 0) {
        const int io = gsrc <= MAPSTATS_UNREADABLE;
        out->status = gsrc == -2 ? VERIFY_NO_MEMORY : io ? VERIFY_IO_ERROR : VERIFY_CORRUPT;
        out->sys_errno = io ? MAPSTATS_UNREADABLE - gsrc : 0;
        snprintf(out->section, sizeof out->section, "stats");
        snprintf(out->message, sizeof out->message, "%s", err);
        return out->status;
    }
    if (memcmp(&got_hdr, &m->header, sizeof got_hdr) != 0) {
        out->status = VERIFY_CORRUPT;
        snprintf(out->section, sizeof out->section, "stats");
        snprintf(out->message, sizeof out->message, "manifest global bounds/view/max_pixel_count disagrees with segments");
        return out->status;
    }
    errno = 0;
    return manifest_verify_open_headers(m) != 0 ? verify_moved(out, errno) : VERIFY_OK;
}

enum verify_status manifest_verify(const struct manifest *m, struct manifest_verify_result *out)
{
    struct tilefile_stat_snap man_st = m->manifest_stat, seg_sts[MANIFEST_MAX_FILES];
    for (uint32_t i = 0u; i < m->file_count; i++)
        seg_sts[i] = m->segs[i].tf.open_stat;
    enum tilefile_stat_cmp now = TILEFILE_STAT_CTIME_ONLY;
    for (int tries = 0; now == TILEFILE_STAT_CTIME_ONLY; tries++) {
        if (tries == MANIFEST_VERIFY_TRIES)
            return verify_moved(out, 0);
        tilefile_stat_settle(&man_st, 1u);
        tilefile_stat_settle(seg_sts, m->file_count);
        if (verify_files(m, out) != VERIFY_OK)
            return out->status;
        errno = 0;
        now = manifest_check_stat_all(m, &man_st, seg_sts);
    }
    if (now == TILEFILE_STAT_MUTATED)
        return verify_moved(out, errno);

    out->generation = m->generation;
    out->seg_count = m->seg_count;
    out->total_points = m->header.count;
    out->total_bytes = m->total_bytes;
    out->rollup_segments = count_bits(m->rollup_covers);
    out->fp1 = m->fp1;
    out->fp2 = m->fp2;
    return VERIFY_OK;
}

enum verify_status manifest_verify_path(const char *path, struct manifest_verify_result *out)
{
    memset(out, 0, sizeof *out);
    out->status = VERIFY_OK;
    char err[192] = "";
    int dfd = -1;
    const char *base = NULL;
    errno = 0;
    if (manifest_open_folder(path, &dfd, &base, err, sizeof err) != 0) {
        out->status = errno == ENOMEM ? VERIFY_NO_MEMORY : VERIFY_IO_ERROR;
        snprintf(out->section, sizeof out->section, "manifest");
        snprintf(out->message, sizeof out->message, "%s", err);
        return out->status;
    }

    struct manifest *m = NULL;
    int open_err = 0;
    if (manifest_open_at_stat(dfd, base, MANIFEST_UNASKED, &m, NULL, &open_err, err, sizeof err) != 0) {
        close(dfd);
        out->status = open_err == ENOMEM ? VERIFY_NO_MEMORY : open_err != 0 ? VERIFY_IO_ERROR : VERIFY_CORRUPT;
        snprintf(out->section, sizeof out->section, "manifest");
        snprintf(out->message, sizeof out->message, "%s", err);
        return out->status;
    }
    close(dfd);

    manifest_verify(m, out);
    manifest_close(m);
    return out->status;
}

struct cand_seg {
    struct manifest_wire_entry entry;
    struct tilefile tf;
    int owned_tf;
    int need_copy;
    int fresh;        /* its points aren't in the manifest the commit starts from */
    int in_rollup;    /* the rollup holds its points */
    int is_rollup;    /* it is the rollup: no segment */
    char staged[256]; /* a new file: the temporary name it has until the commit gives it its own; or "" */
    mode_t mode;      /* of a new file */
    int replaces;     /* there is a damaged file with its name */
    int created;      /* the commit put it where there was no file */
};

/* Closes what the candidates opened, and removes new files that no commit has given their names. */
static void cands_free(struct cand_seg *cands, uint32_t n, int dir_fd)
{
    for (uint32_t i = 0u; cands != NULL && i < n; i++) {
        if (cands[i].staged[0] != '\0')
            (void)unlinkat(dir_fd, cands[i].staged, 0);
        if (cands[i].owned_tf)
            tilefile_close(&cands[i].tf);
    }
    free(cands);
}

/* Does what takes time for a file that isn't in the folder under its name yet, so that the commit can just rename it: copies
 * it if it is in another folder, and looks at a file that has its name already. (The same one stays, a damaged one will be
 * replaced, another one is an error.) */
static int man_prepare_file(int dir_fd, struct cand_seg *c, char *err, size_t err_cap)
{
    const struct manifest_wire_entry *e = &c->entry;
    if (c->staged[0] == '\0' && !c->need_copy)
        return 0;
    const int there = man_check_existing_seg(dir_fd, e->filename, e->file_size, e->fp1, e->fp2, err, err_cap);
    if (there < 0)
        return -1;
    if (there == 1) {
        if (c->staged[0] != '\0')
            (void)unlinkat(dir_fd, c->staged, 0);
        c->staged[0] = '\0';
        return 0;
    }
    c->replaces = there == 2;
    if (c->staged[0] != '\0')
        return 0;
    struct stat st;
    const int from = gpt2_fd(c->tf.v2);
    c->mode = fstat(from, &st) == 0 ? (mode_t)(st.st_mode & 0666) : man_default_mode();
    if (man_stage_copy_fd_at(from, e->file_size, dir_fd, e->filename, c->staged, err, err_cap) != 0) {
        c->staged[0] = '\0';
        return -1;
    }
    const int fd = man_openat_reg(dir_fd, c->staged, &st, err, err_cap);
    if (fd < 0)
        return -1;
    struct verify_result vr;
    const int same = tilefile_verify_fd(fd, (uint64_t)st.st_size, &vr) == VERIFY_OK && vr.fp1 == e->fp1 && vr.fp2 == e->fp2;
    close(fd);
    if (!same)
        man_set_err(err, err_cap, "copied segment %s failed verification", e->filename);
    return same ? 0 : -1;
}

/* The map's statistics for the segments of a new manifest. It starts from the manifest `from` (or NULL), and the files in
 * `gone` were in that one. Reads the segments that came or went, or all of them where the old notes don't say enough; never
 * a rollup, so that a wrong one can't leave traces in what outlives it. */
static int man_map_stats(const struct cand_seg *cands, uint32_t segments, const struct manifest *from,
                         const struct tilefile *const *gone, uint32_t gone_n, struct mapstats_notes *notes,
                         struct build_header *out, int *read_all, char *err, size_t err_cap)
{
    const struct tilefile *tfs[MANIFEST_MAX_SEGMENTS];
    unsigned char fresh[MANIFEST_MAX_SEGMENTS];
    for (uint32_t i = 0u; i < segments; i++) {
        tfs[i] = &cands[i].tf;
        fresh[i] = cands[i].fresh != 0;
    }
    *read_all = from == NULL || mapstats_change(tfs, fresh, segments, gone, gone_n, from->has_notes ? &from->notes : NULL,
                                                from->header.count, notes, out) != 0;
    return *read_all ? mapstats_read_all(tfs, segments, NULL, 0u, NULL, notes, out, err, err_cap) : 0;
}

static int cmp_cand_seg(const void *a, const void *b)
{
    const struct cand_seg *ca = a;
    const struct cand_seg *cb = b;
    if (ca->is_rollup != cb->is_rollup)
        return ca->is_rollup - cb->is_rollup;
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

size_t manifest_zones_files(const struct manifest *m, struct zones_file *files)
{
    for (uint32_t i = 0u; i < m->seg_count; i++)
        files[i] = (struct zones_file){m->segs[i].filename, m->segs[i].fp1, m->segs[i].fp2, &m->segs[i].tf};
    return m->seg_count;
}

#define ZONES_MEM (UINT64_C(1) << 30 | ZONES_OR_MORE) /* for counting the points in zones, if the command has no --mem */

/* Makes the tables of zones that are missing: a set of zones for which all segments of the manifest `from`, in the folder from_dfd, have one, stays
 * complete. They don't have their names yet: zones_place(). */
static int man_make_zones(int from_dfd, const struct manifest *from, int dir_fd, const struct cand_seg *cands, uint32_t segments, uint64_t mem,
                          struct text *made, char *err, size_t err_cap)
{
    struct zones_file files[MANIFEST_MAX_SEGMENTS];
    const size_t n = manifest_zones_files(from, files);
    struct text sets = {0};
    char why[256];
    int rc = zones_sets(from_dfd, files[0].name, &sets), http;
    if (rc != 0)
        man_set_err(err, err_cap, "cannot list the folder (%s)", strerror(errno));
    for (size_t at = 0u; rc == 0 && at < sets.length; at += ZONES_MOST_SET + 1u) {
        const char *set = sets.data + at, *broken = NULL;
        struct zones_set *s = zones_open_set(from_dfd, set, 0, files, n, &http, err, err_cap);
        if (s == NULL) {
            rc = http == 404 ? 0 : -1; /* 404: this set is of no use anyway */
            continue;
        }
        struct text shapes = {0};
        const enum zonal_status read = ztable_zones(s->table[0], &shapes);
        struct zones *z = read == ZONAL_OK ? zones_read((const unsigned char *)shapes.data, shapes.length, mem, &broken) : NULL;
        if (z == NULL) {
            man_set_err(err, err_cap, "zones %s: %s", set, read == ZONAL_OK ? broken : zonal_reason(read, NULL));
            rc = -1;
        }
        for (uint32_t i = 0u; rc == 0 && i < segments; i++) {
            const struct manifest_wire_entry *e = &cands[i].entry;
            const struct zones_file file = {e->filename, e->fp1, e->fp2, &cands[i].tf};
            struct zones_result r;
            struct zones_set *has = zones_open_set(dir_fd, set, 0, &file, 1u, &http, why, sizeof why);
            if ((has == NULL || has->table[0]->zones.fp1 != s->table[0]->zones.fp1 || has->table[0]->zones.fp2 != s->table[0]->zones.fp2) &&
                zones_make(z, set, dir_fd, &file, 1u, mem, made, &r, why, sizeof why) != 1u) {
                man_set_err(err, err_cap, "zones %s of %s: %s", set, e->filename, why);
                rc = -1;
            }
            zones_close_set(has);
        }
        zones_free(z);
        free(shapes.data);
        zones_close_set(s);
    }
    free(sets.data);
    return rc;
}

/* Commits a manifest of `file_count` candidates: segments, and a rollup at most. */
static NOINLINE int commit_manifest_from_cands(int dir_fd, const char *base_name, uint64_t next_gen,
                                                   int64_t grid_anchor, uint32_t grid_step, struct cand_seg *cands,
                                                   uint32_t file_count, const struct manifest *from, int from_dfd,
                                                   const struct tilefile *const *gone, uint32_t gone_n, uint64_t mem,
                                                   struct manifest_commit_info *info_out, char *err, size_t err_cap)
{
    if (file_count > 0u)
        qsort(cands, file_count, sizeof *cands, cmp_cand_seg);
    const int had_rollup = file_count > 0u && cands[file_count - 1u].is_rollup;
    const uint32_t nc = file_count - (had_rollup ? 1u : 0u);
    if (nc == 0u || nc > MANIFEST_MAX_SEGMENTS) {
        man_set_err(err, err_cap, "segment count %" PRIu32 " outside [1, %u]", nc, MANIFEST_MAX_SEGMENTS);
        return -1;
    }
    uint64_t covers = 0u, covered_pts = 0u, total_pts = 0u, total_bytes = 0u;
    for (uint32_t i = 0u; i < file_count; i++) {
        if (i > 0u && i < nc) {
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
        if (i == nc)
            break;
        if (cands[i].entry.count > UINT64_MAX - total_pts || cands[i].entry.file_size > UINT64_MAX - total_bytes) {
            man_set_err(err, err_cap, "manifest totals overflow");
            return -1;
        }
        total_pts += cands[i].entry.count;
        total_bytes += cands[i].entry.file_size;
        if (cands[i].in_rollup) {
            covers |= UINT64_C(1) << i;
            covered_pts += cands[i].entry.count;
        }
    }
    /* A rollup stays only while its points are those of whole segments, two or more, and no others. */
    if (!had_rollup || (covers & (covers - 1u)) == 0u || covered_pts != cands[nc].entry.count) {
        covers = 0u;
        file_count = nc;
    }

    struct build_header ghdr;
    struct mapstats_notes notes;
    int read_all = 0;
    if (man_map_stats(cands, nc, from, gone, gone_n, &notes, &ghdr, &read_all, err, err_cap) != 0)
        return -1;
    if (ghdr.count != total_pts) {
        man_set_err(err, err_cap, "merged point count mismatch");
        return -1;
    }

    for (uint32_t i = 0u; i < file_count; i++) {
        struct cand_seg *c = &cands[i];
        if (man_prepare_file(dir_fd, c, err, err_cap) != 0)
            return -1;
        if (c->staged[0] != '\0' && fchmodat(dir_fd, c->staged, c->mode | S_IRUSR, 0) != 0) { /* S_IRUSR: or the next command couldn't read it */
            man_set_err(err, err_cap, "cannot put %s in place (%s)", c->entry.filename, strerror(errno));
            return -1;
        }
    }

    struct manifest_wire w;
    memset(&w, 0, sizeof w);
    w.generation = next_gen;
    w.seg_count = nc;
    w.file_count = file_count;
    w.rollup_covers = covers;
    w.grid_step = grid_step;
    w.grid_anchor = grid_anchor;
    w.t_min_q = cands[0].entry.t_data_min_q;
    w.t_max_q = cands[nc - 1u].entry.t_data_max_q;
    w.total_bytes = total_bytes;
    w.header = ghdr;
    for (uint32_t i = 0u; i < file_count; i++)
        w.entries[i] = cands[i].entry;

    /* A manifest that nobody could open must not replace one that works: read it as every reader will. */
    unsigned char wire_buf[MANIFEST_MAX_FILE_SIZE];
    size_t wire_len = 0u;
    manifest_encode_wire(&w, &notes, wire_buf, &wire_len);
    int wrc = manifest_parse_buf(wire_buf, wire_len, &w, err, err_cap);
    for (uint32_t i = 0u; i < file_count && wrc == 0; i++)
        wrc = validate_open_segment(&w, i, &cands[i].tf, err, err_cap);
    struct text tables = {0};
    if (wrc == 0 && from != NULL)
        wrc = man_make_zones(from_dfd, from, dir_fd, cands, nc, mem, &tables, err, err_cap);

    /* From here on all or nothing, even if the program is told to stop: the new files get their names, and these reach the
     * disk before the manifest does (also those that a commit cut short by a crash has left here). */
    sigset_t before;
    temp_hold_signals(&before);
    for (uint32_t i = 0u; i < file_count && wrc == 0; i++) {
        struct cand_seg *c = &cands[i];
        if (c->staged[0] == '\0')
            continue;
        if (sys_renameat(dir_fd, c->staged, dir_fd, c->entry.filename) != 0) {
            man_set_err(err, err_cap, "cannot put %s in place (%s)", c->entry.filename, strerror(errno));
            wrc = -1;
            break;
        }
        c->staged[0] = '\0';
        c->created = !c->replaces;
    }
    if (wrc == 0)
        wrc = zones_place(dir_fd, &tables, err, err_cap);
    if (wrc == 0)
        wrc = man_sync_dir_checked(dir_fd, base_name, err, err_cap);
    if (wrc == 0)
        wrc = man_write_atomic_at(dir_fd, base_name, wire_buf, wire_len, err, err_cap);
    for (uint32_t i = 0u; i < file_count && wrc == -1; i++) { /* (after -2 the manifest is in place and needs them) */
        if (cands[i].created)
            (void)unlinkat(dir_fd, cands[i].entry.filename, 0);
    }
    zones_end(dir_fd, &tables, wrc != -1); /* the manifest before this one may need tables that new ones have replaced */
    pthread_sigmask(SIG_SETMASK, &before, NULL);
    if (wrc != 0)
        return -1;
    if (info_out != NULL) {
        info_out->generation = next_gen;
        info_out->seg_count = nc;
        info_out->total_points = total_pts;
        info_out->total_bytes = total_bytes;
        info_out->read_all = read_all;
        info_out->rollup_segments = count_bits(covers);
        info_out->rollup_removed = had_rollup && covers == 0u;
    }
    return 0;
}

static void cand_fill_from_seg(struct cand_seg *dst, const struct manifest *m, uint32_t i, const char *name_override,
                               int need_copy)
{
    const struct manifest_seg *s = &m->segs[i];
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
    dst->is_rollup = i == m->seg_count;
    dst->in_rollup = !dst->is_rollup && ((m->rollup_covers >> i) & 1u) != 0u;
}

static void cand_fill_from_tf(struct cand_seg *dst, const struct tilefile *tf, const struct gpt2_epoch_slot *es,
                              uint64_t fp1, uint64_t fp2, const char cname[MANIFEST_NAME_MAX],
                              int need_copy)
{
    dst->entry = (struct manifest_wire_entry){
        .slot_index = es->slot_index,
        .t_epoch = es->t_epoch,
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
    dst->fresh = 1;
}

/* A staged temp file (a segment or a rollup), open, and what reading every byte of it back showed. */
struct staged {
    char name[256];
    int fd;
    mode_t mode; /* for the final file */
    struct stat st;
    struct verify_result vr;
};

static void man_verify_staged(void *ctx, size_t i) /* a job for parallel_run() */
{
    struct staged *f = (struct staged *)ctx + i;
    (void)tilefile_verify_fd(f->fd, (uint64_t)f->st.st_size, &f->vr);
}

/* Takes a verified new file: opens it, checks that it can be one of this manifest's, and fills in *cand_out. The commit gives
 * it its name. On failure it is gone. */
static int man_take_staged(int dfd, const struct staged *f, const char *label, const char *ds_id, int is_rollup,
                           int *have_grid_io, int64_t *grid_anchor_io, uint32_t *grid_step_io, struct cand_seg *cand_out,
                           char *err, size_t err_cap)
{
    if (strrchr(label, '/') != NULL) /* a long path would leave no room for the reason */
        label = strrchr(label, '/') + 1;
    struct tilefile_stat_snap snap;
    tilefile_stat_take(&f->st, &snap);
    struct tilefile tf;
    int opened = 0;
    if (f->vr.status != VERIFY_OK) {
        man_set_err(err, err_cap, "%.63s: %.120s", label,
                    f->vr.message[0] != '\0' ? f->vr.message : "failed full .gpt2 verification");
        goto refused;
    }
    opened = tilefile_open_v2_fd(f->fd, (uint64_t)f->st.st_size, &snap, &tf) == TILEFILE_OK;
    if (!opened) {
        man_set_err(err, err_cap, "%s: failed to open staged .gpt2", label);
        goto refused;
    }
    gpt2_drop_time_order(tf.v2);
    struct gpt2_epoch_slot es;
    uint32_t t_step = 0u;
    uint64_t fp1 = 0u, fp2 = 0u;
    memset(&es, 0, sizeof es);
    if (tf.format != TILEFILE_FORMAT_V2 || tf.header.count == 0u || tilefile_header_fingerprint(&tf, &fp1, &fp2) != 0 ||
        (!is_rollup && (!tilefile_has_time(&tf) || !tilefile_epoch_slot_info(&tf, &es) ||
                        tilefile_time_info(&tf, NULL, NULL, &t_step, NULL) != 0))) {
        man_set_err(err, err_cap, "%s: must be a non-empty .gpt2 built with --grid A:S", label);
        goto refused;
    }
    if (have_grid_io != NULL && !*have_grid_io) {
        *have_grid_io = 1;
        *grid_anchor_io = es.grid_anchor;
        *grid_step_io = t_step;
    } else if (have_grid_io != NULL && (es.grid_anchor != *grid_anchor_io || t_step != *grid_step_io)) {
        man_set_err(err, err_cap, "%s: grid (%" PRId64 ":%" PRIu32 ") disagrees with manifest (%" PRId64 ":%" PRIu32 ")",
                    label, es.grid_anchor, t_step, *grid_anchor_io, *grid_step_io);
        goto refused;
    }
    char cname[MANIFEST_NAME_MAX];
    if (format_canon_seg_name(ds_id, is_rollup ? NULL : &es.slot_index, fp1, cname, err, err_cap) != 0)
        goto refused;
    cand_fill_from_tf(cand_out, &tf, &es, fp1, fp2, cname, 0);
    cand_out->is_rollup = is_rollup;
    memcpy(cand_out->staged, f->name, sizeof cand_out->staged);
    cand_out->mode = f->mode;
    return 0;
refused:
    if (opened)
        tilefile_close(&tf);
    else
        close(f->fd);
    (void)unlinkat(dfd, f->name, 0);
    return -1;
}

static int man_open_dir_lock(const char *path, char ds_id_out[33], int *dfd_out, const char **base_out,
                             int *lock_fd_out, char *err, size_t err_cap)
{
    int dfd = -1;
    const char *base = NULL;
    if (manifest_open_folder(path, &dfd, &base, err, err_cap) != 0)
        return -1;
    if (ds_id_out != NULL && extract_manifest_id(base, ds_id_out, err, err_cap) != 0) {
        close(dfd);
        return -1;
    }
    int lock_fd = manifest_lock_folder(dfd, err, err_cap);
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
    struct staged *staged = NULL;
    size_t nstaged = 0u, taken = 0u;
    uint32_t nc = 0u;
    int have_grid = 0, rc = -1;
    int64_t grid_anchor = 0;
    uint32_t grid_step = 0u;
    uint64_t next_gen = 1u;

    struct stat mst;
    if (fstatat(dfd, base, &mst, AT_SYMLINK_NOFOLLOW) == 0) {
        if (manifest_open_at(dfd, base, MANIFEST_UNASKED, &existing, err, err_cap) != 0)
            goto done;
    } else if (errno != ENOENT) {
        man_set_err(err, err_cap, "%s: %s", manifest_path, strerror(errno));
        goto done;
    }

    cands = sys_calloc(MANIFEST_MAX_FILES, sizeof *cands);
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
        for (uint32_t i = 0u; i < existing->file_count; i++)
            cand_fill_from_seg(&cands[nc++], existing, i, NULL, 0);
    }

    /* Stage every source into dir_fd FIRST, then verify each staged file completely, on the descriptor that is used
     * from then on, before anything is taken from it. */
    staged = sys_calloc(seg_n, sizeof *staged);
    if (staged == NULL) {
        man_set_err(err, err_cap, "out of memory");
        goto done;
    }
    for (; nstaged < seg_n; nstaged++) {
        struct staged *f = &staged[nstaged];
        const char *path = seg_paths[nstaged];
        int sfd;
        do {
            sfd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        } while (sfd < 0 && errno == EINTR);
        if (sfd < 0) {
            man_set_err(err, err_cap, "%s: %s", path, strerror(errno));
            goto done;
        }
        struct stat sst;
        if (fstat(sfd, &sst) != 0 || !S_ISREG(sst.st_mode) || sst.st_size < 512) {
            close(sfd);
            man_set_err(err, err_cap, "%s: not a valid regular .gpt2 file", path);
            goto done;
        }
        f->mode = (mode_t)(sst.st_mode & 0666);
        int stg_rc = man_stage_copy_fd_at(sfd, (uint64_t)sst.st_size, dfd, ds_id, f->name, err, err_cap);
        close(sfd);
        if (stg_rc != 0)
            goto done;
        f->fd = man_openat_reg(dfd, f->name, &f->st, err, err_cap);
        if (f->fd < 0) {
            (void)unlinkat(dfd, f->name, 0);
            goto done;
        }
        f->vr.status = VERIFY_CORRUPT; /* until verified */
    }
    parallel_run(nstaged, man_verify_staged, staged);
    while (taken < nstaged) {
        const size_t i = taken++;
        if (man_take_staged(dfd, &staged[i], seg_paths[i], ds_id, 0, &have_grid, &grid_anchor, &grid_step, &cands[nc], err,
                            err_cap) != 0)
            goto done;
        nc++;
    }

    rc = commit_manifest_from_cands(dfd, base, next_gen, grid_anchor, grid_step, cands, nc, existing, dfd, NULL, 0u, ZONES_MEM,
                                    info_out, err, err_cap);

done:
    for (; taken < nstaged; taken++) {
        close(staged[taken].fd);
        (void)unlinkat(dfd, staged[taken].name, 0);
    }
    free(staged);
    cands_free(cands, nc, dfd);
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
    if (manifest_open_at(dfd, base, MANIFEST_UNASKED, &m, err, err_cap) != 0)
        goto done;
    if (m->generation == UINT64_MAX) {
        man_set_err(err, err_cap, "manifest generation overflow");
        goto done;
    }
    cands = sys_calloc(MANIFEST_MAX_FILES, sizeof *cands);
    if (cands == NULL) {
        man_set_err(err, err_cap, "out of memory");
        goto done;
    }

    uint32_t kept = 0u, dropped = 0u, gone_n = 0u;
    const struct tilefile *gone[MANIFEST_MAX_SEGMENTS];
    for (uint32_t i = 0u; i < m->file_count; i++) {
        const struct manifest_seg *s = &m->segs[i];
        int drop = 0;
        if (kind == MANIFEST_DROP_FILE)
            drop = (file_arg != NULL && strcmp(s->filename, file_arg) == 0);
        else if (i < m->seg_count) /* a rollup has no times: the commit decides if it stays */
            drop = kind == MANIFEST_DROP_BEFORE ? s->t_last < num_arg : s->slot_index == num_arg;
        if (drop) {
            dropped++;
            if (i < m->seg_count)
                gone[gone_n++] = &s->tf;
            continue;
        }
        cand_fill_from_seg(&cands[kept++], m, i, NULL, 0);
    }

    if (dropped == 0u) {
        man_set_err(err, err_cap, "no segments matched drop criteria");
    } else if (kept == 0u || cands[0].is_rollup) {
        man_set_err(err, err_cap, "cannot drop all segments (manifest requires at least 1 segment)");
    } else {
        rc = commit_manifest_from_cands(dfd, base, m->generation + 1u, m->grid_anchor, m->grid_step, cands, kept, m, dfd,
                                        gone, gone_n, ZONES_MEM, info_out, err, err_cap);
        if (rc == 0 && dropped_out != NULL)
            *dropped_out = dropped;
        if (rc == 0 && info_out != NULL) /* also if it was the file to drop */
            info_out->rollup_removed = m->rollup_covers != 0u && info_out->rollup_segments == 0u;
    }
done:
    free(cands);
    manifest_close(m);
    close(lock_fd);
    close(dfd);
    return rc;
}

/* <id>.s<slot>.<fp1>.gpt2 or <id>.rollup.<fp1>.gpt2 */
static int is_owned_segment_file(const char *ds_id, const char *name)
{
    size_t idlen = strlen(ds_id);
    size_t nlen = strlen(name);
    if (nlen < idlen + 25u || strncmp(name, ds_id, idlen) != 0 || name[idlen] != '.')
        return 0;
    if (strcmp(name + nlen - 5u, ".gpt2") != 0)
        return 0;
    size_t pos = idlen + 1u;
    if (strncmp(name + pos, "rollup.", 7u) == 0) {
        pos += 7u;
    } else {
        if (name[pos++] != 's')
            return 0;
        if (name[pos] == '-')
            pos++;
        size_t dig_start = pos;
        while (pos < nlen && name[pos] >= '0' && name[pos] <= '9')
            pos++;
        if (pos == dig_start || pos >= nlen || name[pos] != '.')
            return 0;
        pos++;
    }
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

/* Is `name` a table of zones that belongs to a segment, or one that was never finished? Puts the segment's name into `segment`. */
static int is_owned_table(const char *ds_id, const char *name, char segment[MANIFEST_NAME_MAX], int *finished)
{
    const char *end = strstr(name, ".gpt2.");
    if (end == NULL || end + 5 - name >= MANIFEST_NAME_MAX)
        return 0;
    snprintf(segment, MANIFEST_NAME_MAX, "%.*s", (int)(end + 5 - name), name);
    const size_t set = strspn(end + 6, "abcdefghijklmnopqrstuvwxyz0123456789-_");
    const char *rest = end + 6 + set;
    *finished = strcmp(rest, ".gpzt") == 0;
    return is_owned_segment_file(ds_id, segment) && set > 0u && set <= ZONES_MOST_SET &&
           (*finished || ((strncmp(rest, ".gpzt.tmp-", 10u) == 0 || strncmp(rest, ".gpzt.old-", 10u) == 0) && is_six_alnum(rest + 10)));
}

struct gc_ref {
    char name[MANIFEST_NAME_MAX];
    int has_stat;
    uint64_t dev;
    uint64_t ino;
};

/* Adds a file by its name (or "") and by what it is on the disk. */
static int gc_add_ref(struct gc_ref **refs_io, size_t *n_io, size_t *cap_io, const char *name, const struct stat *st, char *err,
                      size_t err_cap)
{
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
    snprintf(gr->name, sizeof gr->name, "%s", name);
    if (st != NULL) {
        gr->has_stat = 1;
        gr->dev = (uint64_t)st->st_dev;
        gr->ino = (uint64_t)st->st_ino;
    }
    return 0;
}

/* Returns 0, -1, or 1 if the manifest is damaged. */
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
        return 1;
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
        return 1;
    }
    /* Itself, too: where "a.GPSM" and "a.gpsm" are the same file, another name leads to it. */
    int rc = gc_add_ref(refs_io, n_io, cap_io, "", &mst, err, err_cap);
    for (uint32_t i = 0u; i < w.file_count && rc == 0; i++) {
        struct stat rst;
        const int there = fstatat(dfd, w.entries[i].filename, &rst, AT_SYMLINK_NOFOLLOW) == 0;
        rc = gc_add_ref(refs_io, n_io, cap_io, w.entries[i].filename, there ? &rst : NULL, err, err_cap);
    }
    return rc;
}

/* A stream over all of the folder. (One from a copy of dir_fd would go on where the last one ended.) */
static DIR *man_open_folder(int dir_fd, char *err, size_t err_cap)
{
    const int fd = openat(dir_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *dir = fd >= 0 ? fdopendir(fd) : NULL;
    if (dir == NULL) {
        man_set_err(err, err_cap, "cannot list the folder (%s)", strerror(errno));
        if (fd >= 0)
            close(fd);
    }
    return dir;
}

/* All files that manifests in the folder need, and the manifests. `strict`: one that is damaged is an error. */
static int gc_scan_dir_refs(int dfd, DIR *dir, int strict, struct gc_ref **refs_out, size_t *nrefs_out, char *err,
                            size_t err_cap)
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
        const int rc = gc_collect_manifest_refs(dfd, de->d_name, &refs, &nrefs, &refs_cap, err, err_cap);
        if (rc < 0 || (rc > 0 && strict)) {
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
        if (manifest_open_folder(manifest_path, &dfd, &base, err, err_cap) != 0)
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
    if (manifest_open_at(dfd, base, MANIFEST_UNASKED, &m, err, err_cap) != 0)
        goto done;
    dir = man_open_folder(dfd, err, err_cap);
    size_t nrefs = 0u;
    if (dir == NULL || gc_scan_dir_refs(dfd, dir, 1, &refs, &nrefs, err, err_cap) != 0)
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
        char segment[MANIFEST_NAME_MAX];
        int finished = 0;
        const int is_table = is_owned_table(ds_id, de->d_name, segment, &finished);
        if (!is_table && !is_owned_segment_file(ds_id, de->d_name) && !is_owned_tmp_file(ds_id, de->d_name))
            continue;
        struct stat st;
        if (fstatat(dfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode))
            continue;
        const int there = !finished || fstatat(dfd, segment, &st, AT_SYMLINK_NOFOLLOW) == 0; /* a table is needed as long as its segment is */
        if (gc_ref_matches(refs, nrefs, finished ? segment : de->d_name, there, &st))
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
        *kept_out = m->file_count;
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

int manifest_is_segment(const char *name)
{
    const size_t id = strcspn(name, ".");
    char ds_id[33];
    snprintf(ds_id, sizeof ds_id, "%.*s", (int)(id < sizeof ds_id ? id : 0u), name);
    return is_owned_segment_file(ds_id, name);
}

int manifest_refuses_output(int dir_fd, const char *name, char *err, size_t err_cap)
{
    const size_t length = strlen(name);
    if (length >= 5u && strcmp(name + length - 5u, ".gpsm") == 0) {
        man_set_err(err, err_cap, "refusing to overwrite a manifest (`manifest add` and `merge --compact` write .gpsm files)");
        return 1;
    }
    /* Whoever adds to a manifest gives its files only such names. So another name can't become one that a manifest needs
     * while this file is being written, and nobody has to wait for a lock. */
    if (manifest_is_segment(name)) {
        man_set_err(err, err_cap, "refusing to write a file with a name like those that manifests give to their segments");
        return 1;
    }
    struct stat st;
    const int there = fstatat(dir_fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0;
    DIR *dir = there ? man_open_folder(dir_fd, err, err_cap) : NULL;
    if (dir == NULL)
        return there ? -1 : 0;
    struct gc_ref *refs = NULL;
    size_t nrefs = 0u;
    int rc = gc_scan_dir_refs(dir_fd, dir, 0, &refs, &nrefs, err, err_cap);
    closedir(dir);
    if (rc == 0 && gc_ref_matches(refs, nrefs, name, 1, &st)) {
        man_set_err(err, err_cap, "refusing to overwrite a file that a manifest in this folder needs");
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
    size_t batch; /* so many blocks are read at once */
    uint64_t *keys;
    uint16_t *bkts;
    uint16_t *secs; /* within them; NULL: the files don't know them */
    size_t have;
    size_t pos;
};

/* How many blocks of each source to read at once. The times of a block's points lie all over the lower levels of the time index,
 * and what is read there is checked every time: with many blocks at once that is a small part of the work. For five months of ships
 * with 65,536 times: 1,024 blocks at once take a twentieth of the time of 64. They get an eighth of the memory: 24 bytes for a
 * point (its key, its bucket and second, and in wm_extract_times), and there 52 for each run of points, of which there are at most 65,536. */
static size_t merge_batch(uint64_t mem, size_t sources)
{
    const uint64_t each = mem / 8u / sources, runs = 65536u * 52u;
    const uint64_t blocks = (each > runs + 65536u * 24u ? (each - runs) / 24u : each / 76u) / FOR64_SUPER;
    return blocks < 1u ? 1u : blocks < WM_EXTRACT_MOST / FOR64_SUPER ? (size_t)blocks : WM_EXTRACT_MOST / FOR64_SUPER;
}

static void merge_srcs_free(struct merge_src *srcs, size_t n)
{
    for (size_t i = 0u; srcs != NULL && i < n; i++) {
        free(srcs[i].secs);
        free(srcs[i].bkts);
        free(srcs[i].keys);
        wm_cursor_free(srcs[i].wcur);
        gpt2_cursor_free(srcs[i].cur);
    }
    free(srcs);
}

static int merge_src_refill(struct merge_src *s, int timed)
{
    const uint64_t a = s->next_block * FOR64_SUPER;
    s->pos = 0u;
    s->have = 0u;
    for (size_t b = 0u, n = 0u; b < s->batch && s->next_block < s->total_blocks; b++, s->next_block++) {
        if (gpt2_read_block_keys(s->cur, s->next_block, s->keys + s->have, &n) != 0)
            return -1;
        s->have += n;
    }
    const struct wm_interval iv = {a, a + (uint64_t)s->have};
    const struct wm_time_filter all = {.hi = UINT16_MAX};
    return timed && s->have > 0u ? wm_extract_times(s->wcur, &iv, 1u, &all, 1, s->bkts, s->secs) : 0;
}

static int64_t merge_src_ts(const struct merge_src *s)
{
    return (int64_t)((uint64_t)s->t_epoch + (uint64_t)s->bkts[s->pos] * (uint64_t)s->t_step + (s->secs != NULL ? s->secs[s->pos] : 0u));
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

enum merge_kind {
    MERGE_FILE,  /* one .gpt2, with time if the inputs have it */
    MERGE_SLOT,  /* a segment in the given slot */
    MERGE_ROLLUP /* a .gpt2 without time, whatever the inputs have */
};

/* Why the writer gave up. */
static const char *merge_reason(enum build_status st)
{
    return st == BUILD_NO_MEMORY  ? "out of memory"
           : st == BUILD_BAD_TIME ? "an input's points don't have the times that its header says (gpstiles verify finds it)"
                                  : strerror(errno != 0 ? errno : EIO);
}

/* Streams `n_in` open v2 .gpt2 files directly into an open seekable `out_fp` (zero external sort). */
static NOINLINE int merge_gpt2_stream(const struct tilefile *const *tfs, size_t n_in, FILE *out_fp,
                                          int default_tmp_dfd, const struct manifest_merge_opts *opts,
                                          enum merge_kind kind, int64_t slot_anchor, uint32_t slot_step,
                                          int64_t slot_idx, struct build_header *hdr_out, char *err, size_t err_cap)
{
    if (n_in == 0u) {
        man_set_err(err, err_cap, "no inputs to merge");
        return -1;
    }
    const int force_slot = kind == MERGE_SLOT;
    int timed = kind != MERGE_ROLLUP && tilefile_has_time(tfs[0]);
    if (!timed && (force_slot || (opts != NULL && (opts->has_grid || opts->by_time)))) {
        man_set_err(err, err_cap, "%s requires timed .gpt2 inputs", force_slot || opts->has_grid ? "--grid" : "--by-time");
        return -1;
    }
    uint64_t total_points = 0u;
    int have_tb = 0;
    int64_t t_min_q_all = 0, t_max_q_all = 0;
    int64_t raw_t_min_all = 0, raw_t_max_all = 0;
    int64_t common_ep = 0, common_anchor = 0;
    uint32_t common_step = 0u;
    int all_same_step = 1, all_same_phase = 1, all_epoch_slot = 1, all_same_anchor = 1, all_by_time = 1;
    int seconds = 0, all_exact = 1; /* some inputs know their points' seconds; all do, if only because a step is a second */

    for (size_t i = 0u; i < n_in; i++) {
        if (tfs[i]->format != TILEFILE_FORMAT_V2) {
            man_set_err(err, err_cap, "merge requires v2 .gpt2 inputs");
            return -1;
        }
        char name[5];
        if (kind != MERGE_ROLLUP && gpt2_unknown_section(tfs[i]->v2, name)) {
            man_set_err(err, err_cap, "input %zu has a section %s, which this program doesn't know", i + 1u, name);
            return -1;
        }
        if (kind != MERGE_ROLLUP && tilefile_has_time(tfs[i]) != timed) {
            man_set_err(err, err_cap, "cannot mix timed and untimed .gpt2 inputs in merge");
            return -1;
        }
        if (tfs[i]->header.count > UINT64_MAX - total_points) {
            man_set_err(err, err_cap, "merged point count overflow");
            return -1;
        }
        total_points += tfs[i]->header.count;
        if (timed && tfs[i]->header.count > 0u) {
            gpt2_use_seconds(tfs[i]->v2, 1); /* a manifest may have hidden them */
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
            if (gpt2_time_order_bytes(tfs[i]->v2) == 0u)
                all_by_time = 0;
            seconds |= wp != NULL && wp->seconds;
            all_exact &= wp != NULL && (wp->seconds || stp == 1u);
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

    if (seconds && !all_exact) {
        man_set_err(err, err_cap, "some inputs know their points' seconds and others only time steps: build them all with --seconds, or none");
        return -1;
    }
    if (seconds) { /* then nothing is rounded: it becomes the file that `build` makes from all the points */
        t_min_q_all = raw_t_min_all;
        t_max_q_all = raw_t_max_all;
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
            if ((force_slot ? gpt2_slot_epoch(target_anchor, target_step, target_slot, &ep)
                            : gpt2_compute_epoch_slot(target_anchor, target_step, t_min_q_all, &target_slot, &ep)) != 0 ||
                gpt2_slot_wm_params(target_anchor, target_step, target_slot, t_min_q_all, t_max_q_all, &wm_p) != 0) {
                if (own_tmp_dfd >= 0)
                    close(own_tmp_dfd);
                man_set_err(err, err_cap, force_slot ? "merged time range does not fit inside target epoch slot"
                                                     : "merged inputs span multiple slots on requested --grid");
                return -1;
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
            wm_p.t_max = out_tmax; /* in the same bucket as t_max_q_all */
            wm_ptr = &wm_p;
            write_slot = 1;
            out_anchor = target_anchor;
            out_slot = target_slot;
        } else {
            if (!all_same_step || (!all_same_phase && !seconds)) {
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
            if (raw_t_max_all >= t_max_q_all && (uint64_t)raw_t_max_all - (uint64_t)t_max_q_all < common_step)
                wm_p.t_max = raw_t_max_all; /* the last time itself, not only its bucket */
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
    const int with_times = timed && (all_by_time || (opts != NULL && opts->by_time)); /* does nothing for a file without points */
    bst = with_times ? gpt2_writer_set_time_order(w) : BUILD_OK;
    if (bst == BUILD_OK && seconds)
        bst = gpt2_writer_set_seconds(w);

    struct merge_src *srcs = sys_calloc(n_in, sizeof *srcs);
    size_t *heap = sys_calloc(n_in, sizeof *heap);
    struct mapstats_count stats;
    int rc = -1;
    if (mapstats_count_start(&stats) != 0 || srcs == NULL || heap == NULL || bst != BUILD_OK) {
        man_set_err(err, err_cap, bst == BUILD_STEP_TOO_LONG  ? "to keep the points' seconds, a time step can have at most 65536"
                                  : bst == BUILD_TEMP_ERROR ? "cannot create a temporary file for the points' seconds"
                                                            : "out of memory allocating merge state");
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
        srcs[i].batch = merge_batch(mem_budget, n_in);
        if (srcs[i].batch > srcs[i].total_blocks)
            srcs[i].batch = srcs[i].total_blocks != 0u ? (size_t)srcs[i].total_blocks : 1u;
        srcs[i].keys = sys_malloc(srcs[i].batch * FOR64_SUPER * sizeof *srcs[i].keys);
        srcs[i].bkts = timed ? sys_malloc(srcs[i].batch * FOR64_SUPER * sizeof *srcs[i].bkts) : NULL;
        srcs[i].secs = seconds ? sys_malloc(srcs[i].batch * FOR64_SUPER * sizeof *srcs[i].secs) : NULL;
        if (srcs[i].keys == NULL || (timed && srcs[i].bkts == NULL) || (seconds && srcs[i].secs == NULL)) {
            man_set_err(err, err_cap, "out of memory");
            goto cleanup;
        }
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

    errno = 0;
    while (hn > 0u) {
        struct merge_src *s = &srcs[heap[0]];
        uint64_t code = s->keys[s->pos];
        int64_t ts = timed ? merge_src_ts(s) : 0;
        s->pos++;

        mapstats_count_point(&stats, &ghdr, code);
        bst = timed ? gpt2_writer_push_timed(w, code, ts) : gpt2_writer_push(w, code);
        if (bst != BUILD_OK) {
            man_set_err(err, err_cap, "can't write the merged .gpt2: %s", merge_reason(bst));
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

    mapstats_count_end(&stats, &ghdr);
    merge_srcs_free(srcs, n_in); /* the writer takes all of the memory now */
    srcs = NULL;
    bst = gpt2_writer_finish(w, &ghdr);
    if (bst != BUILD_OK) {
        man_set_err(err, err_cap, "can't write the merged .gpt2: %s", merge_reason(bst));
        goto cleanup;
    }
    if (hdr_out != NULL)
        *hdr_out = ghdr;
    rc = 0;

cleanup:
    merge_srcs_free(srcs, n_in);
    free(heap);
    free(stats.hist);
    gpt2_writer_free(w);
    if (own_tmp_dfd >= 0)
        close(own_tmp_dfd);
    return rc;
}

/* Merges some files of `m` into one new file in dfd: segments of one slot into a segment, or any files into a rollup. */
static NOINLINE int man_merge_files(const struct manifest *m, const uint32_t *files, uint32_t n, int is_rollup,
                                        const struct manifest_merge_opts *opts, int dfd, const char *ds_id,
                                        struct cand_seg *cand_out, char *err, size_t err_cap)
{
    const struct tilefile *grp[MANIFEST_MAX_FILES];
    mode_t mode = man_default_mode();
    struct stat st;
    if (m->manifest_fd >= 0 && fstat(m->manifest_fd, &st) == 0)
        mode = (mode_t)(st.st_mode & 0666);
    for (uint32_t k = 0u; k < n; k++) {
        grp[k] = &m->segs[files[k]].tf;
        if (grp[k]->v2 != NULL && fstat(gpt2_fd(grp[k]->v2), &st) == 0)
            mode &= (mode_t)(st.st_mode & 0666);
    }
    if ((mode & 0600) == 0)
        mode |= 0600;
    struct staged f = {.mode = mode};
    int tfd = man_create_tmp_at(dfd, ds_id, f.name, sizeof f.name);
    if (tfd < 0) {
        man_set_err(err, err_cap, "cannot create a temp file to merge into (%s)", strerror(errno));
        return -1;
    }
    FILE *tfp = sys_fdopen(tfd, "w+b");
    if (tfp == NULL) {
        int e = errno;
        close(tfd);
        (void)unlinkat(dfd, f.name, 0);
        man_set_err(err, err_cap, "fdopen failed (%s)", strerror(e));
        return -1;
    }
    int mrc = merge_gpt2_stream(grp, n, tfp, dfd, opts, is_rollup ? MERGE_ROLLUP : MERGE_SLOT, m->grid_anchor,
                                m->grid_step, m->segs[files[0]].slot_index, NULL, err, err_cap);
    int ok = (mrc == 0) && (sys_fflush(tfp) == 0) && (man_sync_fd(fileno(tfp)) == 0);
    if (sys_fclose(tfp) != 0)
        ok = 0;
    if (!ok) {
        (void)unlinkat(dfd, f.name, 0);
        if (err != NULL && err[0] == '\0')
            man_set_err(err, err_cap, "failed flushing the merged file");
        return -1;
    }
    f.fd = man_openat_reg(dfd, f.name, &f.st, err, err_cap);
    if (f.fd < 0) {
        (void)unlinkat(dfd, f.name, 0);
        return -1;
    }
    man_verify_staged(&f, 0u);
    return man_take_staged(dfd, &f, "merged file", ds_id, is_rollup, NULL, NULL, NULL, cand_out, err, err_cap);
}

int manifest_cmd_rollup(const char *manifest_path, const struct manifest_merge_opts *opts,
                        struct manifest_commit_info *info_out, char *err, size_t err_cap)
{
    int dfd = -1, lock_fd = -1, rc = -1;
    const char *base = NULL;
    char ds_id[33];
    if (man_open_dir_lock(manifest_path, ds_id, &dfd, &base, &lock_fd, err, err_cap) != 0)
        return -1;
    struct manifest *m = NULL;
    struct cand_seg *cands = NULL;
    uint32_t nc = 0u, files[MANIFEST_MAX_FILES];
    if (manifest_open_at(dfd, base, MANIFEST_UNASKED, &m, err, err_cap) != 0)
        goto done;
    /* An older rollup and the segments it doesn't cover hold all points, in fewer files. */
    const uint32_t n = manifest_files_to_ask(m, 0, 0, 0, 0, files);
    if (n < 2u) { /* one segment, or a rollup of them all: nothing to gain */
        if (info_out != NULL)
            *info_out = (struct manifest_commit_info){.generation = m->generation,
                                                      .seg_count = m->seg_count,
                                                      .total_points = m->header.count,
                                                      .total_bytes = m->total_bytes,
                                                      .rollup_segments = count_bits(m->rollup_covers)};
        rc = 0;
        goto done;
    }
    if (m->generation == UINT64_MAX) {
        man_set_err(err, err_cap, "manifest generation overflow");
        goto done;
    }
    cands = sys_calloc(MANIFEST_MAX_FILES, sizeof *cands);
    if (cands == NULL) {
        man_set_err(err, err_cap, "out of memory");
        goto done;
    }
    for (; nc < m->seg_count; nc++) {
        cand_fill_from_seg(&cands[nc], m, nc, NULL, 0);
        cands[nc].in_rollup = 1;
    }
    if (man_merge_files(m, files, n, 1, opts, dfd, ds_id, &cands[nc], err, err_cap) != 0)
        goto done;
    if (memcmp(&cands[nc++].tf.header, &m->header, sizeof m->header) != 0) {
        man_set_err(err, err_cap, "the segments' points don't match the manifest: run gpstiles verify");
        goto done;
    }
    rc = commit_manifest_from_cands(dfd, base, m->generation + 1u, m->grid_anchor, m->grid_step, cands, nc, m, dfd, NULL, 0u, ZONES_MEM,
                                    info_out, err, err_cap);
done:
    cands_free(cands, nc, dfd);
    manifest_close(m);
    close(lock_fd);
    close(dfd);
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
        if (manifest_open_folder(dst_path, &dst_dfd, &dst_base, err, err_cap) != 0)
            return -1;
        in_dfd = dst_dfd;
        in_base = dst_base;
        same_dir = 1;
    } else {
        if (manifest_open_folder(in_manifest, &in_dfd, &in_base, err, err_cap) != 0)
            return -1;
        own_in_dfd = 1;
        if (manifest_open_folder(dst_path, &dst_dfd, &dst_base, err, err_cap) != 0) {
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
    uint32_t nc = 0u;

    lock1 = manifest_lock_folder(dst_dfd, err, err_cap);
    if (lock1 < 0)
        goto done;

    /* Open input strictly through the pinned directory fd (dst_dfd when same_dir!). */
    if (manifest_open_at(same_dir ? dst_dfd : in_dfd, in_base, MANIFEST_UNASKED, &m, err, err_cap) != 0)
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
        if (manifest_open_at(dst_dfd, dst_base, MANIFEST_UNASKED, &dst_existing, err, err_cap) != 0)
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

    cands = sys_calloc(MANIFEST_MAX_FILES, sizeof *cands);
    if (cands == NULL) {
        man_set_err(err, err_cap, "out of memory");
        goto done;
    }

    uint32_t i = 0u;
    while (i < m->file_count) {
        uint32_t j = i + 1u;
        while (j < m->seg_count && m->segs[j].slot_index == m->segs[i].slot_index)
            j++;
        const int lacks_order = opts != NULL && opts->by_time && i < m->seg_count && gpt2_time_order_bytes(m->segs[i].tf.v2) == 0u;
        if (j - i == 1u && !lacks_order) { /* alone in its slot, or the rollup */
            const struct manifest_seg *s = &m->segs[i];
            char cname[MANIFEST_NAME_MAX];
            if (format_canon_seg_name(ds_id, i < m->seg_count ? &s->slot_index : NULL, s->fp1, cname, err, err_cap) != 0)
                goto done;
            cand_fill_from_seg(&cands[nc++], m, i, cname, (!same_dir || strcmp(cname, s->filename) != 0));
        } else {
            uint32_t files[MANIFEST_MAX_SEGMENTS];
            int in_rollup = 1; /* only if the rollup holds the points of all segments joined here */
            for (uint32_t k = i; k < j; k++) {
                files[k - i] = k;
                in_rollup = in_rollup && ((m->rollup_covers >> k) & 1u) != 0u;
            }
            if (man_merge_files(m, files, j - i, 0, opts, dst_dfd, ds_id, &cands[nc], err, err_cap) != 0)
                goto done;
            cands[nc++].in_rollup = in_rollup;
        }
        i = j;
    }

    for (uint32_t k = 0u; k < nc; k++)
        cands[k].fresh = 0; /* joining segments changes no point */
    rc = commit_manifest_from_cands(dst_dfd, dst_base, next_gen, m->grid_anchor, m->grid_step, cands, nc, m, same_dir ? dst_dfd : in_dfd,
                                    NULL, 0u, opts != NULL && opts->mem_given ? opts->mem_bytes : ZONES_MEM, info_out, err, err_cap);

done:
    cands_free(cands, nc, dst_dfd);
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
    if (manifest_open_folder(out_gpt2, &out_dfd, &out_base, err, err_cap) != 0)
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
            if (manifest_open(inputs[i], MANIFEST_UNASKED, &om, err, err_cap) != 0)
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
            if (owned_tfs[owned_n].v2 != NULL)
                gpt2_drop_time_order(owned_tfs[owned_n].v2); /* before the next one comes */
            all_tfs[all_n++] = &owned_tfs[owned_n];
            owned_n++;
        }
    }

    /* Refuse to overwrite any live input manifest or segment (checked by exact device + inode), or a file that a
     * manifest beside the output names. */
    if (man_out_aliases_inputs(out_dfd, out_base, out_gpt2, opened_mans, opened_mans_n, all_tfs, all_n, err,
                               err_cap) != 0 ||
        manifest_refuses_output(out_dfd, out_base, err, err_cap) != 0)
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
    int mrc = merge_gpt2_stream(all_tfs, all_n, tfp, out_dfd, opts, MERGE_FILE, 0, 0u, 0, &ghdr, err, err_cap);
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
        tilefile_stat_take(&vst, &vsnap);
        struct tilefile vtf;
        if (tilefile_open_v2_fd(vfd, (uint64_t)vst.st_size, &vsnap, &vtf) != TILEFILE_OK) {
            close(vfd);
            (void)unlinkat(out_dfd, tmp_name, 0);
            man_set_err(err, err_cap, "merged output %s failed open verification", out_gpt2);
            goto done;
        }
        tilefile_close(&vtf);
    }
    if (manifest_refuses_output(out_dfd, out_base, err, err_cap) != 0) { /* a manifest may need it by now */
        (void)unlinkat(out_dfd, tmp_name, 0);
        goto done;
    }
    if (sys_renameat(out_dfd, tmp_name, out_dfd, out_base) != 0) {
        int re = errno;
        (void)unlinkat(out_dfd, tmp_name, 0);
        man_set_err(err, err_cap, "atomic rename to %s failed (%s)", out_gpt2, strerror(re));
        goto done;
    }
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
