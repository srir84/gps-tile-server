/* fuzz_gpt2.c: libFuzzer target 2 — fuzzes gpt2_open_buf(), tilefile_verify_buf(), and all spatial
 * and timed queries with a bottom-up CRC-repairing LLVMFuzzerCustomMutator (superblocks -> pyramid
 * blobs -> dir -> pidx -> WM chunks/tables -> header LAST) plus a verify-vs-query brute-force
 * cross-oracle (DESIGN §12.9, TESTING §9).
 * catches: .gpt2 parser crashes/UB/OOB, verify-vs-open divergence, transposed tile pixels, shifted
 * histogram bins, wrong counts of a window that begins and ends within time steps, a point with another time than its own, corrupt
 * superblocks, WM chunks or seconds escaping full scans, and wrong answers about the points' values and tracks (ask_values.h). */
#define _POSIX_C_SOURCE 200809L

#include "fuzz_targets.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "ahead.h"
#include "area.h"
#include "ask_values.h"
#include "build.h"
#include "for64.h"
#include "geo.h"
#include "gpt2.h"
#include "import.h"
#include "rows_in_box.h"
#include "threadctx.h"
#include "tilefile.h"
#include "tracks.h"
#include "verify.h"
#include "wm.h"

#define FUZZ_GPT2_CTRL_LEN 16u
#define FUZZ_GPT2_ORACLE_MAX_N ASK_POINTS

static uint64_t g_tile_counts[GPT2_TILE_PIXELS];
static uint64_t g_tile_counts_t[GPT2_TILE_PIXELS];

static uint64_t g_gpt2_verified_hits, g_gpt2_by_time_hits, g_gpt2_seconds_hits, g_gpt2_values_hits, g_gpt2_tracks_hits;

uint64_t fuzz_gpt2_verified_hits(void)
{
    return g_gpt2_verified_hits;
}

uint64_t fuzz_gpt2_by_time_hits(void)
{
    return g_gpt2_by_time_hits;
}

uint64_t fuzz_gpt2_seconds_hits(void)
{
    return g_gpt2_seconds_hits;
}

uint64_t fuzz_gpt2_values_hits(void)
{
    return g_gpt2_values_hits;
}

uint64_t fuzz_gpt2_tracks_hits(void)
{
    return g_gpt2_tracks_hits;
}

static void fuzz_abort(void)
{
    abort();
}

/* No read is slow in a file in memory, so nothing would ever be said about what is read next (src/ahead.h). It is said all the same if
 * one was slow before the question, and behind everything that was said. All of it must lie in the file. */
static uint64_t g_file_size, g_said;

static void slow_read(void)
{
    struct threadctx *t = threadctx_get();
    if (t != NULL)
        t->waited = 1;
}

static int hear(int said, uint64_t off, uint64_t size)
{
    if (said && (size == 0u || off > g_file_size || size > g_file_size - off))
        fuzz_abort();
    g_said++;
    slow_read();
    return 1;
}

uint64_t fuzz_gpt2_said(void)
{
    return g_said;
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

/* The questions about values follow from the control bytes, too. */
static uint64_t seed_of(const uint8_t ctrl[FUZZ_GPT2_CTRL_LEN])
{
    return le64(ctrl) * UINT64_C(0x9E3779B97F4A7C15) ^ le64(ctrl + 8);
}

#ifdef GPSTILES_LIBFUZZER
static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t prng_next(uint32_t *state)
{
    uint32_t x = *state;
    if (x == 0u)
        x = 0x6d2b79f5u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static int range_ok(size_t size, uint64_t off, uint64_t len)
{
    return off <= (uint64_t)size && len <= (uint64_t)size - off;
}

/* The record of a section in the file's header; NULL: it has none of this name. */
static uint8_t *section_record(uint8_t *buf, const char *name)
{
    for (size_t at = 408u; at < 504u && (le32(buf + 20) & GPT2_FLAG_SECTIONS) != 0u; at += 24u)
        if (memcmp(buf + at, name, 4u) == 0)
            return buf + at;
    return NULL;
}

/* The section with the points' values, or that with their tracks. */
struct lanes {
    uint8_t *rec;    /* in the file's header */
    uint32_t head;   /* bytes in front of the pages, */
    uint64_t others; /* of which so many, the first ones, tell of no blocks */
    uint32_t columns, names[COLUMNS_ROOM]; /* how many names each one has; 0: it is no category */
};

/* The list of columns says it. Returns 0 if there is none, or it can't be read. */
static int lanes_of_values(uint8_t *buf, size_t size, struct lanes *l)
{
    *l = (struct lanes){.rec = section_record(buf, GPT2_VALUES)};
    const uint64_t off = l->rec != NULL ? le64(l->rec + 8) : 0u, len = l->rec != NULL ? le64(l->rec + 16) : 0u;
    if (!range_ok(size, off, len) || len <= COLUMNS_HEAD)
        return 0;
    l->columns = le32(buf + off + 4);
    l->head = le32(buf + off + 8);
    if (l->columns == 0u || l->columns > COLUMNS_MOST || l->head < COLUMNS_HEAD + l->columns * COLUMNS_RECORD || l->head > len)
        return 0;
    for (uint32_t c = 0u; c < l->columns; c++) {
        const uint8_t *const column = buf + off + COLUMNS_HEAD + c * COLUMNS_RECORD;
        l->names[c] = column[52] == 2u ? le32(column + 44) : 0u;
    }
    return 1;
}

static int lanes_of_tracks(uint8_t *buf, size_t size, const struct lanes *values, struct lanes *l)
{
    *l = (struct lanes){.rec = section_record(buf, GPT2_TRACKS), .head = TRACKS_HEAD, .columns = TRACK_VALUES};
    const uint64_t off = l->rec != NULL ? le64(l->rec + 8) : 0u, len = l->rec != NULL ? le64(l->rec + 16) : 0u;
    if (!range_ok(size, off, len) || len < TRACKS_HEAD || le32(buf + off + 4) >= values->columns)
        return 0;
    const uint32_t who = le32(buf + off + 4);
    l->others = tracks_pages(values->names[who]);
    for (uint32_t c = 0u; c < values->columns; c++)
        if (c != who)
            l->names[l->columns++] = values->names[c];
    return 1;
}

/* Each block's CRC-32 in the entry of its page. The pages' and the head's own make the section's, and that one goes into each of them. With `sums` an entry also gets what its
 * block's numbers lead to, if they are packed as they must be: then the file has other values, and if it has its points only by place it is right again.
 * blocks, by_time: how many the section has in its first order and by time; those by time have in_block[] points. */
static void repair_lanes(uint8_t *buf, size_t size, const struct lanes *l, uint64_t in_first, uint64_t by_time, const uint16_t *in_block, int sums)
{
    static uint32_t v[VALUES_BLOCK];
    static uint8_t block[VALUES_BLOCK_BYTES + 8u], again[VALUES_BLOCK_BYTES + 8u];
    uint8_t *const rec = l->rec;
    const uint64_t off = le64(rec + 8), len = le64(rec + 16), n = le64(buf + 24);
    if (in_first > size || by_time > size)
        return;
    const uint32_t columns = l->columns, list = l->head;
    const uint64_t first_pages = l->others + values_pages(in_first, columns), pages = first_pages + values_pages(by_time, columns);
    if (pages > (len - list) / VALUES_PAGE)
        return;
    uint8_t *const page = buf + off + list;
    for (uint64_t j = l->others; j < pages; j++) {
        uint64_t at = le64(page + j * VALUES_PAGE);
        const int timed = j >= first_pages;
        const uint64_t in_order = j - (timed ? first_pages : l->others), blocks = in_order / columns * VALUES_PAGE_BLOCKS;
        for (uint32_t i = 0u; i < VALUES_PAGE_BLOCKS; i++) {
            uint8_t *const entry = page + j * VALUES_PAGE + 8u + i * VALUES_ENTRY;
            const uint32_t head = le32(entry), bytes = head & 0xFFFFu;
            if (bytes == 0u || !range_ok(size, at, bytes))
                continue;
            struct values_entry e = {bytes, head >> 16, 0u, le32(entry + 8), le32(entry + 12), le64(entry + 16)}, want;
            const uint64_t b = blocks + i, before = b * VALUES_BLOCK, points = timed ? (b < by_time ? in_block[b] : 0u) : before < n ? n - before : 0u;
            if (sums && points != 0u && bytes <= VALUES_BLOCK_BYTES && e.least <= e.most) {
                const size_t in = points < VALUES_BLOCK ? (size_t)points : VALUES_BLOCK;
                memset(block, 0, sizeof block);
                memcpy(block, buf + at, bytes);
                if (values_block_ok(block, &e, in)) {
                    values_unpack(block, &e, in, v);
                    values_pack(v, in, l->names[in_order % columns] != 0u, again, &want);
                    if (want.size == bytes && memcmp(again, block, bytes) == 0) {
                        put32(entry, bytes | want.none << 16);
                        put32(entry + 8, want.least);
                        put32(entry + 12, want.most);
                        put64(entry + 16, want.sum);
                    }
                }
            }
            put32(entry + 4, (uint32_t)crc32(0u, buf + at, bytes));
            at += bytes;
        }
    }
    for (int all_known = 0; all_known < 2; all_known++) {
        uint32_t all = 0u;
        for (uint64_t j = 0u; j <= pages; j++) {
            uint8_t *const chunk = j == 0u ? buf + off + 4u : page + (j - 1u) * VALUES_PAGE, *const stored = j == 0u ? buf + off : chunk + VALUES_PAGE - 4u;
            const uint32_t payload = (uint32_t)crc32(0u, chunk, j == 0u ? list - 4u : VALUES_PAGE - 4u);
            uint8_t one[4];
            put32(one, payload);
            all = (uint32_t)crc32(all, one, sizeof one);
            if (all_known)
                put32(stored, wm_seconds_crc(payload, le32(rec + 4), j));
        }
        put32(rec + 4, all);
    }
}

/* Bottom-up bounds-checked CRC repair for a .gpt2 payload (superblocks -> pyramid blobs -> dir ->
 * pidx -> WM chunks/tables -> sections -> header LAST). Returns 1 if header looked like GPSTILE2. */
static int repair_gpt2_crcs(uint8_t *buf, size_t size, int fix_wm_struct, int skip_section)
{
    if (size < GPT2_HEADER_SIZE || memcmp(buf, GPT2_MAGIC, 8) != 0)
        return 0;

    uint64_t n = le64(buf + 24);
    uint64_t B = le64(buf + 280);
    uint64_t P = le64(buf + 288);
    uint64_t dir_off = le64(buf + 312);
    uint64_t pidx_off = le64(buf + 320);
    uint32_t flags = le32(buf + 20);

    /* 1. Superblock CRCs -> directory block_crcs -> dir_crc32. */
    if (B <= ((uint64_t)size / 20u) && range_ok(size, dir_off, B * 20u + 8u)) {
        uint64_t bo_off = dir_off + B * 8u;
        uint64_t bc_off = bo_off + (B + 1u) * 8u;
        if (skip_section != 1) {
            for (uint64_t b = 0u; b < B; b++) {
                uint64_t o0 = le64(buf + bo_off + b * 8u);
                uint64_t o1 = le64(buf + bo_off + (b + 1u) * 8u);
                if (o1 > o0 && range_ok(size, o0, o1 - o0)) {
                    uint32_t c = (uint32_t)crc32(0u, buf + o0, (uInt)(o1 - o0));
                    put32(buf + bc_off + b * 4u, c);
                }
            }
        }
        if (skip_section != 2) {
            uint32_t dc = (uint32_t)crc32(0u, buf + dir_off, (uInt)(B * 20u + 8u));
            put32(buf + 336, dc);
        }
    }

    /* 2. Pyramid blob CRCs -> pidx[].crc32 -> pidx_crc32. */
    if (P <= ((uint64_t)size / GPT2_PENTRY_WIRE_SIZE) && range_ok(size, pidx_off, P * GPT2_PENTRY_WIRE_SIZE)) {
        if (skip_section != 3) {
            for (uint64_t i = 0u; i < P; i++) {
                uint8_t *rec = buf + pidx_off + i * GPT2_PENTRY_WIRE_SIZE;
                uint64_t foff = le64(rec + 8);
                uint32_t clen = le32(rec + 24);
                if (clen > 0u && range_ok(size, foff, clen)) {
                    uint32_t bc = (uint32_t)crc32(0u, buf + foff, (uInt)clen);
                    put32(rec + 28, bc);
                }
            }
        }
        if (skip_section != 4) {
            uint32_t pc = P > 0u ? (uint32_t)crc32(0u, buf + pidx_off, (uInt)(P * GPT2_PENTRY_WIRE_SIZE)) : 0u;
            put32(buf + 340, pc);
        }
    }

    /* 3. WM chunks (optional structural prefix1/tail/ones rebuild) -> chunk_crcs -> wm_crc32. */
    if ((flags & GPT2_FLAG_WM_TIME) != 0u) {
        uint64_t wm_off = le64(buf + 344);
        uint64_t wm_bytes = le64(buf + 352);
        uint32_t wm_bits = le32(buf + 376);
        if (wm_bits >= 1u && wm_bits <= WM_MAX_BITS && wm_bytes >= WM_HEADER_SIZE &&
            range_ok(size, wm_off, wm_bytes) && memcmp(buf + wm_off, WM_MAGIC, 8) == 0) {
            uint64_t lpl = le64(buf + wm_off + 24);
            if (lpl > 0u && lpl <= wm_bytes / WM_LINE_BYTES) {
                uint64_t cpl = (lpl + WM_CHUNK_LINES - 1u) / WM_CHUNK_LINES;
                uint64_t lvl_bytes = lpl * WM_LINE_BYTES;
                uint64_t tot_chks = (uint64_t)wm_bits * cpl;
                uint64_t crc_off = wm_off + WM_HEADER_SIZE + (uint64_t)wm_bits * lvl_bytes;
                uint64_t ones_off = crc_off + tot_chks * 4u;
                if (tot_chks <= wm_bytes / 6u && range_ok(size, crc_off, tot_chks * 6u) &&
                    ones_off + tot_chks * 2u == wm_off + wm_bytes) {
                    if (fix_wm_struct && n > 0u && lpl == n / WM_LINE_BITS + 1u) {
                        for (uint32_t d = 0u; d < wm_bits; d++) {
                            uint64_t loff = wm_off + WM_HEADER_SIZE + (uint64_t)d * lvl_bytes;
                            uint64_t running = 0u;
                            for (uint64_t chk = 0u; chk < cpl; chk++) {
                                uint64_t fl = chk * WM_CHUNK_LINES;
                                uint64_t nl = lpl - fl < WM_CHUNK_LINES ? lpl - fl : WM_CHUNK_LINES;
                                uint64_t chk_pc = 0u;
                                for (uint64_t li = 0u; li < nl; li++) {
                                    uint64_t abs_l = fl + li;
                                    uint8_t *lp = buf + loff + abs_l * WM_LINE_BYTES;
                                    put64(lp, running);
                                    uint64_t base = abs_l * WM_LINE_BITS;
                                    uint64_t nb = base < n ? (n - base < WM_LINE_BITS ? n - base : WM_LINE_BITS) : 0u;
                                    uint64_t lpc = 0u;
                                    for (unsigned k = 0u; k < 7u; k++) {
                                        uint64_t w = le64(lp + 8u + 8u * k);
                                        uint64_t ws = (uint64_t)k * 64u;
                                        if (ws >= nb)
                                            w = 0u;
                                        else if (nb - ws < 64u)
                                            w &= (UINT64_C(1) << (unsigned)(nb - ws)) - 1u;
                                        put64(lp + 8u + 8u * k, w);
                                        lpc += (uint64_t)wm_popcount64(w);
                                    }
                                    running += lpc;
                                    chk_pc += lpc;
                                }
                                put16(buf + ones_off + ((uint64_t)d * cpl + chk) * 2u, (uint16_t)chk_pc);
                            }
                            put64(buf + wm_off + 64u + 8u * d, n >= running ? n - running : 0u);
                        }
                    }
                    if (skip_section != 5) {
                        for (uint32_t d = 0u; d < wm_bits; d++) {
                            uint64_t loff = wm_off + WM_HEADER_SIZE + (uint64_t)d * lvl_bytes;
                            for (uint64_t chk = 0u; chk < cpl; chk++) {
                                uint64_t fl = chk * WM_CHUNK_LINES;
                                uint64_t nl = lpl - fl < WM_CHUNK_LINES ? lpl - fl : WM_CHUNK_LINES;
                                uint32_t cc = (uint32_t)crc32(0u, buf + loff + fl * WM_LINE_BYTES,
                                                              (uInt)(nl * WM_LINE_BYTES));
                                put32(buf + crc_off + ((uint64_t)d * cpl + chk) * 4u, cc);
                            }
                        }
                        uint32_t wc = (uint32_t)crc32(0u, buf + wm_off, WM_HEADER_SIZE);
                        wc = (uint32_t)crc32(wc, buf + crc_off, (uInt)(tot_chks * 6u));
                        put32(buf + 372, wc);
                    }
                }
            }
        }
    }

    /* 4. The points' seconds: the CRC-32s of all chunks' numbers make the section's, and that one goes into each chunk's own. */
    uint8_t *rec = section_record(buf, GPT2_SECONDS);
    if (rec != NULL && skip_section != 8) {
        enum { CHUNK = WM_CHUNK_LINES * WM_LINE_BYTES };
        const uint64_t off = le64(rec + 8), chunks = le64(rec + 16) / CHUNK;
        for (int all_known = 0; all_known < 2 && range_ok(size, off, chunks * CHUNK); all_known++) {
            uint32_t all = 0u;
            for (uint64_t j = 0u; j < chunks; j++) {
                uint8_t *chunk = buf + off + j * CHUNK, one[4];
                const uint32_t numbers = (uint32_t)crc32(0u, chunk, CHUNK - 4u);
                put32(one, numbers);
                all = (uint32_t)crc32(all, one, sizeof one);
                if (all_known)
                    put32(chunk + CHUNK - 4u, wm_seconds_crc(numbers, le32(rec + 4), j));
            }
            put32(rec + 4, all);
        }
    }

    /* 5. The points by time: each block's CRC, then that of the tables. */
    uint64_t by_time = 0u; /* blocks */
    static uint16_t in_block[65536];
    rec = section_record(buf, GPT2_TIME_ORDER);
    if (rec != NULL) {
        const uint64_t off = le64(rec + 8), len = le64(rec + 16), wm_off = le64(buf + 344);
        const uint64_t buckets = range_ok(size, wm_off, WM_HEADER_SIZE) ? (uint64_t)le32(buf + wm_off + 48u) + 1u : 0u;
        if (range_ok(size, off, len) && buckets > 0u && buckets <= len / 8u) {
            const uint64_t ends = off + len - buckets * 8u;
            uint64_t blocks = 0u, sum = 0u;
            for (uint64_t k = 0u; k < buckets; k++) {
                const uint64_t end = le64(buf + ends + 8u * k);
                if (end < sum || end - sum > size)
                    return 1;
                for (; sum < end; blocks++) {
                    const uint64_t in = end - sum < FOR64_SUPER ? end - sum : FOR64_SUPER;
                    if (blocks < sizeof in_block / sizeof *in_block)
                        in_block[blocks] = (uint16_t)in;
                    sum += in;
                }
            }
            by_time = blocks;
            if (skip_section != 7 && blocks * 20u + 8u <= ends - off) {
                const uint64_t dir = ends - blocks * 20u - 8u;
                for (uint64_t b = 0u; b < blocks; b++) {
                    const uint64_t from = le64(buf + dir + (blocks + b) * 8u), to = le64(buf + dir + (blocks + b + 1u) * 8u);
                    if (to > from && range_ok(size, from, to - from))
                        put32(buf + dir + (2u * blocks + 1u) * 8u + 4u * b, (uint32_t)crc32(0u, buf + from, (uInt)(to - from)));
                }
                put32(rec + 4, (uint32_t)crc32(0u, buf + dir, (uInt)(off + len - dir)));
            }
        }
    }

    /* 6. The points' values, and their tracks. */
    struct lanes values, tracks;
    if (lanes_of_values(buf, size, &values)) {
        if (skip_section != 9)
            repair_lanes(buf, size, &values, B, by_time, in_block, fix_wm_struct && by_time <= sizeof in_block / sizeof *in_block);
        if (skip_section != 10 && lanes_of_tracks(buf, size, &values, &tracks))
            repair_lanes(buf, size, &tracks, B, 0u, in_block, fix_wm_struct);
    }

    /* 7. Header CRC-32 LAST. */
    if (skip_section != 6) {
        uint8_t hcopy[GPT2_HEADER_SIZE];
        memcpy(hcopy, buf, GPT2_HEADER_SIZE);
        memset(hcopy + 16, 0, 4);
        uint32_t hc = (uint32_t)crc32(0u, hcopy, GPT2_HEADER_SIZE);
        put32(buf + 16, hc);
    }
    return 1;
}

extern size_t LLVMFuzzerMutate(uint8_t *Data, size_t Size, size_t MaxSize);

size_t LLVMFuzzerCustomMutator(uint8_t *Data, size_t Size, size_t MaxSize, unsigned int Seed)
{
    uint32_t rng = (uint32_t)Seed ^ 0x9e3779b9u;
    uint32_t roll = prng_next(&rng) % 100u;

    int has_ctrl = Size >= FUZZ_GPT2_CTRL_LEN + GPT2_HEADER_SIZE &&
                   memcmp(Data + FUZZ_GPT2_CTRL_LEN, GPT2_MAGIC, 8) == 0;
    int is_raw_gpt2 = !has_ctrl && Size >= GPT2_HEADER_SIZE && memcmp(Data, GPT2_MAGIC, 8) == 0;

    if ((has_ctrl || is_raw_gpt2) && roll < 65u) {
        /* Same-length targeted in-place mutations keep section offsets intact so mutations hit deep code! */
        size_t base = has_ctrl ? FUZZ_GPT2_CTRL_LEN : 0u;
        size_t plen = Size - base;
        if (has_ctrl && (prng_next(&rng) & 3u) == 0u) {
            size_t ci = prng_next(&rng) % FUZZ_GPT2_CTRL_LEN;
            Data[ci] ^= (uint8_t)(1u << (prng_next(&rng) & 7u));
        }
        unsigned flips = 1u + (prng_next(&rng) % 4u);
        for (unsigned f = 0u; f < flips; f++) {
            size_t pos = base + (prng_next(&rng) % plen);
            uint32_t op = prng_next(&rng) % 4u;
            if (op == 0u)
                Data[pos] ^= (uint8_t)(1u << (prng_next(&rng) & 7u));
            else if (op == 1u)
                Data[pos] = (uint8_t)(prng_next(&rng) & 0xFFu);
            else if (op == 2u)
                Data[pos] = 0u;
            else
                Data[pos] = 0xFFu;
        }
        int skip = (roll >= 60u) ? (int)(1u + (prng_next(&rng) % 10u)) : 0;
        int fix_wm = (prng_next(&rng) & 1u) != 0u;
        (void)repair_gpt2_crcs(Data + base, plen, fix_wm, skip);
        return Size;
    }

    /* Otherwise run libFuzzer's built-in mutator and repair CRCs ~85% of the time if magic survived. */
    size_t nsz = LLVMFuzzerMutate(Data, Size, MaxSize);
    if (roll < 85u) {
        if (nsz >= FUZZ_GPT2_CTRL_LEN + GPT2_HEADER_SIZE &&
            memcmp(Data + FUZZ_GPT2_CTRL_LEN, GPT2_MAGIC, 8) == 0) {
            (void)repair_gpt2_crcs(Data + FUZZ_GPT2_CTRL_LEN, nsz - FUZZ_GPT2_CTRL_LEN, (roll & 1u) != 0u, 0);
        } else if (nsz >= GPT2_HEADER_SIZE && memcmp(Data, GPT2_MAGIC, 8) == 0) {
            (void)repair_gpt2_crcs(Data, nsz, (roll & 1u) != 0u, 0);
        }
    }
    return nsz;
}
#endif /* GPSTILES_LIBFUZZER */

struct scan_oracle_ctx {
    uint64_t *keys;
    size_t len;
    size_t cap;
};

static int collect_keys_cb(const uint64_t *keys, size_t n, void *vctx)
{
    struct scan_oracle_ctx *c = vctx;
    if (c->len + n > c->cap)
        return 1;
    memcpy(c->keys + c->len, keys, n * sizeof(uint64_t));
    c->len += n;
    return 0;
}

/* The times of all n points from t0 to t1, WM_NEVER for the others. Ends the run if they can't be read. */
static void read_times(struct wm_cursor *c, const struct wm_params *p, uint64_t n, int64_t t0, int64_t t1, int exact, int64_t *out)
{
    struct wm_time_filter in;
    if (wm_make_filter(p, t0, t1, &in) != 0)
        fuzz_abort();
    for (uint64_t i = 0u; in.empty && i < n; i++)
        out[i] = WM_NEVER;
    for (uint64_t pos = 0u; !in.empty && pos < n; pos += WM_EXTRACT_MAX)
        if (wm_times(c, pos, n - pos < WM_EXTRACT_MAX ? n : pos + WM_EXTRACT_MAX, &in, exact, out + pos) != 0)
            fuzz_abort();
}

static void run_verified_cross_oracle(const struct tilefile *tf, const struct verify_result *vr,
                                      const uint8_t ctrl[FUZZ_GPT2_CTRL_LEN])
{
    uint64_t fp1 = 0u, fp2 = 0u;
    gpt2_header_fingerprint(tf->v2, &fp1, &fp2);
    if (fp1 != vr->fp1 || fp2 != vr->fp2)
        fuzz_abort();

    uint64_t n = tf->header.count;
    if (n == 0u || n > FUZZ_GPT2_ORACLE_MAX_N)
        return;

    struct gpt2_cursor *cur = gpt2_cursor_new(tf->v2);
    if (cur == NULL)
        return;
    uint64_t *all_keys = malloc((size_t)n * sizeof *all_keys);
    if (all_keys == NULL) {
        gpt2_cursor_free(cur);
        return;
    }
    struct scan_oracle_ctx sctx = {.keys = all_keys, .len = 0u, .cap = (size_t)n};
    if (gpt2_scan(cur, 0u, n, collect_keys_cb, &sctx) != 0 || sctx.len != (size_t)n)
        fuzz_abort();

    /* 1. Random index read & lower_bound vs scanned array. */
    uint64_t ridx = le32(ctrl + 4) % n;
    uint64_t got_code = 0u;
    if (gpt2_read_code(cur, ridx, &got_code) != 0 || got_code != all_keys[ridx])
        fuzz_abort();
    uint64_t lb = 0u;
    if (gpt2_lower_bound(cur, 0u, n, got_code, &lb, NULL) != 0)
        fuzz_abort();
    uint64_t want_lb = 0u;
    while (want_lb < n && all_keys[want_lb] < got_code)
        want_lb++;
    if (lb != want_lb)
        fuzz_abort();

    /* 2. Tile pixel counts vs exact pixel-by-pixel brute force across ALL zooms 0..24! */
    static uint64_t g_brute_pix[GPT2_TILE_PIXELS];
    static uint64_t g_brute_pix_t[GPT2_TILE_PIXELS];
    unsigned z = ctrl[1] % (GEO_MAX_ZOOM + 1u);
    struct geo_tile tile = geo_tile_of(all_keys[ridx], z);
    uint64_t tpts = 0u;
    if (gpt2_tile_counts(cur, tile.zoom, tile.x, tile.y, g_tile_counts, &tpts) != 0)
        fuzz_abort();
    uint64_t low = tile.zoom == 0u ? 0u : (geo_code(tile.x, tile.y) << (64u - 2u * tile.zoom));
    uint64_t high = tile.zoom == 0u ? UINT64_MAX : (low | (UINT64_MAX >> (2u * tile.zoom)));
    memset(g_brute_pix, 0, sizeof g_brute_pix);
    uint64_t brute_tpts = 0u;
    unsigned pix_shift = 32u - tile.zoom - 8u;
    for (uint64_t i = 0u; i < n; i++) {
        if (all_keys[i] >= low && all_keys[i] <= high) {
            uint32_t gx = 0u, gy = 0u;
            geo_split(all_keys[i], &gx, &gy);
            uint32_t px = (gx >> pix_shift) & 255u;
            uint32_t py = (gy >> pix_shift) & 255u;
            g_brute_pix[py * 256u + px]++;
            brute_tpts++;
        }
    }
    if (tpts != brute_tpts || memcmp(g_tile_counts, g_brute_pix, sizeof g_brute_pix) != 0)
        fuzz_abort();

    /* 3. Spatial box count (both corners fuzzed!) + exact per-bin histogram & per-pixel partial-time oracle. */
    uint64_t ridx0 = le32(ctrl + 8) % n;
    uint32_t x0 = 0u, y0 = 0u, x1 = 0u, y1 = 0u;
    geo_split(all_keys[ridx0], &x0, &y0);
    geo_split(all_keys[ridx], &x1, &y1);
    if (x0 > x1) {
        uint32_t t = x0;
        x0 = x1;
        x1 = t;
    }
    if (y0 > y1) {
        uint32_t t = y0;
        y0 = y1;
        y1 = t;
    }
    struct area_box box = {.x0 = x0, .y0 = y0, .x1 = x1, .y1 = y1};
    uint64_t got_cnt = 0u;
    if (area_count_checked(tf, &box, &got_cnt, NULL) != AREA_OK)
        fuzz_abort();
    uint64_t brute_box = 0u;
    for (uint64_t i = 0u; i < n; i++) {
        uint32_t px = 0u, py = 0u;
        geo_split(all_keys[i], &px, &py);
        if (px >= x0 && px <= x1 && py >= y0 && py <= y1)
            brute_box++;
    }
    if (got_cnt != brute_box)
        fuzz_abort();

    if (tilefile_has_time(tf)) {
        const struct wm_index *wm = gpt2_wm(tf->v2);
        const struct wm_params *wp = wm != NULL ? wm_get_params(wm) : NULL;
        struct wm_cursor *wcur = wm != NULL ? wm_cursor_new(wm) : NULL;
        uint16_t *all_bkts = malloc((size_t)n * sizeof *all_bkts);
        int64_t *all_times = malloc(2u * (size_t)n * sizeof *all_times);
        if (wp == NULL || wcur == NULL || all_bkts == NULL || all_times == NULL) {
            free(all_bkts);
            free(all_times);
            wm_cursor_free(wcur);
            free(all_keys);
            gpt2_cursor_free(cur);
            return;
        }
        for (uint64_t pos = 0u; pos < n; pos += WM_EXTRACT_MAX) {
            uint64_t stop = n - pos < WM_EXTRACT_MAX ? n : pos + WM_EXTRACT_MAX;
            if (wm_extract(wcur, pos, stop, all_bkts + pos) != 0)
                fuzz_abort();
        }
        /* The times as the file knows them: to the second, or when their buckets begin. The first and the last are what it says. */
        int64_t first_t = 0, last_t = 0, least_t = INT64_MAX, most_t = INT64_MIN, *const in_window = all_times + n;
        read_times(wcur, wp, n, INT64_MIN, INT64_MAX, 1, all_times);
        for (uint64_t i = 0u; i < n; i++) {
            const int64_t past = all_times[i] - (wp->t_epoch + (int64_t)((uint64_t)all_bkts[i] * wp->t_step));
            if (past < 0 || past >= (wp->seconds ? (int64_t)wp->t_step : 1))
                fuzz_abort();
            least_t = all_times[i] < least_t ? all_times[i] : least_t;
            most_t = all_times[i] > most_t ? all_times[i] : most_t;
        }
        tilefile_time_limits(tf, &first_t, &last_t);
        if (first_t != least_t || last_t != most_t)
            fuzz_abort();

        /* 3a. Exact bin-by-bin histogram check against brute-force bucket scan! */
        static const uint32_t bin_opts[3] = {64u, 128u, 256u};
        uint32_t bins = bin_opts[ctrl[2] % 3u];
        /* The shortest power-of-two bins, on the file's time grid, that cover its first to last bucket. */
        struct gpt2_epoch_slot es;
        int64_t grid = tilefile_epoch_slot_info(tf, &es) ? es.t_epoch : wp->t_epoch;
        uint32_t off = (uint32_t)((wp->t_epoch - grid) / wp->t_step), first_b = UINT32_MAX, last_b = 0u, bshift = 0u;
        for (uint64_t i = 0u; i < n; i++) {
            first_b = all_bkts[i] + off < first_b ? all_bkts[i] + off : first_b;
            last_b = all_bkts[i] + off > last_b ? all_bkts[i] + off : last_b;
        }
        while ((last_b >> bshift) - (first_b >> bshift) + 1u > bins)
            bshift++;
        struct area_histogram h;
        if (area_histogram_checked(tf, &box, bins, &h, NULL) != AREA_OK)
            fuzz_abort();
        uint64_t brute_hist[AREA_HIST_MAX_BINS];
        memset(brute_hist, 0, sizeof brute_hist);
        for (uint64_t i = 0u; i < n; i++) {
            uint32_t px = 0u, py = 0u;
            geo_split(all_keys[i], &px, &py);
            if (px >= x0 && px <= x1 && py >= y0 && py <= y1)
                brute_hist[((all_bkts[i] + off) >> bshift) - (first_b >> bshift)]++;
        }
        if (h.bins != bins || h.total != brute_box || h.active_bins != (last_b >> bshift) - (first_b >> bshift) + 1u ||
            h.t_epoch != grid + (int64_t)((uint64_t)(first_b >> bshift << bshift) * wp->t_step) ||
            memcmp(h.counts, brute_hist, (size_t)bins * sizeof(uint64_t)) != 0)
            fuzz_abort();

        /* 3b. A window from any second of a bucket to any one of another: exact times, box count & pixel-by-pixel tile render check! */
        uint32_t raw_lo = (uint32_t)ctrl[10] | ((uint32_t)ctrl[11] << 8);
        uint32_t raw_hi = (uint32_t)ctrl[12] | ((uint32_t)ctrl[13] << 8);
        int64_t t_lo = wp->t_epoch + (int64_t)((uint64_t)(raw_lo % (wp->max_bucket + 1u)) * wp->t_step + (uint64_t)ctrl[14] * wp->t_step / 256u);
        int64_t t_hi = wp->t_epoch + (int64_t)((uint64_t)(raw_hi % (wp->max_bucket + 1u)) * wp->t_step + (uint64_t)ctrl[15] * wp->t_step / 256u);
        if (t_lo > t_hi) {
            int64_t t = t_lo;
            t_lo = t_hi;
            t_hi = t;
        }
        uint64_t tc_full = 0u, tc_sub = 0u;
        if (area_count_checked_time(tf, &box, first_t, last_t, &tc_full, NULL) != AREA_OK || tc_full != brute_box)
            fuzz_abort();
        for (int exact = 0; exact < 2; exact++) {
            read_times(wcur, wp, n, t_lo, t_hi, exact, in_window);
            for (uint64_t i = 0u; i < n; i++) {
                const int is_in = all_times[i] >= t_lo && all_times[i] <= t_hi;
                if (is_in ? exact ? in_window[i] != all_times[i] : in_window[i] == WM_NEVER : in_window[i] != WM_NEVER)
                    fuzz_abort();
            }
        }
        uint64_t brute_sub_box = 0u;
        memset(g_brute_pix_t, 0, sizeof g_brute_pix_t);
        uint64_t brute_sub_tile = 0u;
        for (uint64_t i = 0u; i < n; i++) {
            if (all_times[i] < t_lo || all_times[i] > t_hi)
                continue;
            uint32_t px = 0u, py = 0u;
            geo_split(all_keys[i], &px, &py);
            if (px >= x0 && px <= x1 && py >= y0 && py <= y1)
                brute_sub_box++;
            if (all_keys[i] >= low && all_keys[i] <= high) {
                uint32_t tpx = (px >> pix_shift) & 255u;
                uint32_t tpy = (py >> pix_shift) & 255u;
                g_brute_pix_t[tpy * 256u + tpx]++;
                brute_sub_tile++;
            }
        }
        /* By the way that the program takes, from the points by place, and from those by time where the file has them. */
        for (int way = 0; way < 3; way++) {
            gpt2_set_way_for_test(way);
            slow_read();
            if (area_count_checked_time(tf, &box, t_lo, t_hi, &tc_sub, NULL) != AREA_OK || tc_sub != brute_sub_box)
                fuzz_abort();
            uint64_t ttp_sub = 0u;
            if (tilefile_tile_counts_time(tf, tile.zoom, tile.x, tile.y, t_lo, t_hi, g_tile_counts_t, &ttp_sub) != 0 ||
                ttp_sub != brute_sub_tile || memcmp(g_tile_counts_t, g_brute_pix_t, sizeof g_brute_pix_t) != 0)
                fuzz_abort();
        }
        gpt2_set_way_for_test(0);
        g_gpt2_by_time_hits += gpt2_time_order_bytes(tf->v2) != 0u;

        /* 3c. Cut at any second, the two halves have all the points. */
        const int64_t cut = t_lo + (t_hi - t_lo) / 2;
        uint64_t p1 = 0u, p2 = 0u;
        if (area_count_checked_time(tf, &box, INT64_MIN, cut, &p1, NULL) != AREA_OK ||
            area_count_checked_time(tf, &box, cut + 1, INT64_MAX, &p2, NULL) != AREA_OK || p1 + p2 != brute_box)
            fuzz_abort();

        /* 3d. What the points' values add up to. */
        const struct values *const vs = gpt2_values(tf->v2);
        uint64_t *const all_values = vs != NULL ? malloc((size_t)n * sizeof *all_values) : NULL;
        if (all_values != NULL) {
            struct values_ask each_value = {.c = cur};
            if (values_read(&each_value, UINT32_MAX, 0u, (size_t)n, all_values) != 0)
                fuzz_abort();
            values_done(&each_value);
            struct all_points all = {.n = n, .codes = all_keys, .values = all_values, .times = all_times, .first = first_t, .last = last_t, .columns = &vs->columns};
            g_gpt2_tracks_hits += gpt2_tracks(tf->v2, &all.who) != NULL;
            ask_about_values(tf, &all, &box, tile.zoom, tile.x, tile.y, t_lo, t_hi, seed_of(ctrl));
            g_gpt2_values_hits++;
            free(all_values);
        }

        /* 3e. How many points has each second of one bucket? (Of a bucket of one second nobody asks that: the file has no list for it.) */
        if (wp->seconds && wp->t_step > 1u && wp->t_step <= FUZZ_GPT2_ORACLE_MAX_N) {
            static uint64_t each[FUZZ_GPT2_ORACLE_MAX_N];
            const struct wm_interval every = {0u, n};
            const uint32_t bucket = all_bkts[ridx];
            if (wm_seconds_count(wcur, &every, 1u, bucket, each) != 0)
                fuzz_abort();
            for (uint64_t i = 0u; i < n; i++)
                each[all_bkts[i] == bucket ? (uint64_t)(all_times[i] - wp->t_epoch) % wp->t_step : 0u] -= all_bkts[i] == bucket;
            for (uint32_t s = 0u; s < wp->t_step; s++)
                if (each[s] != 0u)
                    fuzz_abort();
            g_gpt2_seconds_hits++;
        }
        wm_cursor_free(wcur);
        free(all_times);
        free(all_bkts);
    }

    free(all_keys);
    gpt2_cursor_free(cur);
}

static int noop_emit(const struct area_row *row, void *ctx)
{
    (void)row;
    (void)ctx;
    return 0;
}

int fuzz_gpt2_one(const uint8_t *data, size_t size)
{
    tilefile_clear_error();
    tilefile_explain_reset();
    if (size < 8u)
        return 0;

    uint8_t ctrl[FUZZ_GPT2_CTRL_LEN];
    const uint8_t *pay = data;
    size_t pay_len = size;
    if (size >= FUZZ_GPT2_CTRL_LEN + 8u && memcmp(data, GPT2_MAGIC, 8) != 0) {
        memcpy(ctrl, data, FUZZ_GPT2_CTRL_LEN);
        pay = data + FUZZ_GPT2_CTRL_LEN;
        pay_len = size - FUZZ_GPT2_CTRL_LEN;
    } else {
        static const uint8_t usual[FUZZ_GPT2_CTRL_LEN] = {0u, 2u, 0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u, 1u, 0u, 0xFEu, 0xFFu, 100u, 200u};
        memcpy(ctrl, usual, sizeof ctrl);
    }

    if (pay_len > 131072u)
        pay_len = 131072u;
    unsigned char *exact = malloc(pay_len > 0u ? pay_len : 1u);
    if (exact == NULL)
        return 0;
    if (pay_len > 0u)
        memcpy(exact, pay, pay_len);
    g_file_size = pay_len;
    ahead_watch_for_test(hear);

    /* Always run tilefile_verify_buf() unless a huge untimed duplicate-key bomb (header count > 65536
     * with valid dir_crc32) would stall verify on decompression; header checks on large counts still run
     * when count <= 65536 or when header/directory validation rejects immediately.
     * Note: flags is uint32_t at offset 20 (bytes 16..19 are header_crc32). */
    int run_verify = 1;
    if (pay_len >= GPT2_HEADER_SIZE && memcmp(exact, GPT2_MAGIC, 8) == 0 && le64(exact + 24) > 65536u &&
        (le32(exact + 20) & GPT2_FLAG_WM_TIME) == 0u) {
        /* Still run verify on bad-header large counts; skip only if file size >= 512 + dir_size plausibly valid. */
        uint64_t sb = (le64(exact + 24) + FOR64_SUPER - 1u) / FOR64_SUPER;
        if (sb <= 4096u && pay_len >= GPT2_HEADER_SIZE + sb * 20u)
            run_verify = 0;
    }

    struct verify_result vr;
    memset(&vr, 0, sizeof vr);
    vr.status = VERIFY_CORRUPT;
    if (run_verify)
        (void)tilefile_verify_buf(exact, pay_len, &vr);

    struct tilefile tf;
    memset(&tf, 0, sizeof tf);
    enum tilefile_status ost = tilefile_check(exact, pay_len, &tf);
    if (run_verify && vr.status == VERIFY_OK && vr.format == 2) {
        if (ost != TILEFILE_OK)
            fuzz_abort(); /* verified .gpt2 MUST open cleanly! */
        g_gpt2_verified_hits++;
        run_verified_cross_oracle(&tf, &vr, ctrl);
    } else if (ost == TILEFILE_OK && tf.format == TILEFILE_FORMAT_V2) {
        /* Hostile (unverified) opened .gpt2: exercise queries without crashing/UB/leaks, AND check
         * that corrupt superblocks or WM chunks flagged by verify cannot survive a full scan/extract! */
        if (run_verify && vr.status == VERIFY_CORRUPT && strcmp(vr.section, "superblock") == 0 &&
            tf.header.count > 0u && tf.header.count <= FUZZ_GPT2_ORACLE_MAX_N) {
            struct area_box world = {.x0 = 0u, .y0 = 0u, .x1 = UINT32_MAX, .y1 = UINT32_MAX};
            uint64_t em = 0u;
            const int aps =
                rows_in_box(&tf, NULL, &world, 0, 0, 0, 0, tf.header.count + 1u, noop_emit, NULL, &em);
            if (aps == AREA_OK)
                fuzz_abort(); /* full scan decoded every superblock yet missed verify's superblock error! */
        }
        /* The index can be read and say something that breaks a rule: a time after the last one, or two at one place out of order. */
        const int only_wrong_times = strstr(vr.message, "a time after the last") != NULL || strstr(vr.message, "decreasing timestamp") != NULL;
        const int bad_times = strcmp(vr.section, "wm_chunk") == 0 && !only_wrong_times;
        const int bad_seconds = strcmp(vr.section, "seconds") == 0 && strstr(vr.message, "CRC-32 mismatch") != NULL; /* the rest are such rules, too */
        if (run_verify && vr.status == VERIFY_CORRUPT && (bad_times || bad_seconds) &&
            tilefile_has_time(&tf) && tf.header.count > 0u && tf.header.count <= FUZZ_GPT2_ORACLE_MAX_N) {
            const struct wm_index *wm = gpt2_wm(tf.v2);
            struct wm_cursor *wcur = wm != NULL ? wm_cursor_new(wm) : NULL;
            int64_t *wt = malloc(WM_EXTRACT_MAX * sizeof *wt);
            struct wm_time_filter every;
            if (wcur != NULL && wt != NULL && wm_make_filter(wm_get_params(wm), INT64_MIN, INT64_MAX, &every) == 0) {
                int all_ok = 1;
                for (uint64_t pos = 0u; all_ok && pos < tf.header.count; pos += WM_EXTRACT_MAX) {
                    uint64_t stop =
                        tf.header.count - pos < WM_EXTRACT_MAX ? tf.header.count : pos + WM_EXTRACT_MAX;
                    all_ok = (bad_seconds ? wm_times(wcur, pos, stop, &every, 1, wt) : wm_extract(wcur, pos, stop, (uint16_t *)wt)) == 0;
                }
                if (all_ok)
                    fuzz_abort(); /* all times were read, and what verify says is damaged wasn't noticed! */
            }
            free(wt);
            wm_cursor_free(wcur);
        }
        unsigned z = ctrl[1] % (GEO_MAX_ZOOM + 1u);
        uint32_t dim = UINT32_C(1) << z;
        uint32_t tx = le32(ctrl + 2) % dim;
        uint32_t ty = le32(ctrl + 6) % dim;
        struct gpt2_cursor *cur = gpt2_cursor_new(tf.v2);
        if (cur != NULL) {
            if (tf.header.count > 0u) {
                uint64_t code = 0u, idx = 0u;
                uint64_t pos = le32(ctrl + 4) % tf.header.count;
                (void)gpt2_read_code(cur, pos, &code);
                (void)gpt2_lower_bound(cur, 0u, tf.header.count, le64(ctrl + 8), &idx, NULL);
            }
            uint64_t tpts = 0u;
            if (tf.header.count <= FUZZ_GPT2_ORACLE_MAX_N)
                (void)gpt2_tile_counts(cur, z, tx, ty, g_tile_counts, &tpts);
            gpt2_cursor_free(cur);
        }
        struct area_box box = {
            .x0 = (uint32_t)ctrl[4] << 24,
            .y0 = (uint32_t)ctrl[5] << 24,
            .x1 = ((uint32_t)ctrl[6] << 24) | 0x00FFFFFFu,
            .y1 = ((uint32_t)ctrl[7] << 24) | 0x00FFFFFFu,
        };
        if (box.x0 > box.x1) {
            uint32_t t = box.x0;
            box.x0 = box.x1;
            box.x1 = t;
        }
        if (box.y0 > box.y1) {
            uint32_t t = box.y0;
            box.y0 = box.y1;
            box.y1 = t;
        }
        if (tf.header.count <= FUZZ_GPT2_ORACLE_MAX_N) {
            uint64_t cnt = 0u;
            (void)area_count_checked(&tf, &box, &cnt, NULL);
            if (tilefile_has_time(&tf)) {
                int64_t tmin = 0, tmax = 0;
                uint32_t tstep = 0u, tbits = 0u;
                if (tilefile_time_info(&tf, &tmin, &tmax, &tstep, &tbits) == 0) {
                    int64_t mid = tmin + (int64_t)(((uint64_t)tmax - (uint64_t)tmin) / 2u);
                    struct area_histogram h;
                    (void)area_histogram_checked(&tf, &box, 64u, &h, NULL);
                    for (int way = 1; way < 3; way++) {
                        uint64_t ttp = 0u;
                        gpt2_set_way_for_test(way);
                        slow_read();
                        (void)area_count_checked_time(&tf, &box, tmin + (mid > tmin), mid, &cnt, NULL);
                        (void)tilefile_tile_counts_time(&tf, z, tx, ty, tmin + (mid > tmin), mid, g_tile_counts_t, &ttp);
                    }
                    gpt2_set_way_for_test(0);
                    if (gpt2_values(tf.v2) != NULL) {
                        struct all_points all = {.n = tf.header.count, .columns = &gpt2_values(tf.v2)->columns};
                        tilefile_time_limits(&tf, &all.first, &all.last);
                        (void)gpt2_tracks(tf.v2, &all.who);
                        ask_about_values(&tf, &all, &box, z, tx, ty, tmin + (mid > tmin), mid, seed_of(ctrl));
                    }
                }
            }
        }
    }
    ahead_watch_for_test(NULL);
    if (ost == TILEFILE_OK)
        tilefile_close(&tf);
    free(exact);
    return 0;
}

#ifdef GPSTILES_LIBFUZZER
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    return fuzz_gpt2_one(data, size);
}
#endif
