/* wm.c: optional Wavelet-Matrix time index declared in wm.h (DESIGN §9.3, step 21).
 * Pure C11 with explicit little-endian wire layout, dual-path in-RAM/streaming out-of-core builder,
 * pure-pread() level-synchronous BFS queries, per-4 KiB chunk CRC-32 + exact prefix1 verification
 * on every freshly read chunk, and O(wm_bits) select() (zero mmap). */
#define _POSIX_C_SOURCE 200809L /* pread, fileno, fseeko, ftruncate, posix_memalign with -std=c11 */

#include "wm.h"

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
#include "import.h"
#include "read_batch.h"
#include "remote.h"
#include "sys.h"
#include "threadctx.h"

#define WM_CRC_CHUNK (16u * 1024u * 1024u)
#define WM_STAGE_SIZE 65536u
#ifndef WM_OPEN_STAGE_SIZE
#define WM_OPEN_STAGE_SIZE (256u * 1024u)
#endif
#define WM_PREAD_MAX (1024u * 1024u * 1024u)

struct wm_line {
    uint64_t prefix1;
    uint64_t w[7];
};
_Static_assert(sizeof(struct wm_line) == WM_LINE_BYTES, "wm_line must be 64 bytes");

/* ---- Explicit Little-Endian, Portable Popcount & Chunked CRC-32 ---- */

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

static void store_le16(unsigned char *p, uint16_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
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

uint32_t wm_popcount64_sw(uint64_t x)
{
    x = x - ((x >> 1) & UINT64_C(0x5555555555555555));
    x = (x & UINT64_C(0x3333333333333333)) + ((x >> 2) & UINT64_C(0x3333333333333333));
    x = (x + (x >> 4)) & UINT64_C(0x0F0F0F0F0F0F0F0F);
    return (uint32_t)((x * UINT64_C(0x0101010101010101)) >> 56);
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(__POPCNT__)
static _Atomic int g_wm_popcnt_state; /* 0=not asked yet, 1=software, 2=hardware */

/* Every thread that asks first gets the same answer from the CPU, so no lock or once-guard is needed. One that asked
 * while a test forced an answer (wm_set_sw_popcnt_for_test) leaves that in place. */
static inline int wm_x86_popcnt_supported(void)
{
    int s = atomic_load_explicit(&g_wm_popcnt_state, memory_order_relaxed);
    if (s == 0) {
        __builtin_cpu_init();
        const int cpu = __builtin_cpu_supports("popcnt") ? 2 : 1;
        if (atomic_compare_exchange_strong_explicit(&g_wm_popcnt_state, &s, cpu, memory_order_relaxed, memory_order_relaxed))
            s = cpu; /* else s is now what the other thread stored */
    }
    return s == 2;
}

__attribute__((target("popcnt"))) static uint32_t popcount64_hw(uint64_t x)
{
    return (uint32_t)__builtin_popcountll(x);
}

__attribute__((target("popcnt"))) static uint64_t line_popcount7_hw(const uint64_t w[7])
{
    uint64_t pc = 0;
    for (unsigned k = 0; k < 7u; k++)
        pc += (uint64_t)__builtin_popcountll(w[k]);
    return pc;
}

__attribute__((target("popcnt"))) static uint64_t rank1_in_line_hw(const struct wm_line *L, unsigned off_in_line)
{
    unsigned wi = off_in_line >> 6;
    unsigned bi = off_in_line & 63u;
    uint64_t r = L->prefix1;
    for (unsigned k = 0; k < wi; k++)
        r += (uint64_t)__builtin_popcountll(L->w[k]);
    if (bi > 0u)
        r += (uint64_t)__builtin_popcountll(L->w[wi] & ((UINT64_C(1) << bi) - 1u));
    return r;
}

/* Evaluates sorted positions pos[i..limit) lying inside a single decoded chunk [chk_lo_bit, chk_hi_bit)
 * using hardware POPCNT and a per-line 7-word prefix sum, stopping at the first position >= chk_hi_bit
 * (returned in *end_out) so warm cache hits avoid a separate chunk-boundary pre-scan pass. */
__attribute__((target("popcnt"))) static int eval_chunk_ranks_hw(const struct wm_line *restrict lines,
                                                                 uint64_t chk_lo_bit, uint64_t chk_hi_bit,
                                                                 uint64_t wm_n, uint64_t ones, uint64_t zeros_d,
                                                                 const uint64_t *restrict pos, size_t i, size_t limit,
                                                                 uint64_t *restrict out_r1, uint64_t *ranks_done_io,
                                                                 size_t *end_out)
{
    uint64_t line_lo = 0u, line_hi = 0u;
    const struct wm_line *cur_L = NULL;
    uint64_t wpfx[7] = {0};
    uint64_t prev_p = UINT64_MAX;
    uint64_t prev_r1 = i > 0u ? out_r1[i - 1u] : 0u;
    uint64_t dups = 0u;
    size_t k = i;
    for (; k < limit; k++) {
        uint64_t p = pos[k];
        if (p >= chk_hi_bit)
            break;
        if (k > i) {
            if (p == prev_p) {
                out_r1[k] = prev_r1;
                dups++;
                continue;
            }
            if ((p < prev_p) | (p > wm_n)) {
                *ranks_done_io += (uint64_t)(k - i) - dups;
                return -1;
            }
        } else if (p > wm_n) {
            return -1;
        }
        if (p >= line_hi) {
            uint32_t rem = (uint32_t)(p - chk_lo_bit);
            uint32_t ln_rel = rem / WM_LINE_BITS;
            cur_L = &lines[ln_rel];
            line_lo = chk_lo_bit + (uint64_t)ln_rel * WM_LINE_BITS;
            line_hi = line_lo + WM_LINE_BITS;
            uint64_t acc = cur_L->prefix1;
            wpfx[0] = acc;
            acc += (uint64_t)__builtin_popcountll(cur_L->w[0]);
            wpfx[1] = acc;
            acc += (uint64_t)__builtin_popcountll(cur_L->w[1]);
            wpfx[2] = acc;
            acc += (uint64_t)__builtin_popcountll(cur_L->w[2]);
            wpfx[3] = acc;
            acc += (uint64_t)__builtin_popcountll(cur_L->w[3]);
            wpfx[4] = acc;
            acc += (uint64_t)__builtin_popcountll(cur_L->w[4]);
            wpfx[5] = acc;
            acc += (uint64_t)__builtin_popcountll(cur_L->w[5]);
            wpfx[6] = acc;
        }
        unsigned off = (unsigned)(p - line_lo);
        unsigned wi = off >> 6;
        unsigned bi = off & 63u;
        uint64_t r1 = wpfx[wi] + (uint64_t)__builtin_popcountll(cur_L->w[wi] & ((UINT64_C(1) << bi) - 1u));
        if ((r1 > p) | (r1 > ones) | (p - r1 > zeros_d) | (r1 < prev_r1)) {
            *ranks_done_io += (uint64_t)(k - i + 1u) - dups;
            return -1;
        }
        out_r1[k] = r1;
        prev_p = p;
        prev_r1 = r1;
    }
    *ranks_done_io += (uint64_t)(k - i) - dups;
    if (end_out != NULL)
        *end_out = k;
    return 0;
}

int wm_has_hw_popcnt(void)
{
    return wm_x86_popcnt_supported();
}

void wm_set_sw_popcnt_for_test(int enable)
{
    atomic_store_explicit(&g_wm_popcnt_state, enable ? 1 : 0, memory_order_relaxed); /* 0: ask the CPU again */
}

static uint32_t popcount64(uint64_t x)
{
    return wm_x86_popcnt_supported() ? popcount64_hw(x) : wm_popcount64_sw(x);
}
#else
int wm_has_hw_popcnt(void)
{
#if defined(__aarch64__) || defined(__POPCNT__)
    return 1;
#else
    return 0;
#endif
}

void wm_set_sw_popcnt_for_test(int enable)
{
    (void)enable;
}

static uint32_t popcount64(uint64_t x)
{
#if defined(__aarch64__) || defined(__POPCNT__)
    return (uint32_t)__builtin_popcountll(x);
#else
    return wm_popcount64_sw(x);
#endif
}
#endif

uint32_t wm_popcount64(uint64_t x)
{
    return popcount64(x);
}

static uint32_t bit_width_u32(uint32_t v)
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

static uint32_t crc32_chunked(uint32_t crc, const unsigned char *buf, size_t len)
{
    while (len > 0) {
        size_t chunk = len > WM_CRC_CHUNK ? WM_CRC_CHUNK : len;
        crc = (uint32_t)crc32(crc, buf, (uInt)chunk);
        buf += chunk;
        len -= chunk;
    }
    return crc;
}

/* ---- Parameter Selection, Filter Mapping & Wire Size Math ---- */

int wm_choose_params(int64_t t_min, int64_t t_max, uint32_t user_step, struct wm_params *out,
                     uint32_t *min_step_out)
{
    if (out == NULL || t_min > t_max)
        return -1;
    uint64_t span = (uint64_t)t_max - (uint64_t)t_min;
    uint64_t min_step64 = span / 65536u + 1u;
    if (min_step64 > UINT32_MAX)
        return -1;
    uint32_t min_step = (uint32_t)min_step64;
    if (min_step_out != NULL)
        *min_step_out = min_step;

    uint32_t step = 0;
    if (user_step != 0u) {
        if (user_step < min_step)
            return -1;
        step = user_step;
    } else {
        static const uint32_t clean_steps[] = {
            1u, 2u, 5u, 10u, 15u, 30u,
            60u, 120u, 300u, 600u, 900u, 1800u,
            3600u, 7200u, 10800u, 21600u, 43200u,
            86400u, 172800u, 604800u, 2592000u, 31536000u
        };
        step = min_step;
        for (size_t i = 0; i < sizeof clean_steps / sizeof clean_steps[0]; i++) {
            if (clean_steps[i] >= min_step) {
                step = clean_steps[i];
                break;
            }
        }
    }

    uint32_t max_bucket = (uint32_t)(span / step);
    *out = (struct wm_params){
        .t_min = t_min,
        .t_max = t_max,
        .t_epoch = t_min,
        .t_step = step,
        .wm_bits = bit_width_u32(max_bucket),
        .max_bucket = max_bucket,
    };
    return 0;
}

int wm_make_filter(const struct wm_params *p, int64_t t0, int64_t t1, struct wm_time_filter *out)
{
    if (p == NULL || out == NULL || p->t_step == 0u || t0 > t1)
        return -1;
    if (t1 < p->t_epoch) {
        *out = (struct wm_time_filter){.active = 1, .empty = 1, .lo = 1u, .hi = 0u};
        return 0;
    }
    uint64_t lo64 = 0u;
    if (t0 > p->t_epoch) {
        uint64_t d0 = (uint64_t)t0 - (uint64_t)p->t_epoch;
        lo64 = d0 / p->t_step + (d0 % p->t_step != 0u ? 1u : 0u);
        if (lo64 > p->max_bucket) {
            *out = (struct wm_time_filter){.active = 1, .empty = 1, .lo = 1u, .hi = 0u};
            return 0;
        }
    }
    uint64_t d1 = (uint64_t)t1 - (uint64_t)p->t_epoch;
    uint64_t hi64 = d1 / p->t_step;
    uint32_t lo = (uint32_t)lo64;
    uint32_t hi = hi64 > p->max_bucket ? p->max_bucket : (uint32_t)hi64;
    if (lo > hi) {
        *out = (struct wm_time_filter){.active = 1, .empty = 1, .lo = 1u, .hi = 0u};
        return 0;
    }
    if (lo == 0u && hi == p->max_bucket) {
        *out = (struct wm_time_filter){.active = 0, .empty = 0, .lo = 0u, .hi = p->max_bucket};
        return 0;
    }
    *out = (struct wm_time_filter){.active = 1, .empty = 0, .lo = lo, .hi = hi};
    return 0;
}

static int wm_layout(uint64_t n, uint32_t wm_bits, uint64_t *lpl_out, uint64_t *cpl_out,
                     uint64_t *crc_off_out, uint64_t *ones_off_out, uint64_t *total_bytes_out)
{
    if (n == 0u || wm_bits == 0u || wm_bits > WM_MAX_BITS)
        return -1;
    uint64_t lpl = n / WM_LINE_BITS + 1u;
    uint64_t cpl = (lpl + WM_CHUNK_LINES - 1u) / WM_CHUNK_LINES;
    if (lpl > UINT64_MAX / WM_LINE_BYTES)
        return -1;
    uint64_t lvl_bytes = lpl * WM_LINE_BYTES;
    if (lvl_bytes > (UINT64_MAX - WM_HEADER_SIZE) / wm_bits)
        return -1;
    uint64_t crc_off = WM_HEADER_SIZE + (uint64_t)wm_bits * lvl_bytes;
    if (cpl > UINT64_MAX / 6u)
        return -1;
    uint64_t crc_per_lvl = cpl * 4u;
    if (crc_per_lvl > (UINT64_MAX - crc_off) / wm_bits)
        return -1;
    uint64_t ones_off = crc_off + (uint64_t)wm_bits * crc_per_lvl;
    uint64_t ones_per_lvl = cpl * 2u;
    if (ones_per_lvl > (UINT64_MAX - ones_off) / wm_bits)
        return -1;
    uint64_t total = ones_off + (uint64_t)wm_bits * ones_per_lvl;
    if (lpl_out != NULL)
        *lpl_out = lpl;
    if (cpl_out != NULL)
        *cpl_out = cpl;
    if (crc_off_out != NULL)
        *crc_off_out = crc_off;
    if (ones_off_out != NULL)
        *ones_off_out = ones_off;
    if (total_bytes_out != NULL)
        *total_bytes_out = total;
    return 0;
}

uint64_t wm_section_bytes(uint64_t n, uint32_t wm_bits)
{
    uint64_t total = 0;
    return wm_layout(n, wm_bits, NULL, NULL, NULL, NULL, &total) == 0 ? total : 0u;
}

#ifdef GPSTILES_WASM
uint64_t wm_tables_bytes(uint64_t n, uint32_t wm_bits)
{
    uint64_t cpl = 0;
    return wm_layout(n, wm_bits, NULL, &cpl, NULL, NULL, NULL) == 0 ? wm_bits * cpl * 6u : 0u;
}
#endif

uint64_t wm_meta_bytes(uint64_t n, uint32_t wm_bits)
{
    uint64_t cpl = 0;
    if (wm_layout(n, wm_bits, NULL, &cpl, NULL, NULL, NULL) != 0)
        return 0u;
    uint64_t scpl = (cpl + 63u) / 64u;
    return (uint64_t)wm_bits * (cpl * 6u + scpl * 8u);
}

/* ---- Exact Positioned pread() Helper ---- */

static int pread_exact_fd(int fd, unsigned char *dst, size_t len, uint64_t off, uint64_t file_size,
                          int *eof_out, int *errno_out)
{
    if (eof_out != NULL)
        *eof_out = 0;
    if (errno_out != NULL)
        *errno_out = 0;
    if (off > file_size || len > file_size - off) {
        if (eof_out != NULL)
            *eof_out = 1;
        return -1;
    }
    while (len > 0) {
        if (off > (uint64_t)INT64_MAX) {
            if (eof_out != NULL)
                *eof_out = 1;
            return -1;
        }
        size_t chunk = len > WM_PREAD_MAX ? WM_PREAD_MAX : len;
        ssize_t got = sys_pread(fd, dst, chunk, (off_t)off);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            if (errno_out != NULL)
                *errno_out = errno;
            return -1;
        }
        if (got == 0) {
            if (eof_out != NULL)
                *eof_out = 1;
            return -1;
        }
        dst += (size_t)got;
        off += (uint64_t)got;
        len -= (size_t)got;
    }
    return 0;
}

/* ============================================================================
 * Dual-Path Wavelet Matrix Writer (In-RAM Ping-Pong + O(1)-RAM Streaming)
 * ============================================================================ */

static void encode_wm_header(unsigned char hdr[WM_HEADER_SIZE], uint64_t n, uint64_t lpl,
                             const struct wm_params *p, const uint64_t zeros[WM_MAX_BITS])
{
    memset(hdr, 0, WM_HEADER_SIZE);
    memcpy(hdr, WM_MAGIC, 8);
    store_le32(hdr + 8, WM_LINE_BITS);
    store_le32(hdr + 12, WM_CHUNK_LINES);
    store_le64(hdr + 16, n);
    store_le64(hdr + 24, lpl);
    store_le64(hdr + 32, (uint64_t)p->t_min);
    store_le64(hdr + 40, (uint64_t)p->t_max);
    store_le32(hdr + 48, p->max_bucket);
    for (unsigned d = 0; d < WM_MAX_BITS; d++)
        store_le64(hdr + 64u + 8u * d, zeros[d]);
}

/* Buffered writer for emitting 64-byte LE wm_lines while computing per-64-line chunk CRC-32s and
 * per-chunk 1-bit popcount anchors (chunk_ones, <= 64 * 448 = 28,672). */
struct level_emitter {
    FILE *out;
    unsigned char *stage;
    size_t stage_used;
    uint32_t *chunk_crcs;
    uint16_t *chunk_ones;
    uint64_t cpl;
    uint64_t chunk_idx;
    uint32_t chunk_crc;
    uint32_t chunk_one_cnt;
    unsigned lines_in_chunk;
    uint64_t cur_prefix1;
    uint64_t cur_words[7];
    unsigned bit_in_line;
    uint64_t ones;
    uint64_t zeros;
};

static int emitter_flush_stage(struct level_emitter *e)
{
    if (e->stage_used == 0)
        return 0;
    if (sys_fwrite(e->stage, 1, e->stage_used, e->out) != e->stage_used)
        return -1;
    e->stage_used = 0;
    return 0;
}

static int emitter_write_line(struct level_emitter *e)
{
    unsigned char raw[WM_LINE_BYTES];
    store_le64(raw, e->cur_prefix1);
    for (unsigned k = 0; k < 7u; k++)
        store_le64(raw + 8u + 8u * k, e->cur_words[k]);
    e->chunk_crc = (uint32_t)crc32(e->chunk_crc, raw, WM_LINE_BYTES);
    e->chunk_one_cnt += (uint32_t)(e->ones - e->cur_prefix1);
    e->lines_in_chunk++;
    if (e->lines_in_chunk == WM_CHUNK_LINES) {
        e->chunk_crcs[e->chunk_idx] = e->chunk_crc;
        e->chunk_ones[e->chunk_idx] = (uint16_t)e->chunk_one_cnt;
        e->chunk_idx++;
        e->chunk_crc = 0u;
        e->chunk_one_cnt = 0u;
        e->lines_in_chunk = 0u;
    }
    if (e->stage_used + WM_LINE_BYTES > WM_STAGE_SIZE && emitter_flush_stage(e) != 0)
        return -1;
    memcpy(e->stage + e->stage_used, raw, WM_LINE_BYTES);
    e->stage_used += WM_LINE_BYTES;
    e->cur_prefix1 = e->ones;
    memset(e->cur_words, 0, sizeof e->cur_words);
    e->bit_in_line = 0u;
    return 0;
}

static void emitter_reset_level(struct level_emitter *e, uint32_t *lvl_crcs, uint16_t *lvl_ones)
{
    e->chunk_crcs = lvl_crcs;
    e->chunk_ones = lvl_ones;
    e->chunk_idx = 0;
    e->chunk_crc = 0u;
    e->chunk_one_cnt = 0u;
    e->lines_in_chunk = 0u;
    e->cur_prefix1 = 0u;
    memset(e->cur_words, 0, sizeof e->cur_words);
    e->bit_in_line = 0u;
    e->ones = 0u;
    e->zeros = 0u;
}

static int emitter_push_bit(struct level_emitter *e, unsigned bit)
{
    if (bit != 0u) {
        e->cur_words[e->bit_in_line >> 6] |= UINT64_C(1) << (e->bit_in_line & 63u);
        e->ones++;
    } else {
        e->zeros++;
    }
    e->bit_in_line++;
    if (e->bit_in_line == WM_LINE_BITS)
        return emitter_write_line(e);
    return 0;
}

static int emitter_finish_level(struct level_emitter *e)
{
    /* Always emit final line (holds remaining n % 448 bits, or all-zero sentinel when 448 | n). */
    if (emitter_write_line(e) != 0)
        return -1;
    if (e->lines_in_chunk > 0u) {
        e->chunk_crcs[e->chunk_idx] = e->chunk_crc;
        e->chunk_ones[e->chunk_idx] = (uint16_t)e->chunk_one_cnt;
        e->chunk_idx++;
    }
    return emitter_flush_stage(e);
}

static int write_u16_buf(FILE *f, unsigned char *buf, size_t *used, uint16_t v)
{
    if (*used + 2u > WM_STAGE_SIZE) {
        if (sys_fwrite(buf, 1, *used, f) != *used)
            return -1;
        *used = 0;
    }
    store_le16(buf + *used, v);
    *used += 2u;
    return 0;
}

static int flush_u16_buf(FILE *f, unsigned char *buf, size_t *used)
{
    if (*used == 0)
        return 0;
    if (sys_fwrite(buf, 1, *used, f) != *used)
        return -1;
    *used = 0;
    return 0;
}

static int rewind_truncate(FILE *f)
{
    if (sys_fflush(f) != 0 || sys_fseeko(f, 0, SEEK_SET) != 0)
        return -1;
    int fd = fileno(f);
    if (fd < 0 || sys_ftruncate(fd, 0) != 0)
        return -1;
    clearerr(f);
    return 0;
}

enum build_status wm_write_section(FILE *out, FILE *spool, uint64_t n, const struct wm_params *p,
                                   const struct wm_tmp_factory *tmp, uint64_t mem_budget, const uint64_t *sum,
                                   uint64_t *wm_bytes_out, uint32_t *wm_crc32_out)
{
    uint64_t lpl = 0, cpl = 0, crc_off = 0, ones_off = 0, total_bytes = 0;
    if (out == NULL || spool == NULL || p == NULL ||
        wm_layout(n, p->wm_bits, &lpl, &cpl, &crc_off, &ones_off, &total_bytes) != 0)
        return BUILD_WRITE_ERROR;

    if (sys_fflush(out) != 0)
        return BUILD_WRITE_ERROR;
    if (sys_fflush(spool) != 0 || sys_fseeko(spool, 0, SEEK_SET) != 0)
        return BUILD_TEMP_ERROR;
    off_t wm_off_signed = ftello(out);
    if (wm_off_signed < 0 || total_bytes > (uint64_t)INT64_MAX - (uint64_t)wm_off_signed)
        return BUILD_WRITE_ERROR;

    if ((uint64_t)p->wm_bits * cpl > SIZE_MAX / sizeof(uint32_t))
        return BUILD_NO_MEMORY;
    size_t total_chunks = (size_t)((uint64_t)p->wm_bits * cpl);
    uint32_t *chunk_crcs = sys_calloc(total_chunks, sizeof *chunk_crcs);
    uint16_t *chunk_ones = sys_calloc(total_chunks, sizeof *chunk_ones);
    unsigned char *stage = sys_malloc(WM_STAGE_SIZE);
    if (chunk_crcs == NULL || chunk_ones == NULL || stage == NULL) {
        free(chunk_crcs);
        free(chunk_ones);
        free(stage);
        return BUILD_NO_MEMORY;
    }

    unsigned char hdr[WM_HEADER_SIZE];
    memset(hdr, 0, sizeof hdr);
    if (sys_fwrite(hdr, 1, sizeof hdr, out) != sizeof hdr) {
        int saved_err = errno;
        free(chunk_crcs);
        free(chunk_ones);
        free(stage);
        errno = saved_err;
        return BUILD_WRITE_ERROR;
    }

    uint64_t zeros[WM_MAX_BITS];
    memset(zeros, 0, sizeof zeros);
    struct level_emitter em;
    memset(&em, 0, sizeof em);
    em.out = out;
    em.stage = stage;
    em.cpl = cpl;

    enum build_status status = BUILD_OK;
    int saved_err = 0;

    /* Fast in-RAM path when 2 * n * sizeof(uint16_t) fits in mem_budget. */
    uint16_t *ram_a = NULL, *ram_b = NULL;
    int use_ram = 0;
    if (n <= SIZE_MAX / 4u && 4u * n <= mem_budget) {
        ram_a = sys_malloc((size_t)n * sizeof *ram_a);
        ram_b = p->wm_bits > 1u ? sys_malloc((size_t)n * sizeof *ram_b) : NULL;
        if (ram_a != NULL && (p->wm_bits == 1u || ram_b != NULL))
            use_ram = 1;
        else {
            free(ram_a);
            free(ram_b);
            ram_a = ram_b = NULL;
        }
    }

    if (use_ram) {
        /* Load spool (LE uint16_t) once into ram_a. */
        uint64_t loaded = 0, seen = 0;
        while (loaded < n) {
            uint64_t rem = n - loaded;
            size_t take = rem > (WM_STAGE_SIZE / 2u) ? (WM_STAGE_SIZE / 2u) : (size_t)rem;
            errno = 0;
            if (sys_fread(stage, 2u, take, spool) != take) {
                saved_err = errno != 0 ? errno : EIO;
                status = BUILD_TEMP_ERROR;
                goto cleanup;
            }
            for (size_t i = 0; i < take; i++) {
                ram_a[loaded + i] = load_le16(stage + 2u * i);
                seen += ram_a[loaded + i];
            }
            loaded += (uint64_t)take;
        }
        if (sum != NULL && seen != *sum) {
            saved_err = EIO;
            status = BUILD_TEMP_ERROR;
            goto cleanup;
        }

        uint16_t *cur = ram_a;
        uint16_t *next = ram_b;
        for (uint32_t d = 0; d < p->wm_bits; d++) {
            unsigned shift = p->wm_bits - 1u - d;
            emitter_reset_level(&em, chunk_crcs + (size_t)d * (size_t)cpl,
                                chunk_ones + (size_t)d * (size_t)cpl);
            for (uint64_t i = 0; i < n; i++) {
                if (emitter_push_bit(&em, ((unsigned)cur[i] >> shift) & 1u) != 0) {
                    saved_err = errno != 0 ? errno : EIO;
                    status = BUILD_WRITE_ERROR;
                    goto cleanup;
                }
            }
            if (emitter_finish_level(&em) != 0) {
                saved_err = errno != 0 ? errno : EIO;
                status = BUILD_WRITE_ERROR;
                goto cleanup;
            }
            zeros[d] = em.zeros;
            if (d + 1u < p->wm_bits) {
                uint64_t p0 = 0, p1 = em.zeros;
                for (uint64_t i = 0; i < n; i++) {
                    uint16_t v = cur[i];
                    if (((unsigned)v >> shift) & 1u)
                        next[p1++] = v;
                    else
                        next[p0++] = v;
                }
                uint16_t *sw = cur;
                cur = next;
                next = sw;
            }
        }
    } else {
        /* O(1)-RAM streaming 4-handle partition path (matches in-RAM path byte for byte). */
        if (tmp == NULL || tmp->open == NULL) {
            saved_err = EIO;
            status = BUILD_TEMP_ERROR;
            goto cleanup;
        }
        unsigned char *rbuf = sys_malloc(WM_STAGE_SIZE);
        unsigned char *wbuf0 = sys_malloc(WM_STAGE_SIZE);
        unsigned char *wbuf1 = sys_malloc(WM_STAGE_SIZE);
        FILE *f_in0 = NULL, *f_in1 = NULL, *f_out0 = NULL, *f_out1 = NULL;
        if (rbuf == NULL || wbuf0 == NULL || wbuf1 == NULL) {
            free(rbuf);
            free(wbuf0);
            free(wbuf1);
            status = BUILD_NO_MEMORY;
            goto cleanup;
        }
        if (p->wm_bits > 1u) {
            errno = 0;
            f_out0 = tmp->open(tmp->ctx);
            if (f_out0 != NULL)
                f_out1 = tmp->open(tmp->ctx);
            if (p->wm_bits > 2u && f_out0 != NULL && f_out1 != NULL) {
                f_in0 = tmp->open(tmp->ctx);
                if (f_in0 != NULL)
                    f_in1 = tmp->open(tmp->ctx);
            }
            if (f_out0 == NULL || f_out1 == NULL || (p->wm_bits > 2u && (f_in0 == NULL || f_in1 == NULL))) {
                saved_err = errno != 0 ? errno : EIO;
                if (f_out0)
                    sys_fclose(f_out0);
                if (f_out1)
                    sys_fclose(f_out1);
                if (f_in0)
                    sys_fclose(f_in0);
                if (f_in1)
                    sys_fclose(f_in1);
                free(rbuf);
                free(wbuf0);
                free(wbuf1);
                status = BUILD_TEMP_ERROR;
                goto cleanup;
            }
        }

        uint64_t in0_cnt = n, in1_cnt = 0;
        for (uint32_t d = 0; d < p->wm_bits; d++) {
            unsigned shift = p->wm_bits - 1u - d;
            int need_part = d + 1u < p->wm_bits;
            size_t u0 = 0, u1 = 0;
            uint64_t seen = 0;
            emitter_reset_level(&em, chunk_crcs + (size_t)d * (size_t)cpl,
                                chunk_ones + (size_t)d * (size_t)cpl);

            FILE *srcs[2];
            uint64_t cnts[2];
            unsigned nsrc = 0;
            if (d == 0u) {
                srcs[0] = spool;
                cnts[0] = n;
                nsrc = 1u;
            } else {
                srcs[0] = f_in0;
                cnts[0] = in0_cnt;
                srcs[1] = f_in1;
                cnts[1] = in1_cnt;
                nsrc = 2u;
                errno = 0;
                if (sys_fseeko(f_in0, 0, SEEK_SET) != 0 || sys_fseeko(f_in1, 0, SEEK_SET) != 0) {
                    saved_err = errno != 0 ? errno : EIO;
                    status = BUILD_TEMP_ERROR;
                    break;
                }
            }

            for (unsigned s = 0; s < nsrc && status == BUILD_OK; s++) {
                uint64_t rem = cnts[s];
                while (rem > 0) {
                    size_t take = rem > (WM_STAGE_SIZE / 2u) ? (WM_STAGE_SIZE / 2u) : (size_t)rem;
                    errno = 0;
                    if (sys_fread(rbuf, 2u, take, srcs[s]) != take) {
                        saved_err = errno != 0 ? errno : EIO;
                        status = BUILD_TEMP_ERROR;
                        break;
                    }
                    for (size_t i = 0; i < take; i++) {
                        uint16_t v = load_le16(rbuf + 2u * i);
                        unsigned bit = ((unsigned)v >> shift) & 1u;
                        seen += v;
                        if (emitter_push_bit(&em, bit) != 0) {
                            saved_err = errno != 0 ? errno : EIO;
                            status = BUILD_WRITE_ERROR;
                            break;
                        }
                        if (need_part) {
                            if (bit == 0u) {
                                if (write_u16_buf(f_out0, wbuf0, &u0, v) != 0) {
                                    saved_err = errno != 0 ? errno : EIO;
                                    status = BUILD_TEMP_ERROR;
                                    break;
                                }
                            } else {
                                if (write_u16_buf(f_out1, wbuf1, &u1, v) != 0) {
                                    saved_err = errno != 0 ? errno : EIO;
                                    status = BUILD_TEMP_ERROR;
                                    break;
                                }
                            }
                        }
                    }
                    if (status != BUILD_OK)
                        break;
                    rem -= (uint64_t)take;
                }
            }
            if (status != BUILD_OK)
                break;
            if (sum != NULL && seen != *sum) { /* each level reads the same values, in another order */
                saved_err = EIO;
                status = BUILD_TEMP_ERROR;
                break;
            }
            if (emitter_finish_level(&em) != 0) {
                saved_err = errno != 0 ? errno : EIO;
                status = BUILD_WRITE_ERROR;
                break;
            }
            if (need_part && (flush_u16_buf(f_out0, wbuf0, &u0) != 0 || flush_u16_buf(f_out1, wbuf1, &u1) != 0)) {
                saved_err = errno != 0 ? errno : EIO;
                status = BUILD_TEMP_ERROR;
                break;
            }
            zeros[d] = em.zeros;
            in0_cnt = em.zeros;
            in1_cnt = em.ones;

            if (need_part) {
                if (d == 0u && p->wm_bits == 2u) {
                    f_in0 = f_out0;
                    f_in1 = f_out1;
                    f_out0 = NULL;
                    f_out1 = NULL;
                } else {
                    FILE *sw0 = f_in0, *sw1 = f_in1;
                    f_in0 = f_out0;
                    f_in1 = f_out1;
                    f_out0 = sw0;
                    f_out1 = sw1;
                    if (d + 2u < p->wm_bits && (rewind_truncate(f_out0) != 0 || rewind_truncate(f_out1) != 0)) {
                        saved_err = errno != 0 ? errno : EIO;
                        status = BUILD_TEMP_ERROR;
                        break;
                    }
                }
            }
        }
        if (f_in0)
            sys_fclose(f_in0);
        if (f_in1)
            sys_fclose(f_in1);
        if (f_out0)
            sys_fclose(f_out0);
        if (f_out1)
            sys_fclose(f_out1);
        free(rbuf);
        free(wbuf0);
        free(wbuf1);
        if (status != BUILD_OK)
            goto cleanup;
    }

    /* Emit per-chunk CRC-32 table (u32 LE) + per-chunk popcount table (u16 LE) and compute
     * wm_crc32 = crc32(hdr192 || chunk_crcs || chunk_ones). */
    encode_wm_header(hdr, n, lpl, p, zeros);
    uint32_t wm_crc = crc32_chunked(0u, hdr, WM_HEADER_SIZE);

    size_t idx = 0;
    while (idx < total_chunks) {
        size_t take = total_chunks - idx;
        if (take > WM_STAGE_SIZE / 4u)
            take = WM_STAGE_SIZE / 4u;
        for (size_t i = 0; i < take; i++)
            store_le32(stage + 4u * i, chunk_crcs[idx + i]);
        size_t bytes = take * 4u;
        wm_crc = crc32_chunked(wm_crc, stage, bytes);
        if (sys_fwrite(stage, 1, bytes, out) != bytes) {
            saved_err = errno != 0 ? errno : EIO;
            status = BUILD_WRITE_ERROR;
            goto cleanup;
        }
        idx += take;
    }

    idx = 0;
    while (idx < total_chunks) {
        size_t take = total_chunks - idx;
        if (take > WM_STAGE_SIZE / 2u)
            take = WM_STAGE_SIZE / 2u;
        for (size_t i = 0; i < take; i++)
            store_le16(stage + 2u * i, chunk_ones[idx + i]);
        size_t bytes = take * 2u;
        wm_crc = crc32_chunked(wm_crc, stage, bytes);
        if (sys_fwrite(stage, 1, bytes, out) != bytes) {
            saved_err = errno != 0 ? errno : EIO;
            status = BUILD_WRITE_ERROR;
            goto cleanup;
        }
        idx += take;
    }

    if (sys_fflush(out) != 0 || sys_fseeko(out, wm_off_signed, SEEK_SET) != 0 ||
        sys_fwrite(hdr, 1, WM_HEADER_SIZE, out) != WM_HEADER_SIZE || sys_fflush(out) != 0 ||
        sys_fseeko(out, wm_off_signed + (off_t)total_bytes, SEEK_SET) != 0) {
        saved_err = errno != 0 ? errno : EIO;
        status = BUILD_WRITE_ERROR;
        goto cleanup;
    }

    if (wm_bytes_out != NULL)
        *wm_bytes_out = total_bytes;
    if (wm_crc32_out != NULL)
        *wm_crc32_out = wm_crc;

cleanup:
    free(ram_a);
    free(ram_b);
    free(chunk_crcs);
    free(chunk_ones);
    free(stage);
    if (status != BUILD_OK && saved_err != 0)
        errno = saved_err;
    return status;
}

/* ============================================================================
 * Immutable Pure-pread() / Buffer Wavelet Matrix Reader
 * ============================================================================ */

struct wm_index {
    int fd;                   /* borrowed fd (>= 0) or -1 in buffer mode */
    const unsigned char *buf; /* borrowed buffer or NULL in fd mode */
    uint64_t file_size;
    uint64_t n;
    uint64_t wm_off;
    uint64_t wm_bytes;
    uint64_t lpl;
    uint64_t cpl;
    uint64_t scpl; /* ceil(cpl / 64): super-chunk prefix anchors */
    struct wm_params params;
    uint64_t zeros[WM_MAX_BITS];
    uint64_t lvl_off[WM_MAX_BITS];
    uint32_t *chunk_crcs;    /* [wm_bits * cpl] */
    uint16_t *chunk_ones;    /* [wm_bits * cpl]: exact 1-bits in each 64-line chunk */
    uint64_t *super_prefix1; /* [wm_bits * scpl]: cumulative 1-bits before chunk (s * 64) */
    struct blkcache *cache;  /* optional shared checked-data CLOCK cache (borrowed) */
    _Atomic uint64_t dataset_id; /* monotonic handle ID for cache keys (rotated on ctime-only) */
    _Atomic int bypass_cache; /* non-zero after on-disk mutation/corruption: skip blkcache */
#ifdef GPSTILES_WASM
    struct remote_index *remote; /* the file lies on a server */
#endif
};

static struct blkcache *wm_active_cache(const struct wm_index *wm)
{
    if (wm->cache == NULL || atomic_load_explicit(&wm->bypass_cache, memory_order_acquire) != 0)
        return NULL;
    return wm->cache;
}

static struct blkcache_key wm_cache_key_id(uint64_t dataset_id, unsigned d, uint64_t chk)
{
    return (struct blkcache_key){
        .dataset_id = dataset_id,
        .chunk_id = chk,
        .section = BLKCACHE_WM_CHUNK,
        .level = (uint16_t)d,
    };
}

#ifdef __linux__
static uint64_t wm_os_page_size(void)
{
    long ps = sysconf(_SC_PAGESIZE);
    if (ps >= 4096 && ((uint64_t)ps & ((uint64_t)ps - 1u)) == 0u)
        return (uint64_t)ps;
    return 4096u;
}
#endif

/* Drops full interior OS pages of an admitted read from the Linux page cache (never rounds
 * outward, so uncached neighboring chunks on shared boundary pages are never evicted). Gated
 * on admission and large buffer-pool sizing so default 64 MiB L1 caches preserve Linux L2 hits. */
static void wm_fadvise_dontneed(const struct wm_index *wm, uint64_t off, size_t len)
{
#ifdef __linux__
    if (wm->cache == NULL || wm->fd < 0 || len == 0u)
        return;
    size_t cap = blkcache_capacity_bytes(wm->cache);
    if (cap < BLKCACHE_DONTNEED_MIN_BYTES || wm->file_size <= (uint64_t)cap * BLKCACHE_DONTNEED_FILE_RATIO)
        return;
    uint64_t ps = wm_os_page_size();
    if (len < ps)
        return;
    uint64_t mask = ps - 1u;
    uint64_t d_off = (off + mask) & ~mask;
    uint64_t d_end = (off + (uint64_t)len) & ~mask;
    if (d_end > d_off)
        (void)posix_fadvise(wm->fd, (off_t)d_off, (off_t)(d_end - d_off), POSIX_FADV_DONTNEED);
#else
    (void)wm;
    (void)off;
    (void)len;
#endif
}

/* Optional Linux readahead hint for multi-span ReadBatch windows. Disabled by default until
 * bare-metal Linux NVMe / EBS gp3 benchmarks (Step 39) confirm physical-cold gains without
 * warm OS-page-cache syscall regression; enable via -DGPSTILES_ENABLE_WILLNEED. */
static void wm_fadvise_willneed(const struct wm_index *wm, const ReadBatch *rb)
{
#if defined(__linux__) && defined(POSIX_FADV_WILLNEED) && !defined(__wasm__) && defined(GPSTILES_ENABLE_WILLNEED)
    if (wm->fd < 0 || wm->buf != NULL || rb == NULL || rb->n < 2u || wm_active_cache(wm) == NULL)
        return;
    /* Start at s = 1: v[0] is issued immediately via demand pread on si = 0. */
    for (uint32_t s = 1u; s < rb->n; s++)
        (void)posix_fadvise(wm->fd, (off_t)rb->v[s].off, (off_t)rb->v[s].len, POSIX_FADV_WILLNEED);
#else
    (void)wm;
    (void)rb;
#endif
}

static uint64_t chunk_prefix1(const struct wm_index *wm, unsigned d, uint64_t chk)
{
    uint64_t super_idx = chk >> 6;
    uint64_t p = wm->super_prefix1[(size_t)d * (size_t)wm->scpl + (size_t)super_idx];
    uint64_t base_chk = (uint64_t)d * wm->cpl;
    uint64_t start_c = super_idx << 6;
    for (uint64_t c = start_c; c < chk; c++)
        p += wm->chunk_ones[base_chk + c];
    return p;
}

static uint64_t chunk_bits(const struct wm_index *wm, uint64_t chk)
{
    uint64_t bit_lo = chk * WM_CHUNK_LINES * WM_LINE_BITS;
    if (bit_lo >= wm->n)
        return 0u;
    uint64_t rem = wm->n - bit_lo;
    uint64_t full = (uint64_t)WM_CHUNK_LINES * WM_LINE_BITS;
    return rem < full ? rem : full;
}

static int wm_read_src(const struct wm_index *wm, unsigned char *dst, size_t len, uint64_t off,
                       enum wm_err *err_out, int *errno_out)
{
    if (off > wm->file_size || len > wm->file_size - off) {
        if (err_out != NULL && *err_out == WM_OK)
            *err_out = WM_E_CORRUPT;
        return -1;
    }
    if (wm->buf != NULL) {
        if (off > (uint64_t)SIZE_MAX || (uint64_t)len > (uint64_t)SIZE_MAX - off) {
            if (err_out != NULL && *err_out == WM_OK)
                *err_out = WM_E_CORRUPT;
            return -1;
        }
        memcpy(dst, wm->buf + (size_t)off, len);
        return 0;
    }
    int eof = 0, sys_err = 0;
    if (pread_exact_fd(wm->fd, dst, len, off, wm->file_size, &eof, &sys_err) != 0) {
        if (err_out != NULL && *err_out == WM_OK)
            *err_out = eof ? WM_E_CORRUPT : WM_E_IO;
        if (errno_out != NULL && !eof)
            *errno_out = sys_err;
        return -1;
    }
    return 0;
}

static uint64_t line_popcount7(const uint64_t w[7])
{
    uint64_t pc = 0;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(__POPCNT__)
    if (wm_x86_popcnt_supported()) {
        pc = line_popcount7_hw(w);
    } else {
        for (unsigned k = 0; k < 7u; k++)
            pc += wm_popcount64_sw(w[k]);
    }
#else
    for (unsigned k = 0; k < 7u; k++)
        pc += popcount64(w[k]);
#endif
    return pc;
}

/* Decodes one 64-byte LE wm_line, enforces all structural anti-underflow invariants, and
 * optionally returns the line's exact 1-bit popcount in *pc_out. */
static int decode_and_check_line_pc(const struct wm_index *wm, unsigned d, uint64_t line_idx,
                                    const unsigned char raw[WM_LINE_BYTES], struct wm_line *out,
                                    uint64_t *pc_out)
{
    if (line_idx >= wm->lpl)
        return -1;
    out->prefix1 = load_le64(raw);
    for (unsigned k = 0; k < 7u; k++)
        out->w[k] = load_le64(raw + 8u + 8u * k);

    uint64_t base = line_idx * WM_LINE_BITS;
    uint64_t nb = base < wm->n ? (wm->n - base < WM_LINE_BITS ? wm->n - base : WM_LINE_BITS) : 0u;
    if (line_idx == 0u && out->prefix1 != 0u)
        return -1;
    if (out->prefix1 > base)
        return -1;

    /* Unused bits at or beyond nb (including all bits of a sentinel line where nb == 0) must be 0. */
    for (unsigned k = 0; k < 7u; k++) {
        uint64_t wstart = (uint64_t)k * 64u;
        if (wstart >= nb) {
            if (out->w[k] != 0u)
                return -1;
        } else if (nb - wstart < 64u) {
            unsigned valid = (unsigned)(nb - wstart);
            uint64_t mask = (UINT64_C(1) << valid) - 1u;
            if ((out->w[k] & ~mask) != 0u)
                return -1;
        }
    }
    uint64_t pc = line_popcount7(out->w);

    uint64_t ones = wm->n - wm->zeros[d];
    if (pc > ones || out->prefix1 > ones - pc)
        return -1;
    uint64_t line_zeros = (base + nb) - (out->prefix1 + pc);
    if (line_zeros > wm->zeros[d])
        return -1;
    if (pc_out != NULL)
        *pc_out = pc;
    return 0;
}

static int decode_and_check_line(const struct wm_index *wm, unsigned d, uint64_t line_idx,
                                 const unsigned char raw[WM_LINE_BYTES], struct wm_line *out)
{
    return decode_and_check_line_pc(wm, d, line_idx, raw, out, NULL);
}

static uint64_t rank1_in_line(const struct wm_line *L, unsigned off_in_line)
{
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(__POPCNT__)
    if (wm_x86_popcnt_supported())
        return rank1_in_line_hw(L, off_in_line);
    unsigned wi = off_in_line >> 6;
    unsigned bi = off_in_line & 63u;
    uint64_t r = L->prefix1;
    for (unsigned k = 0; k < wi; k++)
        r += wm_popcount64_sw(L->w[k]);
    if (bi > 0u)
        r += wm_popcount64_sw(L->w[wi] & ((UINT64_C(1) << bi) - 1u));
    return r;
#else
    unsigned wi = off_in_line >> 6;
    unsigned bi = off_in_line & 63u;
    uint64_t r = L->prefix1;
    for (unsigned k = 0; k < wi; k++)
        r += popcount64(L->w[k]);
    if (bi > 0u)
        r += popcount64(L->w[wi] & ((UINT64_C(1) << bi) - 1u));
    return r;
#endif
}

static int eval_chunk_ranks_base(const struct wm_line *restrict lines, uint64_t chk_lo_bit, uint64_t chk_hi_bit,
                                 uint64_t wm_n, uint64_t ones, uint64_t zeros_d, const uint64_t *restrict pos, size_t i,
                                 size_t limit, uint64_t *restrict out_r1, uint64_t *ranks_done_io, size_t *end_out)
{
    uint64_t line_lo = 0u, line_hi = 0u;
    const struct wm_line *cur_L = NULL;
    uint64_t wpfx[7] = {0};
    uint64_t prev_p = UINT64_MAX;
    uint64_t prev_r1 = i > 0u ? out_r1[i - 1u] : 0u;
    uint64_t dups = 0u;
    size_t k = i;
    for (; k < limit; k++) {
        uint64_t p = pos[k];
        if (p >= chk_hi_bit)
            break;
        if (k > i) {
            if (p == prev_p) {
                out_r1[k] = prev_r1;
                dups++;
                continue;
            }
            if ((p < prev_p) | (p > wm_n)) {
                *ranks_done_io += (uint64_t)(k - i) - dups;
                return -1;
            }
        } else if (p > wm_n) {
            return -1;
        }
        if (p >= line_hi) {
            uint32_t rem = (uint32_t)(p - chk_lo_bit);
            uint32_t ln_rel = rem / WM_LINE_BITS;
            cur_L = &lines[ln_rel];
            line_lo = chk_lo_bit + (uint64_t)ln_rel * WM_LINE_BITS;
            line_hi = line_lo + WM_LINE_BITS;
            uint64_t acc = cur_L->prefix1;
            wpfx[0] = acc;
            acc += popcount64(cur_L->w[0]);
            wpfx[1] = acc;
            acc += popcount64(cur_L->w[1]);
            wpfx[2] = acc;
            acc += popcount64(cur_L->w[2]);
            wpfx[3] = acc;
            acc += popcount64(cur_L->w[3]);
            wpfx[4] = acc;
            acc += popcount64(cur_L->w[4]);
            wpfx[5] = acc;
            acc += popcount64(cur_L->w[5]);
            wpfx[6] = acc;
        }
        unsigned off = (unsigned)(p - line_lo);
        unsigned wi = off >> 6;
        unsigned bi = off & 63u;
        uint64_t r1 = wpfx[wi] + popcount64(cur_L->w[wi] & ((UINT64_C(1) << bi) - 1u));
        if ((r1 > p) | (r1 > ones) | (p - r1 > zeros_d) | (r1 < prev_r1)) {
            *ranks_done_io += (uint64_t)(k - i + 1u) - dups;
            return -1;
        }
        out_r1[k] = r1;
        prev_p = p;
        prev_r1 = r1;
    }
    *ranks_done_io += (uint64_t)(k - i) - dups;
    if (end_out != NULL)
        *end_out = k;
    return 0;
}

static inline int eval_chunk_ranks(const struct wm_line *lines, uint64_t chk_lo_bit, uint64_t chk_hi_bit,
                                   uint64_t wm_n, uint64_t ones, uint64_t zeros_d, const uint64_t *pos, size_t i,
                                   size_t limit, uint64_t *out_r1, uint64_t *ranks_done_io, size_t *end_out)
{
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(__POPCNT__)
    if (wm_x86_popcnt_supported())
        return eval_chunk_ranks_hw(lines, chk_lo_bit, chk_hi_bit, wm_n, ones, zeros_d, pos, i, limit, out_r1,
                                   ranks_done_io, end_out);
#endif
    return eval_chunk_ranks_base(lines, chk_lo_bit, chk_hi_bit, wm_n, ones, zeros_d, pos, i, limit, out_r1,
                                 ranks_done_io, end_out);
}

#ifdef GPSTILES_WASM
/* ---- Files on a server (remote.h). What the index knows of the chunks comes page by page, and the chunks one by one. ---- */

#define SET_REMOTE(wm, ix) ((wm)->remote = (ix))
#define WM_CHUNK_BYTES ((size_t)WM_CHUNK_LINES * WM_LINE_BYTES)
#define REMOTE_MAX_CHUNKS 65536u /* in one page, so that the products below stay under 2^64 */

struct chunk_span {
    uint32_t page;          /* its number among all levels' pages */
    uint64_t from, to;      /* its chunks: from..to-1 of the level */
    uint64_t before, after; /* the level's 1-bits before it, and up to its end: both are exact */
};

static struct chunk_span remote_chunks(const struct wm_index *wm, const struct remote_table *t, unsigned d, uint32_t page)
{
    const uint32_t of_level = t->pages / wm->params.wm_bits, i = d * of_level + page;
    struct chunk_span s = {.page = i, .from = (uint64_t)page * t->per_page, .to = wm->cpl, .before = remote_page_start(t, i),
                           .after = wm->n - wm->zeros[d]};
    if (page + 1u < of_level) {
        s.to = s.from + t->per_page;
        s.after = remote_page_start(t, i + 1u);
    }
    return s;
}

/* The tables of a file with a sidecar are as large as ever, but hold estimates at first: the 1-bits between the starts of two
 * pages are taken to lie evenly. */
static enum tilefile_status remote_tables(struct wm_index *wm, struct remote_index *ix)
{
    const struct remote_table *t = &ix->time;
    const unsigned levels = wm->params.wm_bits;
    if (t->per_page == 0u || t->per_page % 64u != 0u || t->per_page > REMOTE_MAX_CHUNKS || t->pages % levels != 0u ||
        t->pages / levels != (wm->cpl + t->per_page - 1u) / t->per_page)
        return TILEFILE_CORRUPT;
    if (wm->cpl > SIZE_MAX / 8u / WM_MAX_BITS)
        return TILEFILE_NO_MEMORY;
    wm->chunk_crcs = sys_calloc((size_t)levels * (size_t)wm->cpl, sizeof *wm->chunk_crcs);
    wm->chunk_ones = sys_calloc((size_t)levels * (size_t)wm->cpl, sizeof *wm->chunk_ones);
    wm->super_prefix1 = sys_calloc((size_t)levels * (size_t)wm->scpl, sizeof *wm->super_prefix1);
    if (wm->chunk_crcs == NULL || wm->chunk_ones == NULL || wm->super_prefix1 == NULL)
        return TILEFILE_NO_MEMORY;
    for (unsigned d = 0u; d < levels; d++) {
        for (uint32_t page = 0u; page < t->pages / levels; page++) {
            const struct chunk_span s = remote_chunks(wm, t, d, page);
            const uint64_t first_bit = s.from * WM_CHUNK_LINES * WM_LINE_BITS;
            const uint64_t bits = (s.to - 1u) * WM_CHUNK_LINES * WM_LINE_BITS + chunk_bits(wm, s.to - 1u) - first_bit;
            if (s.after - s.before > bits /* or it is after < before */ || (page == 0u && s.before != 0u))
                return TILEFILE_CORRUPT;
            uint64_t seen = 0u, given = 0u;
            for (uint64_t k = s.from; k < s.to; k++) {
                if (k % 64u == 0u)
                    wm->super_prefix1[(size_t)d * (size_t)wm->scpl + (size_t)(k / 64u)] = s.before + given;
                seen += chunk_bits(wm, k);
                const uint64_t upto = bits == 0u ? 0u : seen * (s.after - s.before) / bits;
                wm->chunk_ones[(size_t)d * (size_t)wm->cpl + (size_t)k] = (uint16_t)(upto - given);
                given = upto;
            }
        }
    }
    wm->remote = ix;
    return TILEFILE_OK;
}

/* What the tables say of a chunk is real: its page is here, or comes in now. 0: it is an estimate. */
static int remote_chunk_known(const struct wm_index *wm, unsigned d, uint64_t chk)
{
    const struct remote_table *t = &wm->remote->time;
    if (t->pages == 0u)
        return 1;
    const struct chunk_span s = remote_chunks(wm, t, d, (uint32_t)(chk / t->per_page));
    if (t->here[s.page])
        return 1;
    const unsigned char *crcs = remote_page(wm->remote, t, s.page);
    if (crcs == NULL)
        return 0;
    const unsigned char *ones = crcs + 4u * (size_t)t->per_page;
    uint64_t sum = s.before;
    int fits = 1;
    for (uint64_t k = s.from; k < s.to; k++) {
        const uint16_t n = load_le16(ones + 2u * (size_t)(k - s.from));
        fits &= n <= chunk_bits(wm, k);
        sum += n;
    }
    if (!fits || sum != s.after) {
        remote_bad_page(wm->remote, t, s.page);
        return 0;
    }
    sum = s.before;
    for (uint64_t k = s.from; k < s.to; k++) {
        const size_t at = (size_t)d * (size_t)wm->cpl + (size_t)k;
        if (k % 64u == 0u)
            wm->super_prefix1[(size_t)d * (size_t)wm->scpl + (size_t)(k / 64u)] = sum;
        wm->chunk_crcs[at] = load_le32(crcs + 4u * (size_t)(k - s.from));
        wm->chunk_ones[at] = load_le16(ones + 2u * (size_t)(k - s.from));
        sum += wm->chunk_ones[at];
    }
    t->here[s.page] = 1u;
    return 1;
}

/* Lines for a chunk that isn't here: as many 1-bits as the tables say, evenly spread. All checks but the CRC-32 hold for them. */
static void remote_make_up(const struct wm_index *wm, unsigned d, uint64_t chk, unsigned char *raw, size_t bytes)
{
    const uint64_t bits = chunk_bits(wm, chk), ones = wm->chunk_ones[(size_t)d * (size_t)wm->cpl + (size_t)chk];
    const uint64_t before = chunk_prefix1(wm, d, chk);
    uint64_t seen = 0u, given = 0u;
    for (const unsigned char *end = raw + bytes; raw < end; raw += WM_LINE_BYTES) {
        store_le64(raw, before + given);
        for (unsigned k = 1u; k <= 7u; k++) {
            seen += bits - seen < 64u ? bits - seen : 64u;
            const uint64_t upto = bits == 0u ? 0u : seen * ones / bits, n = upto - given;
            store_le64(raw + 8u * k, n == 64u ? UINT64_MAX : (UINT64_C(1) << n) - 1u); /* the first n bits of this word */
            given = upto;
        }
    }
}
#else
#define SET_REMOTE(wm, ix) ((void)0)
#define remote_tables(wm, ix) TILEFILE_OK
#endif

enum tilefile_status wm_open(int fd, const unsigned char *buf, uint64_t file_size, uint64_t n,
                             uint64_t wm_off, uint64_t wm_bytes, int64_t hdr_t_epoch, uint32_t hdr_t_step,
                             uint32_t hdr_wm_bits, uint32_t hdr_wm_crc32, struct wm_index **out)
{
    *out = NULL;
    uint64_t lpl = 0, cpl = 0, crc_off = 0, ones_off = 0, expected_bytes = 0;
    if (hdr_t_step == 0u || (wm_off & 63u) != 0u ||
        wm_layout(n, hdr_wm_bits, &lpl, &cpl, &crc_off, &ones_off, &expected_bytes) != 0)
        return TILEFILE_CORRUPT;
    if (wm_bytes != expected_bytes || wm_off > file_size || wm_bytes != file_size - wm_off)
        return TILEFILE_CORRUPT;

    struct wm_index *wm = sys_calloc(1, sizeof *wm);
    unsigned char *stage = sys_malloc(WM_OPEN_STAGE_SIZE);
    if (wm == NULL || stage == NULL) {
        free(stage);
        free(wm);
        return TILEFILE_NO_MEMORY;
    }
    wm->fd = fd;
    wm->buf = buf;
    wm->file_size = file_size;
    wm->n = n;
    wm->wm_off = wm_off;
    wm->wm_bytes = wm_bytes;
    wm->lpl = lpl;
    wm->cpl = cpl;
    wm->scpl = (cpl + 63u) / 64u;
    struct remote_index *const remote = buf == NULL ? remote_index_of(fd) : NULL;
    const int has_sidecar = remote != NULL && remote->head != NULL;

    enum wm_err io_err = WM_OK;
    int sys_err = 0;
    unsigned char hdr[WM_HEADER_SIZE];
    if (has_sidecar) {
        memcpy(hdr, remote->time_head, sizeof hdr);
    } else if (wm_read_src(wm, hdr, WM_HEADER_SIZE, wm_off, &io_err, &sys_err) != 0) {
        free(stage);
        free(wm);
        if (io_err == WM_E_IO) {
            errno = sys_err != 0 ? sys_err : EIO;
            return TILEFILE_OPEN_ERROR;
        }
        return TILEFILE_CORRUPT;
    }

    if (memcmp(hdr, WM_MAGIC, 8) != 0 || load_le32(hdr + 8) != WM_LINE_BITS ||
        load_le32(hdr + 12) != WM_CHUNK_LINES || load_le64(hdr + 16) != n || load_le64(hdr + 24) != lpl) {
        free(stage);
        free(wm);
        return TILEFILE_CORRUPT;
    }
    for (size_t i = 52u; i < 64u; i++) {
        if (hdr[i] != 0u) {
            free(stage);
            free(wm);
            return TILEFILE_CORRUPT;
        }
    }

    int64_t t_min = (int64_t)load_le64(hdr + 32);
    int64_t t_max = (int64_t)load_le64(hdr + 40);
    uint32_t max_bucket = load_le32(hdr + 48);
    if (t_min < IMPORT_TIME_MIN || t_max > IMPORT_TIME_MAX || t_min > t_max || hdr_t_epoch != t_min) {
        free(stage);
        free(wm);
        return TILEFILE_CORRUPT;
    }
    uint64_t max_b64 = ((uint64_t)t_max - (uint64_t)hdr_t_epoch) / hdr_t_step;
    if (max_b64 > 65535u || (uint32_t)max_b64 != max_bucket || max_bucket >= (UINT32_C(1) << hdr_wm_bits) ||
        bit_width_u32(max_bucket) != hdr_wm_bits) {
        free(stage);
        free(wm);
        return TILEFILE_CORRUPT;
    }
    wm->params = (struct wm_params){
        .t_min = t_min,
        .t_max = t_max,
        .t_epoch = hdr_t_epoch,
        .t_step = hdr_t_step,
        .wm_bits = hdr_wm_bits,
        .max_bucket = max_bucket,
    };

    for (unsigned d = 0; d < WM_MAX_BITS; d++) {
        wm->zeros[d] = load_le64(hdr + 64u + 8u * d);
        if (d < hdr_wm_bits) {
            if (wm->zeros[d] > n) {
                free(stage);
                free(wm);
                return TILEFILE_CORRUPT;
            }
            wm->lvl_off[d] = wm_off + WM_HEADER_SIZE + (uint64_t)d * lpl * WM_LINE_BYTES;
        } else if (wm->zeros[d] != 0u) {
            free(stage);
            free(wm);
            return TILEFILE_CORRUPT;
        }
    }

    if (has_sidecar) {
        free(stage);
        const enum tilefile_status st = remote_tables(wm, remote);
        if (st != TILEFILE_OK)
            wm_close(wm);
        else
            *out = wm;
        return st;
    }

    /* Verify first line (prefix1 == 0) and last line (exact total_ones & zero tail bits) of every
     * level BEFORE allocating chunk tables (rejects zeroed sparse holes in O(wm_bits) I/O). Over a network
     * that would take a round trip for each: there, a chunk's lines are checked when it comes. */
    for (unsigned d = 0; d < hdr_wm_bits && remote == NULL; d++) {
        unsigned char raw[WM_LINE_BYTES];
        struct wm_line line;
        if (wm_read_src(wm, raw, WM_LINE_BYTES, wm->lvl_off[d], &io_err, &sys_err) != 0 ||
            decode_and_check_line(wm, d, 0u, raw, &line) != 0) {
            free(stage);
            free(wm);
            if (io_err == WM_E_IO) {
                errno = sys_err != 0 ? sys_err : EIO;
                return TILEFILE_OPEN_ERROR;
            }
            return TILEFILE_CORRUPT;
        }
        uint64_t last_l = lpl - 1u;
        if (last_l > 0u) {
            if (wm_read_src(wm, raw, WM_LINE_BYTES, wm->lvl_off[d] + last_l * WM_LINE_BYTES, &io_err, &sys_err) != 0 ||
                decode_and_check_line(wm, d, last_l, raw, &line) != 0) {
                free(stage);
                free(wm);
                if (io_err == WM_E_IO) {
                    errno = sys_err != 0 ? sys_err : EIO;
                    return TILEFILE_OPEN_ERROR;
                }
                return TILEFILE_CORRUPT;
            }
        }
        uint64_t total_ones = rank1_in_line(&line, (unsigned)(n - last_l * WM_LINE_BITS));
        if (total_ones != n - wm->zeros[d]) {
            free(stage);
            free(wm);
            return TILEFILE_CORRUPT;
        }
    }

    /* Guard against forged sparse-file OOM: for metadata <= 8 MiB (up to ~2.4B timed points),
     * load chunk_crcs + chunk_ones in a single pass; above 8 MiB, stream-verify wm_crc32 and
     * chunk_ones bounds/sums in 256 KiB pieces BEFORE allocating heap tables. */
    uint64_t total_chunks64 = (uint64_t)hdr_wm_bits * cpl;
    uint64_t total_super64 = (uint64_t)hdr_wm_bits * wm->scpl;
    if (total_chunks64 > SIZE_MAX / sizeof(uint32_t) || total_super64 > SIZE_MAX / sizeof(uint64_t)) {
        free(stage);
        free(wm);
        return TILEFILE_NO_MEMORY;
    }
    size_t total_chunks = (size_t)total_chunks64;
    size_t total_super = (size_t)total_super64;
#ifndef WM_SINGLE_PASS_MAX_META
#define WM_SINGLE_PASS_MAX_META (UINT64_C(8) * 1024u * 1024u)
#endif
    if (total_chunks64 * 6u > WM_SINGLE_PASS_MAX_META) {
        uint32_t pre_crc = crc32_chunked(0u, hdr, WM_HEADER_SIZE);
        uint64_t ppos = wm_off + crc_off;
        size_t p_done = 0;
        while (p_done < total_chunks) {
            size_t take = total_chunks - p_done;
            if (take > WM_OPEN_STAGE_SIZE / 4u)
                take = WM_OPEN_STAGE_SIZE / 4u;
            size_t bytes = take * 4u;
            if (wm_read_src(wm, stage, bytes, ppos, &io_err, &sys_err) != 0) {
                free(stage);
                free(wm);
                if (io_err == WM_E_IO) {
                    errno = sys_err != 0 ? sys_err : EIO;
                    return TILEFILE_OPEN_ERROR;
                }
                return TILEFILE_CORRUPT;
            }
            pre_crc = crc32_chunked(pre_crc, stage, bytes);
            p_done += take;
            ppos += (uint64_t)bytes;
        }
        for (unsigned d = 0; d < hdr_wm_bits; d++) {
            uint64_t running = 0u;
            uint64_t chk = 0u;
            while (chk < cpl) {
                uint64_t rem = cpl - chk;
                size_t take = rem > (WM_OPEN_STAGE_SIZE / 2u) ? (WM_OPEN_STAGE_SIZE / 2u) : (size_t)rem;
                size_t bytes = take * 2u;
                if (wm_read_src(wm, stage, bytes, ppos, &io_err, &sys_err) != 0) {
                    free(stage);
                    free(wm);
                    if (io_err == WM_E_IO) {
                        errno = sys_err != 0 ? sys_err : EIO;
                        return TILEFILE_OPEN_ERROR;
                    }
                    return TILEFILE_CORRUPT;
                }
                pre_crc = crc32_chunked(pre_crc, stage, bytes);
                for (size_t i = 0; i < take; i++) {
                    uint16_t co = load_le16(stage + 2u * i);
                    if ((uint64_t)co > chunk_bits(wm, chk + (uint64_t)i)) {
                        free(stage);
                        free(wm);
                        return TILEFILE_CORRUPT;
                    }
                    running += co;
                }
                chk += (uint64_t)take;
                ppos += (uint64_t)bytes;
            }
            if (running != n - wm->zeros[d]) {
                free(stage);
                free(wm);
                return TILEFILE_CORRUPT;
            }
        }
        if (pre_crc != hdr_wm_crc32) {
            free(stage);
            free(wm);
            return TILEFILE_CORRUPT;
        }
    }

    wm->chunk_crcs = sys_malloc(total_chunks * sizeof *wm->chunk_crcs);
    wm->chunk_ones = sys_malloc(total_chunks * sizeof *wm->chunk_ones);
    wm->super_prefix1 = sys_malloc(total_super * sizeof *wm->super_prefix1);
    if (wm->chunk_crcs == NULL || wm->chunk_ones == NULL || wm->super_prefix1 == NULL) {
        free(stage);
        wm_close(wm);
        return TILEFILE_NO_MEMORY;
    }

    uint32_t wm_crc = crc32_chunked(0u, hdr, WM_HEADER_SIZE);
    size_t loaded = 0;
    uint64_t rpos = wm_off + crc_off;
    while (loaded < total_chunks) {
        size_t take = total_chunks - loaded;
        if (take > WM_OPEN_STAGE_SIZE / 4u)
            take = WM_OPEN_STAGE_SIZE / 4u;
        size_t bytes = take * 4u;
        if (wm_read_src(wm, stage, bytes, rpos, &io_err, &sys_err) != 0) {
            free(stage);
            wm_close(wm);
            if (io_err == WM_E_IO) {
                errno = sys_err != 0 ? sys_err : EIO;
                return TILEFILE_OPEN_ERROR;
            }
            return TILEFILE_CORRUPT;
        }
        wm_crc = crc32_chunked(wm_crc, stage, bytes);
        for (size_t i = 0; i < take; i++)
            wm->chunk_crcs[loaded + i] = load_le32(stage + 4u * i);
        loaded += take;
        rpos += (uint64_t)bytes;
    }
    loaded = 0;
    while (loaded < total_chunks) {
        size_t take = total_chunks - loaded;
        if (take > WM_OPEN_STAGE_SIZE / 2u)
            take = WM_OPEN_STAGE_SIZE / 2u;
        size_t bytes = take * 2u;
        if (wm_read_src(wm, stage, bytes, rpos, &io_err, &sys_err) != 0) {
            free(stage);
            wm_close(wm);
            if (io_err == WM_E_IO) {
                errno = sys_err != 0 ? sys_err : EIO;
                return TILEFILE_OPEN_ERROR;
            }
            return TILEFILE_CORRUPT;
        }
        wm_crc = crc32_chunked(wm_crc, stage, bytes);
        for (size_t i = 0; i < take; i++)
            wm->chunk_ones[loaded + i] = load_le16(stage + 2u * i);
        loaded += take;
        rpos += (uint64_t)bytes;
    }
    free(stage);
    if (wm_crc != hdr_wm_crc32) {
        wm_close(wm);
        return TILEFILE_CORRUPT;
    }

    /* Validate per-chunk popcount bounds and build super_prefix1 anchors for every level. */
    for (unsigned d = 0; d < hdr_wm_bits; d++) {
        uint64_t base_chk = (uint64_t)d * cpl;
        uint64_t super_base = (uint64_t)d * wm->scpl;
        uint64_t running = 0;
        for (uint64_t chk = 0; chk < cpl; chk++) {
            if ((chk & 63u) == 0u)
                wm->super_prefix1[super_base + (chk >> 6)] = running;
            uint16_t co = wm->chunk_ones[base_chk + chk];
            if ((uint64_t)co > chunk_bits(wm, chk)) {
                wm_close(wm);
                return TILEFILE_CORRUPT;
            }
            running += co;
        }
        if (running != n - wm->zeros[d]) {
            wm_close(wm);
            return TILEFILE_CORRUPT;
        }
    }

    /* When max_bucket < domain_max (2^wm_bits - 1), verify declared max_bucket is occupied and no
     * stored value exceeds max_bucket (guards the unfiltered shortcut and open_end() while keeping full-domain lazy).
     * The first count has what lies above in it, too: with nothing there it is exact. */
    SET_REMOTE(wm, remote);
    const uint64_t noted_before = remote_noted(); /* with something made up there is no verdict: the caller asks again */
    uint32_t domain_max = (UINT32_C(1) << hdr_wm_bits) - 1u;
    if (n > 0u && max_bucket < domain_max) {
        struct wm_cursor *vc = wm_cursor_new(wm);
        if (vc == NULL) {
            wm_close(wm);
            return TILEFILE_NO_MEMORY;
        }
        uint64_t at_max = 0u, above = 0u;
        int rc = wm_range_count(vc, 0u, n, max_bucket, max_bucket, &at_max);
        if (rc == 0)
            rc = wm_range_count(vc, 0u, n, max_bucket + 1u, domain_max, &above);
        enum wm_err we = wm_cursor_error(vc);
        int werr = wm_cursor_errno(vc);
        wm_cursor_free(vc);
        if (rc != 0 || ((at_max == 0u || above != 0u) && remote_noted() == noted_before)) {
            wm_close(wm);
            if (rc != 0 && we == WM_E_NOMEM)
                return TILEFILE_NO_MEMORY;
            if (rc != 0 && we == WM_E_IO) {
                errno = werr != 0 ? werr : EIO;
                return TILEFILE_OPEN_ERROR;
            }
            return TILEFILE_CORRUPT;
        }
    }

    *out = wm;
    return TILEFILE_OK;
}

void wm_close(struct wm_index *wm)
{
    if (wm == NULL)
        return;
    if (wm->cache != NULL)
        blkcache_purge(wm->cache, atomic_load_explicit(&wm->dataset_id, memory_order_acquire));
    free(wm->chunk_crcs);
    free(wm->chunk_ones);
    free(wm->super_prefix1);
    free(wm);
}

void wm_set_cache(struct wm_index *wm, struct blkcache *cache, uint64_t dataset_id)
{
    if (wm == NULL)
        return;
    wm->cache = cache;
    atomic_store_explicit(&wm->dataset_id, dataset_id, memory_order_release);
}

void wm_set_dataset_id(struct wm_index *wm, uint64_t dataset_id)
{
    if (wm == NULL)
        return;
    atomic_store_explicit(&wm->dataset_id, dataset_id, memory_order_release);
}

void wm_set_bypass_cache(struct wm_index *wm, int bypass)
{
    if (wm == NULL)
        return;
    atomic_store_explicit(&wm->bypass_cache, bypass ? 1 : 0, memory_order_release);
}

static uint64_t wm_mix64(uint64_t x)
{
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

static void wm_fp_u64(uint64_t *a, uint64_t *b, uint64_t v)
{
    *a = wm_mix64(*a ^ v);
    *b = wm_mix64(*b + v + UINT64_C(0x9e3779b97f4a7c15));
}

void wm_meta_fingerprint(const struct wm_index *wm, uint64_t *fp1, uint64_t *fp2)
{
    if (wm == NULL) {
        if (fp1 != NULL)
            *fp1 = 0u;
        if (fp2 != NULL)
            *fp2 = 0u;
        return;
    }
    uint64_t a = UINT64_C(0x517cc1b727220a95);
    uint64_t b = UINT64_C(0x9e3779b97f4a7c15);
    wm_fp_u64(&a, &b, wm->n);
    wm_fp_u64(&a, &b, (uint64_t)wm->params.t_epoch);
    wm_fp_u64(&a, &b, wm->params.t_step);
    wm_fp_u64(&a, &b, wm->params.wm_bits);
    wm_fp_u64(&a, &b, wm->params.max_bucket);
    for (uint32_t d = 0u; d < wm->params.wm_bits; d++)
        wm_fp_u64(&a, &b, wm->zeros[d]);
    size_t total = (size_t)wm->params.wm_bits * (size_t)wm->cpl;
    for (size_t i = 0u; i < total; i++) {
        uint64_t pair = ((uint64_t)wm->chunk_crcs[i] << 32) | (uint64_t)wm->chunk_ones[i];
        wm_fp_u64(&a, &b, pair);
    }
    if (fp1 != NULL)
        *fp1 = a;
    if (fp2 != NULL)
        *fp2 = b;
}

const struct wm_params *wm_get_params(const struct wm_index *wm)
{
    return wm != NULL ? &wm->params : NULL;
}

/* ============================================================================
 * Per-Query Heap Cursor & Pure-pread() Coalesced Query Engine
 * ============================================================================ */

#define WM_LEVEL_PIN_MIN_CACHE (8u * 1024u * 1024u)
#define WM_CURSOR_RETAIN_IV_CAP 65536u
#define WM_CURSOR_RETAIN_U_CAP 262144u
#define WM_CURSOR_RETAIN_ROOM (1024u * 1024u)

struct wm_cursor {
    const struct wm_index *wm;
    unsigned char *io; /* 64-byte aligned WM_IO_MAX bytes on heap */
#ifdef GPSTILES_WASM
    uint64_t made_up; /* bit i: the i-th chunk in io isn't here yet, and stands in for the file's */
#endif
    void *room; /* what wm_extract_many() works in */
    size_t room_bytes;
    /* Empty-dropping batched range-count scratch (active intervals per branch + deduped endpoints). */
    struct wm_interval *iv_a;
    struct wm_interval *iv_b;
    uint32_t *orig_a;
    uint32_t *orig_b;
    size_t iv_cap;
    size_t orig_cap;
    uint64_t *part_a;
    uint64_t *part_b;
    size_t part_cap;
    uint64_t *u_pos;
    uint64_t *u_r1;
    size_t u_cap;
    enum wm_err err;
    int sys_errno;
    uint64_t io_reads;
    uint64_t level_regressions;
    uint64_t multi_span_batches;
    uint64_t byte_cap_carries;
    int last_level;
    /* Per-request 2-slot-per-level pin cache (lo + hi dual-path branches, used only when cache >= 8 MiB);
     * tagged with (lvl_pin_cache, lvl_pin_ds_id) so reused cursors invalidate immediately on epoch rotation
     * or cache swap, and ALWAYS released in wm_cursor_release / wm_cursor_free. */
    const struct blkcache *lvl_pin_cache;
    uint64_t lvl_pin_ds_id;
    struct blkcache_entry *lvl_pin[WM_MAX_BITS][2];
    uint64_t lvl_pin_chk[WM_MAX_BITS][2];
    uint8_t lvl_pin_next[WM_MAX_BITS];
    int tls_pooled;
    int in_use;
    struct wm_work_budget *budget; /* optional borrowed work cap (NULL = unlimited) */
};

static void wm_cursor_unpin_all(struct wm_cursor *c)
{
    for (unsigned d = 0; d < WM_MAX_BITS; d++) {
        for (unsigned s = 0; s < 2u; s++) {
            if (c->lvl_pin[d][s] != NULL) {
                blkcache_release(c->lvl_pin[d][s]);
                c->lvl_pin[d][s] = NULL;
                c->lvl_pin_chk[d][s] = UINT64_MAX;
            }
        }
        c->lvl_pin_next[d] = 0u;
    }
    c->lvl_pin_cache = NULL;
    c->lvl_pin_ds_id = 0u;
}

static void wm_cursor_destroy(void *ptr)
{
    wm_cursor_free((struct wm_cursor *)ptr);
}

static int wm_ensure_io(struct wm_cursor *c)
{
    if (c->io != NULL)
        return 0;
    void *io_ptr = NULL;
    if (sys_posix_memalign(&io_ptr, 64u, WM_IO_MAX) != 0 || io_ptr == NULL) {
        tilefile_record_error("wm", "out of memory allocating aligned cursor buffer", 0, 0, ENOMEM);
        return -1;
    }
    c->io = io_ptr;
    return 0;
}

static struct wm_cursor *wm_cursor_alloc_internal(const struct wm_index *wm, int eager_io)
{
    if (wm == NULL)
        return NULL;
    struct wm_cursor *c = sys_calloc(1, sizeof *c);
    if (c == NULL) {
        tilefile_record_error("wm", "out of memory allocating cursor", 0, 0, ENOMEM);
        return NULL;
    }
    c->wm = wm;
    if (eager_io && wm_ensure_io(c) != 0) {
        free(c);
        return NULL;
    }
    c->last_level = -1;
    for (unsigned d = 0; d < WM_MAX_BITS; d++) {
        c->lvl_pin_chk[d][0] = UINT64_MAX;
        c->lvl_pin_chk[d][1] = UINT64_MAX;
    }
    return c;
}

struct wm_cursor *wm_cursor_new(const struct wm_index *wm)
{
    return wm_cursor_alloc_internal(wm, 1);
}

static void wm_cursor_free_batch_bufs(struct wm_cursor *c)
{
    free(c->iv_a);
    free(c->iv_b);
    free(c->orig_a);
    free(c->orig_b);
    free(c->part_a);
    free(c->part_b);
    free(c->u_pos);
    free(c->u_r1);
    c->iv_a = NULL;
    c->iv_b = NULL;
    c->orig_a = NULL;
    c->orig_b = NULL;
    c->part_a = NULL;
    c->part_b = NULL;
    c->u_pos = NULL;
    c->u_r1 = NULL;
    c->iv_cap = 0u;
    c->orig_cap = 0u;
    c->part_cap = 0u;
    c->u_cap = 0u;
}

void wm_cursor_free(struct wm_cursor *c)
{
    if (c == NULL)
        return;
    wm_cursor_unpin_all(c);
    free(c->io);
    free(c->room);
    wm_cursor_free_batch_bufs(c);
    free(c);
}

struct wm_cursor *wm_cursor_acquire(const struct wm_index *wm)
{
    if (wm == NULL)
        return NULL;
    int eager_io = wm_active_cache(wm) == NULL;
    struct wm_cursor *c = threadctx_scratch(THREADCTX_WM_CURSOR);
    if (c == NULL) {
        c = wm_cursor_alloc_internal(wm, eager_io);
        if (c != NULL && threadctx_keep(THREADCTX_WM_CURSOR, c, wm_cursor_destroy) == 0) {
            c->tls_pooled = 1;
            c->in_use = 1;
        }
        return c;
    }
    if (c->in_use)
        return wm_cursor_alloc_internal(wm, eager_io);
    c->wm = wm;
    c->err = WM_OK;
    c->sys_errno = 0;
    c->io_reads = 0u;
    c->level_regressions = 0u;
    c->multi_span_batches = 0u;
    c->byte_cap_carries = 0u;
    c->last_level = -1;
    c->budget = NULL;
    c->in_use = 1;
    return c;
}

void wm_cursor_release(struct wm_cursor *c)
{
    if (c == NULL)
        return;
    c->budget = NULL;
    wm_cursor_unpin_all(c);
    if (c->tls_pooled) {
        if (c->iv_cap > WM_CURSOR_RETAIN_IV_CAP || c->part_cap > WM_CURSOR_RETAIN_IV_CAP + 1u ||
            c->u_cap > WM_CURSOR_RETAIN_U_CAP)
            wm_cursor_free_batch_bufs(c);
        if (c->room_bytes > WM_CURSOR_RETAIN_ROOM) {
            free(c->room);
            c->room = NULL;
            c->room_bytes = 0u;
        }
        c->wm = NULL;
        c->in_use = 0;
        return;
    }
    wm_cursor_free(c);
}

void wm_cursor_set_budget(struct wm_cursor *c, struct wm_work_budget *budget)
{
    if (c != NULL)
        c->budget = budget;
}

enum wm_err wm_cursor_error(const struct wm_cursor *c)
{
    return c != NULL ? c->err : WM_E_ARG;
}

int wm_cursor_errno(const struct wm_cursor *c)
{
    return c != NULL ? c->sys_errno : 0;
}

int wm_cursor_is_aligned(const struct wm_cursor *c)
{
    return c != NULL && c->io != NULL && (((uintptr_t)c->io & 63u) == 0u);
}

void wm_cursor_reset_stats(struct wm_cursor *c)
{
    if (c == NULL)
        return;
    c->io_reads = 0u;
    c->level_regressions = 0u;
    c->multi_span_batches = 0u;
    c->byte_cap_carries = 0u;
    c->last_level = -1;
}

uint64_t wm_cursor_io_reads(const struct wm_cursor *c)
{
    return c != NULL ? c->io_reads : 0u;
}

uint64_t wm_cursor_level_regressions(const struct wm_cursor *c)
{
    return c != NULL ? c->level_regressions : 0u;
}

uint64_t wm_cursor_multi_span_batches(const struct wm_cursor *c)
{
    return c != NULL ? c->multi_span_batches : 0u;
}

uint64_t wm_cursor_byte_cap_carries(const struct wm_cursor *c)
{
    return c != NULL ? c->byte_cap_carries : 0u;
}

static void wm_set_err_at(struct wm_cursor *c, enum wm_err err, int sys_errno, const char *what,
                          uint64_t where, int has_where)
{
    if (c->err == WM_OK) {
        c->err = err;
        c->sys_errno = sys_errno;
        if (err == WM_E_LIMIT)
            return;
        const char *msg = what != NULL ? what
                        : err == WM_E_IO      ? "pread I/O error"
                        : err == WM_E_NOMEM   ? "out of memory"
                        : err == WM_E_CORRUPT ? "corrupt wavelet-matrix chunk"
                                              : "invalid wavelet-matrix argument";
        tilefile_record_error("wm", msg, where, has_where, sys_errno);
    }
}

static int wm_charge_positions(struct wm_cursor *c, uint64_t cost)
{
    if (c->budget == NULL)
        return 0;
    if (cost > c->budget->wm_positions_left) {
        wm_set_err_at(c, WM_E_LIMIT, 0, "WM position work budget exceeded", cost, 0);
        return -1;
    }
    c->budget->wm_positions_left -= cost;
    return 0;
}

static int wm_charge_payload(struct wm_cursor *c, uint64_t bytes)
{
    if (c->budget == NULL)
        return 0;
    if (bytes > c->budget->payload_bytes_left) {
        wm_set_err_at(c, WM_E_LIMIT, 0, "WM payload read budget exceeded", bytes, 0);
        return -1;
    }
    c->budget->payload_bytes_left -= bytes;
    return 0;
}

static void wm_set_err(struct wm_cursor *c, enum wm_err err, int sys_errno)
{
    wm_set_err_at(c, err, sys_errno, NULL, 0, 0);
}

static int ensure_iv_cap(struct wm_cursor *c, size_t need, int need_orig)
{
    if (need > c->iv_cap) {
        if (need > SIZE_MAX / sizeof(struct wm_interval)) {
            wm_set_err(c, WM_E_NOMEM, 0);
            return -1;
        }
        struct wm_interval *na = sys_malloc(need * sizeof *na);
        struct wm_interval *nb = sys_malloc(need * sizeof *nb);
        if (na == NULL || nb == NULL) {
            free(na);
            free(nb);
            wm_set_err(c, WM_E_NOMEM, 0);
            return -1;
        }
        free(c->iv_a);
        free(c->iv_b);
        c->iv_a = na;
        c->iv_b = nb;
        c->iv_cap = need;
    }
    if (need_orig && need > c->orig_cap) {
        if (need > SIZE_MAX / sizeof(uint32_t)) {
            wm_set_err(c, WM_E_NOMEM, 0);
            return -1;
        }
        uint32_t *oa = sys_malloc(need * sizeof *oa);
        uint32_t *ob = sys_malloc(need * sizeof *ob);
        if (oa == NULL || ob == NULL) {
            free(oa);
            free(ob);
            wm_set_err(c, WM_E_NOMEM, 0);
            return -1;
        }
        free(c->orig_a);
        free(c->orig_b);
        c->orig_a = oa;
        c->orig_b = ob;
        c->orig_cap = need;
    }
    return 0;
}

static int ensure_part_cap(struct wm_cursor *c, size_t k)
{
    if (k > SIZE_MAX - 1u || (k + 1u) > SIZE_MAX / sizeof(uint64_t)) {
        wm_set_err(c, WM_E_NOMEM, 0);
        return -1;
    }
    size_t need_p = k + 1u;
    if (need_p > c->part_cap) {
        uint64_t *pa = sys_malloc(need_p * sizeof *pa);
        uint64_t *pb = sys_malloc(need_p * sizeof *pb);
        if (pa == NULL || pb == NULL) {
            free(pa);
            free(pb);
            wm_set_err(c, WM_E_NOMEM, 0);
            return -1;
        }
        free(c->part_a);
        free(c->part_b);
        c->part_a = pa;
        c->part_b = pb;
        c->part_cap = need_p;
    }
    if (k > c->orig_cap) {
        if (k > SIZE_MAX / sizeof(uint32_t)) {
            wm_set_err(c, WM_E_NOMEM, 0);
            return -1;
        }
        uint32_t *oa = sys_malloc(k * sizeof *oa);
        uint32_t *ob = sys_malloc(k * sizeof *ob);
        if (oa == NULL || ob == NULL) {
            free(oa);
            free(ob);
            wm_set_err(c, WM_E_NOMEM, 0);
            return -1;
        }
        free(c->orig_a);
        free(c->orig_b);
        c->orig_a = oa;
        c->orig_b = ob;
        c->orig_cap = k;
    }
    return 0;
}

static int ensure_u_cap(struct wm_cursor *c, size_t need)
{
    if (need <= c->u_cap)
        return 0;
    if (need > SIZE_MAX / sizeof(uint64_t)) {
        wm_set_err(c, WM_E_NOMEM, 0);
        return -1;
    }
    uint64_t *np = sys_malloc(need * sizeof *np);
    uint64_t *nr = sys_malloc(need * sizeof *nr);
    if (np == NULL || nr == NULL) {
        free(np);
        free(nr);
        wm_set_err(c, WM_E_NOMEM, 0);
        return -1;
    }
    free(c->u_pos);
    free(c->u_r1);
    c->u_pos = np;
    c->u_r1 = nr;
    c->u_cap = need;
    return 0;
}

#ifdef GPSTILES_WASM
#define MADE_UP(c, raw) (((c)->made_up >> ((size_t)((raw) - (c)->io) / WM_CHUNK_BYTES)) & 1u)

/* Fills c->io with the chunks of level d from `chk` on. If the file lies on a server, each one is the file's if it is here, and
 * made up if not. In one run a chunk is always the same one, so whatever is counted fits together. */
static int wm_read_chunks(const struct wm_index *wm, struct wm_cursor *c, unsigned d, uint64_t chk, size_t bytes, uint64_t off,
                          enum wm_err *err, int *sys_err)
{
    c->made_up = 0u;
    if (wm->remote == NULL)
        return wm_read_src(wm, c->io, bytes, off, err, sys_err);
    for (size_t at = 0u; at < bytes; at += WM_CHUNK_BYTES, chk++) {
        const size_t len = bytes - at < WM_CHUNK_BYTES ? bytes - at : WM_CHUNK_BYTES;
        const int known = remote_chunk_known(wm, d, chk);
        if (!remote_have(wm->remote, wm->fd, off + at, len, 0) || !known) {
            if (remote_enough) {
                *err = WM_E_IO;
                *sys_err = EAGAIN;
                return -1;
            }
            remote_make_up(wm, d, chk, c->io + at, len);
            c->made_up |= UINT64_C(1) << (at / WM_CHUNK_BYTES);
        } else if (wm_read_src(wm, c->io + at, len, off + at, err, sys_err) != 0) {
            return -1;
        }
    }
    return 0;
}
#else
#define MADE_UP(c, raw) 0
#define wm_read_chunks(wm, c, d, chk, bytes, off, err, sys_err) wm_read_src(wm, (c)->io, bytes, off, err, sys_err)
#endif

/* Reads lines covering [want_lo, want_hi) of level d into 64B-aligned c->io, ALWAYS widening to
 * whole 64-line (4 KiB) chunks, ALWAYS verifying chunk CRC-32 on the freshly read bytes, and
 * ALWAYS verifying exact line-by-line prefix1 continuity against chunk_prefix1 + chunk_ones!
 * Sets *buf_lo_out to the first line index stored at c->io[0]. */
static int read_verified_lines(struct wm_cursor *c, unsigned d, uint64_t want_lo, uint64_t want_hi,
                               uint64_t *buf_lo_out)
{
    const struct wm_index *wm = c->wm;
    uint64_t chk_lo = want_lo / WM_CHUNK_LINES;
    uint64_t chk_hi = (want_hi - 1u) / WM_CHUNK_LINES; /* inclusive */
    uint64_t base_chk = (uint64_t)d * wm->cpl;

    uint64_t rd_lo = chk_lo * WM_CHUNK_LINES;
    uint64_t rd_end = (chk_hi + 1u) * WM_CHUNK_LINES;
    uint64_t rd_hi = rd_end < wm->lpl ? rd_end : wm->lpl;

    size_t bytes = (size_t)(rd_hi - rd_lo) * WM_LINE_BYTES;
    if (bytes > WM_IO_MAX) {
        wm_set_err_at(c, WM_E_CORRUPT, 0, "chunk read exceeds WM_IO_MAX", base_chk + chk_lo, 1);
        return -1;
    }
    if (wm_charge_payload(c, (uint64_t)bytes) != 0)
        return -1;
    if (wm_ensure_io(c) != 0) {
        wm_set_err(c, WM_E_NOMEM, ENOMEM);
        return -1;
    }
    enum wm_err read_err = WM_OK;
    int read_errno = 0;
    uint64_t rd_off = wm->lvl_off[d] + rd_lo * WM_LINE_BYTES;
    if (wm_read_chunks(wm, c, d, chk_lo, bytes, rd_off, &read_err, &read_errno) != 0) {
        wm_set_err_at(c, read_err, read_errno,
                      read_err == WM_E_IO ? "pread I/O error" : "truncated wavelet-matrix read", rd_off, 1);
        return -1;
    }
    c->io_reads++;
    tilefile_explain_inc_chunk_reads(1u);
    if (c->last_level >= 0 && (int)d < c->last_level)
        c->level_regressions++;
    c->last_level = (int)d;

    uint64_t running = chunk_prefix1(wm, d, chk_lo);
    for (uint64_t chk = chk_lo; chk <= chk_hi; chk++) {
        uint64_t gchk = base_chk + chk;
        uint64_t cl0 = chk * WM_CHUNK_LINES;
        uint64_t cl1 = cl0 + WM_CHUNK_LINES;
        if (cl1 > wm->lpl)
            cl1 = wm->lpl;
        size_t off = (size_t)(cl0 - rd_lo) * WM_LINE_BYTES;
        size_t clen = (size_t)(cl1 - cl0) * WM_LINE_BYTES;
        tilefile_explain_inc_bytes_crc((uint64_t)clen);
        if (!MADE_UP(c, c->io + off) && crc32_chunked(0u, c->io + off, clen) != wm->chunk_crcs[gchk]) {
            remote_wrong(wm->fd, rd_off + off, clen);
            wm_set_err_at(c, WM_E_CORRUPT, 0, "chunk CRC-32 mismatch", gchk, 1);
            return -1;
        }
        uint64_t chk_start = running;
        for (uint64_t ln = cl0; ln < cl1; ln++) {
            struct wm_line line;
            uint64_t pc = 0;
            const unsigned char *raw = c->io + (size_t)(ln - rd_lo) * WM_LINE_BYTES;
            if (decode_and_check_line_pc(wm, d, ln, raw, &line, &pc) != 0 || line.prefix1 != running) {
                wm_set_err_at(c, WM_E_CORRUPT, 0, "line prefix1 mismatch", ln, 1);
                return -1;
            }
            running += pc;
        }
        if (running - chk_start != wm->chunk_ones[gchk]) {
            wm_set_err_at(c, WM_E_CORRUPT, 0, "chunk popcount mismatch", gchk, 1);
            return -1;
        }
        if (chk + 1u == wm->cpl && running != wm->n - wm->zeros[d]) {
            wm_set_err_at(c, WM_E_CORRUPT, 0, "level total popcount mismatch", d, 1);
            return -1;
        }
    }

    *buf_lo_out = rd_lo;
    return 0;
}

/* Verifies CRC-32, decodes all lines of chunk `chk` (level `d`) into `dst`, and validates exact
 * line-by-line prefix1 continuity + chunk_ones + final level total popcount. */
static int wm_verify_chunk_into(struct wm_cursor *c, unsigned d, uint64_t chk, const unsigned char *raw_chunk,
                                struct wm_line *dst, uint64_t *running_io)
{
    const struct wm_index *wm = c->wm;
    uint64_t gchk = (uint64_t)d * wm->cpl + chk;
    uint64_t cl0 = chk * WM_CHUNK_LINES;
    uint64_t cl1 = cl0 + WM_CHUNK_LINES;
    if (cl1 > wm->lpl)
        cl1 = wm->lpl;
    size_t clen = (size_t)(cl1 - cl0) * WM_LINE_BYTES;
    tilefile_explain_inc_bytes_crc((uint64_t)clen);
    if (!MADE_UP(c, raw_chunk) && crc32_chunked(0u, raw_chunk, clen) != wm->chunk_crcs[gchk]) {
        remote_wrong(wm->fd, wm->lvl_off[d] + cl0 * WM_LINE_BYTES, clen);
        wm_set_err_at(c, WM_E_CORRUPT, 0, "chunk CRC-32 mismatch", gchk, 1);
        return -1;
    }
    uint64_t running = *running_io;
    uint64_t chk_start = running;
    for (uint64_t ln = cl0; ln < cl1; ln++) {
        uint64_t pc = 0;
        const unsigned char *raw = raw_chunk + (size_t)(ln - cl0) * WM_LINE_BYTES;
        if (decode_and_check_line_pc(wm, d, ln, raw, &dst[ln - cl0], &pc) != 0 || dst[ln - cl0].prefix1 != running) {
            wm_set_err_at(c, WM_E_CORRUPT, 0, "line prefix1 mismatch", ln, 1);
            return -1;
        }
        running += pc;
    }
    if (running - chk_start != wm->chunk_ones[gchk]) {
        wm_set_err_at(c, WM_E_CORRUPT, 0, "chunk popcount mismatch", gchk, 1);
        return -1;
    }
    if (chk + 1u == wm->cpl && running != wm->n - wm->zeros[d]) {
        wm_set_err_at(c, WM_E_CORRUPT, 0, "level total popcount mismatch", d, 1);
        return -1;
    }
    *running_io = running;
    return 0;
}

#ifndef GPSTILES_WASM
/* Fetches one verified decoded WM chunk from cache, or reads + verifies + admits it on miss.
 * Caller MUST call blkcache_release(*ent_out) when done. Requires wm->cache != NULL. */
static int wm_fetch_chunk_cached(struct wm_cursor *c, struct blkcache *cache, unsigned d, uint64_t chk,
                                 struct blkcache_entry **ent_out)
{
    const struct wm_index *wm = c->wm;
    struct blkcache_key key = wm_cache_key_id(atomic_load_explicit(&wm->dataset_id, memory_order_acquire), d, chk);
    struct blkcache_entry *ent = blkcache_get(cache, key);
    if (ent != NULL) {
        tilefile_explain_inc_cache_hits(1u);
        *ent_out = ent;
        return 0;
    }
    uint64_t cl0 = chk * WM_CHUNK_LINES;
    uint64_t cl1 = cl0 + WM_CHUNK_LINES;
    if (cl1 > wm->lpl)
        cl1 = wm->lpl;
    size_t nlines = (size_t)(cl1 - cl0);
    size_t clen = nlines * WM_LINE_BYTES;
    uint64_t rd_off = wm->lvl_off[d] + cl0 * WM_LINE_BYTES;
    if (wm_charge_payload(c, (uint64_t)clen) != 0)
        return -1;
    if (wm_ensure_io(c) != 0) {
        wm_set_err(c, WM_E_NOMEM, ENOMEM);
        return -1;
    }
    enum wm_err read_err = WM_OK;
    int read_errno = 0;
    if (wm_read_chunks(wm, c, d, chk, clen, rd_off, &read_err, &read_errno) != 0) {
        wm_set_err_at(c, read_err, read_errno,
                      read_err == WM_E_IO ? "pread I/O error" : "truncated wavelet-matrix read", rd_off, 1);
        return -1;
    }
    c->io_reads++;
    tilefile_explain_inc_chunk_reads(1u);
    if (c->last_level >= 0 && (int)d < c->last_level)
        c->level_regressions++;
    c->last_level = (int)d;

    ent = blkcache_alloc(nlines * sizeof(struct wm_line));
    if (ent == NULL) {
        wm_set_err(c, WM_E_NOMEM, ENOMEM);
        return -1;
    }
    uint64_t running = chunk_prefix1(wm, d, chk);
    if (wm_verify_chunk_into(c, d, chk, c->io, (struct wm_line *)blkcache_data_mut(ent), &running) != 0) {
        blkcache_release(ent);
        return -1;
    }
    int admitted = 0;
    *ent_out = blkcache_put(cache, key, ent, 1, &admitted);
    if (admitted)
        wm_fadvise_dontneed(wm, rd_off, clen);
    return 0;
}
#endif

struct wm_miss_span {
    uint64_t chk_lo;
    uint64_t chk_hi;
    uint64_t rd_lo;
    uint64_t rd_off;
    size_t bytes;
    size_t ep_start;
    size_t ep_end;
};

/* Builds one maximal coalesced missing-chunk run starting at known-missing endpoint `start`
 * (chunk `chk = pos[start] / chk_span`), stopping on WM_GAP_LINES, max_lines, or the first
 * level-pin / CLOCK cache hit (saved in *prefetched_io so we never double-probe or look past hits). */
static int wm_build_miss_run(struct wm_cursor *c, struct blkcache *cache, uint64_t snap_ds_id, unsigned d,
                             int use_lpin, const uint64_t *pos, size_t start, size_t m, uint64_t max_lines,
                             struct blkcache_entry **prefetched_io, uint64_t *prefetched_chk_io,
                             struct wm_miss_span *out, int *hit_fence_out)
{
    const struct wm_index *wm = c->wm;
    const uint64_t chk_span = (uint64_t)WM_CHUNK_LINES * WM_LINE_BITS;
    uint64_t chk = pos[start] / chk_span;
    uint64_t chk_hi_bit = (chk + 1u) * chk_span;
    *hit_fence_out = 0;

    size_t chunk_end = start + 1u;
    while (chunk_end < m) {
        uint64_t pj = pos[chunk_end];
        if (pj > wm->n || pj < pos[chunk_end - 1u]) {
            wm_set_err(c, WM_E_CORRUPT, 0);
            return -1;
        }
        if (pj >= chk_hi_bit)
            break;
        chunk_end++;
    }

    uint64_t chk_lo = chk;
    uint64_t chk_hi = chk;
    uint64_t batch_hi = (pos[chunk_end - 1u] / WM_LINE_BITS) + 1u;
    uint64_t aligned_lo = chk_lo * WM_CHUNK_LINES;
    size_t j = chunk_end;
    while (j < m) {
        if (pos[j] > wm->n || pos[j] < pos[j - 1u]) {
            wm_set_err(c, WM_E_CORRUPT, 0);
            return -1;
        }
        uint64_t ln = pos[j] / WM_LINE_BITS;
        uint64_t nchk = ln / WM_CHUNK_LINES;
        if (nchk > chk_hi && ln > batch_hi + WM_GAP_LINES)
            break;
        uint64_t cand_hi = ln >= batch_hi ? ln + 1u : batch_hi;
        uint64_t aligned_hi = ((cand_hi + WM_CHUNK_LINES - 1u) / WM_CHUNK_LINES) * WM_CHUNK_LINES;
        if (aligned_hi > wm->lpl)
            aligned_hi = wm->lpl;
        if (aligned_hi - aligned_lo > max_lines)
            break;
        if (nchk > chk_hi) {
            if (use_lpin &&
                ((c->lvl_pin[d][0] != NULL && c->lvl_pin_chk[d][0] == nchk) ||
                 (c->lvl_pin[d][1] != NULL && c->lvl_pin_chk[d][1] == nchk))) {
                *hit_fence_out = 1;
                break;
            }
            struct blkcache_entry *probe = blkcache_get(cache, wm_cache_key_id(snap_ds_id, d, nchk));
            if (probe != NULL) {
                blkcache_release(*prefetched_io);
                *prefetched_io = probe;
                *prefetched_chk_io = nchk;
                *hit_fence_out = 1;
                break;
            }
            chk_hi = nchk;
        }
        batch_hi = cand_hi;
        j++;
    }

    uint64_t rd_lo = chk_lo * WM_CHUNK_LINES;
    uint64_t rd_end = (chk_hi + 1u) * WM_CHUNK_LINES;
    uint64_t rd_hi = rd_end < wm->lpl ? rd_end : wm->lpl;
    uint64_t bytes64 = (rd_hi - rd_lo) * WM_LINE_BYTES;
    if (bytes64 == 0u || bytes64 > WM_IO_MAX) {
        wm_set_err_at(c, WM_E_CORRUPT, 0, "chunk read exceeds WM_IO_MAX", (uint64_t)d * wm->cpl + chk_lo, 1);
        return -1;
    }
    out->chk_lo = chk_lo;
    out->chk_hi = chk_hi;
    out->rd_lo = rd_lo;
    out->rd_off = wm->lvl_off[d] + rd_lo * WM_LINE_BYTES;
    out->bytes = (size_t)bytes64;
    out->ep_start = start;
    out->ep_end = j;
    return 0;
}

/* Computes rank1(level d, pos[i]) for a non-decreasing array pos[0..m) using the checked-data
 * CLOCK cache (when attached) with bounded ReadBatch readahead or coalesced bounded pread()s
 * (each <= WM_IO_MAX). Stores results into out_r1[0..m). Enforces strict per-line anti-underflow
 * checks and monotonic rank results. */
static int level_rank1_sorted(struct wm_cursor *c, unsigned d, const uint64_t *pos, size_t m, uint64_t *out_r1)
{
    const struct wm_index *wm = c->wm;
    const uint64_t max_lines = (WM_IO_MAX / WM_LINE_BYTES) - WM_CHUNK_LINES; /* leave headroom for chunk widening */
    uint64_t ones = wm->n - wm->zeros[d];
    uint64_t ranks_done = 0u;
    size_t i = 0;
    if (wm_charge_positions(c, (uint64_t)m) != 0)
        return -1;

restart_policy:;
    struct blkcache *cache = wm_active_cache(wm);
    if (cache != NULL) {
        const uint64_t chk_span = (uint64_t)WM_CHUNK_LINES * WM_LINE_BITS;
        uint64_t snap_ds_id = atomic_load_explicit(&wm->dataset_id, memory_order_acquire);
        int use_lpin = blkcache_capacity_bytes(cache) >= WM_LEVEL_PIN_MIN_CACHE;
        if (c->lvl_pin_cache != cache || c->lvl_pin_ds_id != snap_ds_id) {
            wm_cursor_unpin_all(c);
            c->lvl_pin_cache = cache;
            c->lvl_pin_ds_id = snap_ds_id;
        }
        struct blkcache_entry *prefetched = NULL;
        uint64_t prefetched_chk = UINT64_MAX;
        struct wm_miss_span carry = {0};
        int carry_valid = 0;
        int carry_hit_fence = 0;

        while (i < m) {
            if (atomic_load_explicit(&wm->dataset_id, memory_order_acquire) != snap_ds_id ||
                wm_active_cache(wm) != cache) {
                blkcache_release(prefetched);
                prefetched = NULL;
                prefetched_chk = UINT64_MAX;
                carry_valid = 0;
                wm_cursor_unpin_all(c);
                goto restart_policy;
            }
            if (pos[i] > wm->n || (i > 0u && pos[i] < pos[i - 1u])) {
                blkcache_release(prefetched);
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }

            struct wm_miss_span spans[RB_MAX];
            ReadBatch rb = {0};
            size_t win_origin = i;
            int hit_fence = 0;

            if (carry_valid) {
                spans[0] = carry;
                hit_fence = carry_hit_fence;
                carry_valid = 0;
                carry_hit_fence = 0;
            } else {
                uint64_t chk = pos[i] / chk_span;
                uint64_t chk_lo_bit = chk * chk_span;
                uint64_t chk_hi_bit = chk_lo_bit + chk_span;

                struct blkcache_entry *local_pin = NULL;
                if (use_lpin) {
                    if (c->lvl_pin[d][0] != NULL && c->lvl_pin_chk[d][0] == chk)
                        local_pin = c->lvl_pin[d][0];
                    else if (c->lvl_pin[d][1] != NULL && c->lvl_pin_chk[d][1] == chk)
                        local_pin = c->lvl_pin[d][1];
                }
                if (local_pin != NULL) {
                    tilefile_explain_inc_cache_hits(1u);
                    const struct wm_line *lines = (const struct wm_line *)blkcache_data(local_pin);
                    size_t chunk_end = i;
                    if (eval_chunk_ranks(lines, chk_lo_bit, chk_hi_bit, wm->n, ones, wm->zeros[d], pos, i, m, out_r1,
                                         &ranks_done, &chunk_end) != 0) {
                        blkcache_release(prefetched);
                        wm_set_err(c, WM_E_CORRUPT, 0);
                        return -1;
                    }
                    i = chunk_end;
                    continue;
                }

                struct blkcache_entry *ent = NULL;
                if (prefetched != NULL && prefetched_chk == chk) {
                    ent = prefetched;
                    prefetched = NULL;
                    prefetched_chk = UINT64_MAX;
                } else {
                    ent = blkcache_get(cache, wm_cache_key_id(snap_ds_id, d, chk));
                }
                if (ent != NULL) {
                    tilefile_explain_inc_cache_hits(1u);
                    const struct wm_line *lines = (const struct wm_line *)blkcache_data(ent);
                    size_t chunk_end = i;
                    if (eval_chunk_ranks(lines, chk_lo_bit, chk_hi_bit, wm->n, ones, wm->zeros[d], pos, i, m, out_r1,
                                         &ranks_done, &chunk_end) != 0) {
                        blkcache_release(ent);
                        blkcache_release(prefetched);
                        wm_set_err(c, WM_E_CORRUPT, 0);
                        return -1;
                    }
                    if (use_lpin) {
                        unsigned slot = c->lvl_pin_next[d] & 1u;
                        c->lvl_pin_next[d] ^= 1u;
                        blkcache_release(c->lvl_pin[d][slot]);
                        c->lvl_pin[d][slot] = ent;
                        c->lvl_pin_chk[d][slot] = chk;
                    } else {
                        blkcache_release(ent);
                    }
                    i = chunk_end;
                    continue;
                }

                if (wm_build_miss_run(c, cache, snap_ds_id, d, use_lpin, pos, i, m, max_lines, &prefetched,
                                      &prefetched_chk, &spans[0], &hit_fence) != 0) {
                    blkcache_release(prefetched);
                    return -1;
                }
            }

            if (
#if SIZE_MAX > UINT32_MAX
                spans[0].ep_end - win_origin > (size_t)UINT32_MAX ||
#endif
                rb_push(&rb, wm->file_size, WM_IO_MAX, spans[0].rd_off, spans[0].bytes,
                        (uint32_t)(spans[0].ep_end - win_origin)) != RB_OK) {
                blkcache_release(prefetched);
                wm_set_err_at(c, WM_E_CORRUPT, 0, "invalid wavelet-matrix read span", spans[0].rd_off, 1);
                return -1;
            }

            size_t cur = spans[0].ep_end;
            while (!hit_fence && cur < m && rb.n < RB_MAX && rb.used < WM_IO_MAX) {
                if (pos[cur] > wm->n || pos[cur] < pos[cur - 1u]) {
                    blkcache_release(prefetched);
                    wm_set_err(c, WM_E_CORRUPT, 0);
                    return -1;
                }
                uint64_t next_chk = pos[cur] / chk_span;
                if (use_lpin &&
                    ((c->lvl_pin[d][0] != NULL && c->lvl_pin_chk[d][0] == next_chk) ||
                     (c->lvl_pin[d][1] != NULL && c->lvl_pin_chk[d][1] == next_chk))) {
                    hit_fence = 1;
                    break;
                }
                struct blkcache_entry *probe = blkcache_get(cache, wm_cache_key_id(snap_ds_id, d, next_chk));
                if (probe != NULL) {
                    blkcache_release(prefetched);
                    prefetched = probe;
                    prefetched_chk = next_chk;
                    hit_fence = 1;
                    break;
                }
                struct wm_miss_span cand = {0};
                int cand_hit_fence = 0;
                if (wm_build_miss_run(c, cache, snap_ds_id, d, use_lpin, pos, cur, m, max_lines, &prefetched,
                                      &prefetched_chk, &cand, &cand_hit_fence) != 0) {
                    blkcache_release(prefetched);
                    return -1;
                }
#if SIZE_MAX > UINT32_MAX
                if (cand.ep_end - win_origin > (size_t)UINT32_MAX) {
                    carry = cand;
                    carry_valid = 1;
                    carry_hit_fence = cand_hit_fence;
                    break;
                }
#endif
                enum rb_rc prc = rb_push(&rb, wm->file_size, WM_IO_MAX, cand.rd_off, cand.bytes,
                                         (uint32_t)(cand.ep_end - win_origin));
                if (prc == RB_OK) {
                    spans[rb.n - 1u] = cand;
                    cur = cand.ep_end;
                    if (cand_hit_fence)
                        hit_fence = 1;
                } else if (prc == RB_FULL) {
                    carry = cand;
                    carry_valid = 1;
                    carry_hit_fence = cand_hit_fence;
                    c->byte_cap_carries++;
                    break;
                } else {
                    blkcache_release(prefetched);
                    wm_set_err_at(c, WM_E_CORRUPT, 0, "invalid wavelet-matrix read span", cand.rd_off, 1);
                    return -1;
                }
            }

            if (wm_charge_payload(c, (uint64_t)rb.used) != 0) {
                blkcache_release(prefetched);
                return -1;
            }
            if (wm_ensure_io(c) != 0) {
                blkcache_release(prefetched);
                wm_set_err(c, WM_E_NOMEM, ENOMEM);
                return -1;
            }
            if (rb.n >= 2u) {
                wm_fadvise_willneed(wm, &rb);
                c->multi_span_batches++;
            }

            for (uint32_t si = 0u; si < rb.n; si++) {
                const struct wm_miss_span *sp = &spans[si];
                const ReadSpan *rs = &rb.v[si];
                enum wm_err read_err = WM_OK;
                int read_errno = 0;
                if (wm_read_chunks(wm, c, d, sp->chk_lo, rs->len, rs->off, &read_err, &read_errno) != 0) {
                    blkcache_release(prefetched);
                    wm_set_err_at(c, read_err, read_errno,
                                  read_err == WM_E_IO ? "pread I/O error" : "truncated wavelet-matrix read", rs->off,
                                  1);
                    return -1;
                }
                c->io_reads++;
                tilefile_explain_inc_chunk_reads(1u);
                if (c->last_level >= 0 && (int)d < c->last_level)
                    c->level_regressions++;
                c->last_level = (int)d;

                uint64_t running = chunk_prefix1(wm, d, sp->chk_lo);
                uint64_t adv_off = 0u, adv_end = 0u;
                size_t k = sp->ep_start;
                for (uint64_t cidx = sp->chk_lo; cidx <= sp->chk_hi; cidx++) {
                    uint64_t cl0 = cidx * WM_CHUNK_LINES;
                    uint64_t cl1 = cl0 + WM_CHUNK_LINES;
                    if (cl1 > wm->lpl)
                        cl1 = wm->lpl;
                    size_t nlines = (size_t)(cl1 - cl0);
                    struct blkcache_entry *ce = blkcache_alloc(nlines * sizeof(struct wm_line));
                    if (ce == NULL) {
                        blkcache_release(prefetched);
                        wm_set_err(c, WM_E_NOMEM, ENOMEM);
                        return -1;
                    }
                    struct wm_line *lines = (struct wm_line *)blkcache_data_mut(ce);
                    const unsigned char *raw_chunk = c->io + (size_t)(cl0 - sp->rd_lo) * WM_LINE_BYTES;
                    if (wm_verify_chunk_into(c, d, cidx, raw_chunk, lines, &running) != 0) {
                        blkcache_release(ce);
                        blkcache_release(prefetched);
                        return -1;
                    }
                    if (k < sp->ep_end && (pos[k] / WM_LINE_BITS) < cl1) {
                        size_t k_end = k;
                        if (eval_chunk_ranks(lines, cl0 * WM_LINE_BITS, cl1 * WM_LINE_BITS, wm->n, ones, wm->zeros[d],
                                             pos, k, sp->ep_end, out_r1, &ranks_done, &k_end) != 0) {
                            blkcache_release(ce);
                            blkcache_release(prefetched);
                            wm_set_err(c, WM_E_CORRUPT, 0);
                            return -1;
                        }
                        k = k_end;
                    }
                    int admitted = 0;
                    if (!MADE_UP(c, raw_chunk) && wm_active_cache(wm) == cache &&
                        atomic_load_explicit(&wm->dataset_id, memory_order_acquire) == snap_ds_id) {
                        (void)blkcache_put(cache, wm_cache_key_id(snap_ds_id, d, cidx), ce, 0, &admitted);
                    } else {
                        blkcache_release(ce);
                    }
                    uint64_t c_off = wm->lvl_off[d] + cl0 * WM_LINE_BYTES;
                    uint64_t c_end = c_off + (uint64_t)nlines * WM_LINE_BYTES;
                    if (admitted) {
                        if (adv_end == c_off && adv_end > adv_off) {
                            adv_end = c_end;
                        } else {
                            if (adv_end > adv_off)
                                wm_fadvise_dontneed(wm, adv_off, (size_t)(adv_end - adv_off));
                            adv_off = c_off;
                            adv_end = c_end;
                        }
                    } else if (adv_end > adv_off) {
                        wm_fadvise_dontneed(wm, adv_off, (size_t)(adv_end - adv_off));
                        adv_off = 0u;
                        adv_end = 0u;
                    }
                }
                if (adv_end > adv_off)
                    wm_fadvise_dontneed(wm, adv_off, (size_t)(adv_end - adv_off));
            }
            i = win_origin + (size_t)rb.v[rb.n - 1u].end;
        }
        blkcache_release(prefetched);
        tilefile_explain_inc_ranks(ranks_done);
        return 0;
    }

    if (c->lvl_pin_cache != NULL)
        wm_cursor_unpin_all(c);
    uint64_t uncached_ranks = ranks_done;
    while (i < m) {
        if (pos[i] > wm->n || (i > 0u && pos[i] < pos[i - 1u])) {
            wm_set_err(c, WM_E_CORRUPT, 0);
            return -1;
        }
        uint64_t batch_lo = pos[i] / WM_LINE_BITS;
        uint64_t batch_hi = batch_lo + 1u;
        uint64_t aligned_lo = (batch_lo / WM_CHUNK_LINES) * WM_CHUNK_LINES;
        size_t j = i + 1u;
        while (j < m) {
            if (pos[j] > wm->n || pos[j] < pos[j - 1u]) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
            uint64_t ln = pos[j] / WM_LINE_BITS;
            uint64_t batch_chk_hi = (batch_hi - 1u) / WM_CHUNK_LINES;
            if (ln / WM_CHUNK_LINES > batch_chk_hi && ln > batch_hi + WM_GAP_LINES)
                break;
            uint64_t cand_hi = ln >= batch_hi ? ln + 1u : batch_hi;
            uint64_t aligned_hi = ((cand_hi + WM_CHUNK_LINES - 1u) / WM_CHUNK_LINES) * WM_CHUNK_LINES;
            if (aligned_hi > wm->lpl)
                aligned_hi = wm->lpl;
            if (aligned_hi - aligned_lo > max_lines)
                break;
            batch_hi = cand_hi;
            j++;
        }

        uint64_t buf_lo = 0;
        if (read_verified_lines(c, d, batch_lo, batch_hi, &buf_lo) != 0)
            return -1;

        uint64_t cached_ln = UINT64_MAX;
        struct wm_line line;
        for (size_t k = i; k < j; k++) {
            uint64_t p = pos[k];
            if (k > i && p == pos[k - 1u]) {
                out_r1[k] = out_r1[k - 1u];
                continue;
            }
            uint64_t ln = p / WM_LINE_BITS;
            unsigned off = (unsigned)(p - ln * WM_LINE_BITS);
            if (ln != cached_ln) {
                if (decode_and_check_line(wm, d, ln, c->io + (size_t)(ln - buf_lo) * WM_LINE_BYTES, &line) != 0) {
                    wm_set_err(c, WM_E_CORRUPT, 0);
                    return -1;
                }
                cached_ln = ln;
            }
            uint64_t r1 = rank1_in_line(&line, off);
            uncached_ranks++;
            if (r1 > p || r1 > ones || p - r1 > wm->zeros[d]) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
            if (k > 0u && r1 < out_r1[k - 1u]) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
            out_r1[k] = r1;
        }
        i = j;
    }
    tilefile_explain_inc_ranks(uncached_ranks);
    return 0;
}

/* Deepest level d in [0, wm_bits - 1] where bound has bit 1, or -1 if bound == 0.
 * Levels strictly below this index have bit == 0 and never modify counts. */
static int last_one_level(uint32_t bound, unsigned wm_bits)
{
    for (int d = (int)wm_bits - 1; d >= 0; d--) {
        if (((bound >> (wm_bits - 1u - (unsigned)d)) & 1u) != 0u)
            return d;
    }
    return -1;
}

/* Appends sorted non-empty intervals iv[0..n) into strictly increasing u_pos[*nu_io..),
 * deduplicating touching boundaries (including across a prior branch's trailing endpoint).
 * Sets *start_ui_out to the u_pos index of iv[0].a for O(1) rank replay. */
static void pack_branch_endpoints(const struct wm_interval *iv, size_t n, uint64_t *u_pos, size_t *nu_io,
                                  size_t *start_ui_out)
{
    size_t nu = *nu_io;
    if (nu > 0u && u_pos[nu - 1u] == iv[0].a) {
        *start_ui_out = nu - 1u;
    } else {
        *start_ui_out = nu;
        u_pos[nu++] = iv[0].a;
    }
    u_pos[nu++] = iv[0].b;
    uint64_t prev_b = iv[0].b;
    for (size_t i = 1u; i < n; i++) {
        uint64_t a = iv[i].a, b = iv[i].b;
        if (a != prev_b)
            u_pos[nu++] = a;
        u_pos[nu++] = b;
        prev_b = b;
    }
    *nu_io = nu;
}

/* Fused single-pass rank replay, count update (sign = +1 / -1 / 0), monotonicity verification,
 * empty-interval dropping (na == nb), and touching-interval coalescing (when orig == NULL). */
static int update_branch(struct wm_cursor *c, struct wm_interval *iv, uint32_t *orig, size_t n,
                         const uint64_t *u_r1, size_t start_ui, uint64_t z, unsigned bit, int sign,
                         int keep_next, uint64_t *counts, uint64_t *total_out, size_t *out_n)
{
    const uint64_t limit_n = c->wm->n;
    size_t ui = start_ui;
    size_t wn = 0u;
    uint64_t prev_b = 0u;
    uint64_t prev_mapped = 0u;
    for (size_t i = 0u; i < n; i++) {
        uint64_t a = iv[i].a, b = iv[i].b;
        uint64_t r1a;
        if (i == 0u) {
            r1a = u_r1[ui];
        } else {
            if (a != prev_b)
                ui++;
            r1a = u_r1[ui];
        }
        ui++;
        uint64_t r1b = u_r1[ui];
        prev_b = b;

        uint64_t r0a = a - r1a, r0b = b - r1b;
        if (r0b < r0a || r1b < r1a) {
            wm_set_err(c, WM_E_CORRUPT, 0);
            return -1;
        }
        uint64_t na, nb;
        if (bit == 1u) {
            if (sign != 0) {
                uint64_t add0 = r0b - r0a;
                if (counts != NULL) {
                    uint32_t idx = orig[i];
                    if (sign > 0) {
                        counts[idx] += add0;
                    } else {
                        if (add0 > counts[idx]) {
                            wm_set_err(c, WM_E_CORRUPT, 0);
                            return -1;
                        }
                        counts[idx] -= add0;
                    }
                } else {
                    if (sign > 0) {
                        *total_out += add0;
                    } else {
                        if (add0 > *total_out) {
                            wm_set_err(c, WM_E_CORRUPT, 0);
                            return -1;
                        }
                        *total_out -= add0;
                    }
                }
            }
            na = z + r1a;
            nb = z + r1b;
        } else {
            na = r0a;
            nb = r0b;
        }
        if (na > nb || nb > limit_n || (i > 0u && na < prev_mapped)) {
            wm_set_err(c, WM_E_CORRUPT, 0);
            return -1;
        }
        prev_mapped = nb;
        if (keep_next && na < nb) {
            if (orig == NULL && wn > 0u && iv[wn - 1u].b == na) {
                iv[wn - 1u].b = nb;
            } else {
                iv[wn] = (struct wm_interval){na, nb};
                if (orig != NULL)
                    orig[wn] = orig[i];
                wn++;
            }
        }
    }
    *out_n = wn;
    return 0;
}

/* Walks levels [start_d .. last_d] for a single bound `bound` on active intervals iv[0..n),
 * dropping collapsed intervals at every level and stopping at last_d (trailing-zero skip). */
static int bfs_one_branch(struct wm_cursor *c, struct wm_interval *iv, uint32_t *orig, size_t n,
                          uint32_t bound, unsigned start_d, unsigned last_d, int sign, uint64_t *counts,
                          uint64_t *total_out)
{
    const struct wm_index *wm = c->wm;
    for (unsigned d = start_d; d <= last_d && n > 0u; d++) {
        if (ensure_u_cap(c, 2u * n) != 0)
            return -1;
        size_t nu = 0u, ui = 0u;
        pack_branch_endpoints(iv, n, c->u_pos, &nu, &ui);
        if (level_rank1_sorted(c, d, c->u_pos, nu, c->u_r1) != 0)
            return -1;
        unsigned bit = (bound >> (wm->params.wm_bits - 1u - d)) & 1u;
        int keep = d < last_d;
        size_t next_n = 0u;
        if (update_branch(c, iv, orig, n, c->u_r1, ui, wm->zeros[d], bit, sign, keep, counts, total_out,
                          &next_n) != 0)
            return -1;
        n = next_n;
    }
    return 0;
}

/* No point is later than the last bucket (wm_open() has checked it). So a window up to there, "the last seven days", has no end,
 * and only its start has to be looked for. */
static uint32_t open_end(const struct wm_cursor *c, uint32_t hi)
{
    return c != NULL && c->wm != NULL && hi >= c->wm->params.max_bucket ? UINT32_MAX : hi;
}

static int wm_range_count_core(struct wm_cursor *c, const struct wm_interval *iv, size_t k, uint32_t lo,
                               uint32_t hi, uint64_t *counts, uint64_t *total_out)
{
    if (c != NULL) {
        c->err = WM_OK;
        c->sys_errno = 0;
    }
    if (c == NULL || (counts == NULL) == (total_out == NULL) || (k > 0u && iv == NULL)) {
        if (c != NULL)
            wm_set_err(c, WM_E_ARG, 0);
        return -1;
    }
    if (total_out != NULL)
        *total_out = 0u;
    if (k == 0u)
        return 0;
    const struct wm_index *wm = c->wm;
    for (size_t i = 0u; i < k; i++) {
        if (iv[i].a > iv[i].b || iv[i].b > wm->n || (i > 0u && iv[i].a < iv[i - 1u].b)) {
            wm_set_err(c, WM_E_ARG, 0);
            return -1;
        }
    }
    tilefile_explain_inc_intervals((uint64_t)k);

    uint32_t max_val = UINT32_C(1) << wm->params.wm_bits;
    if (lo > hi || lo >= max_val) {
        if (counts != NULL)
            memset(counts, 0, k * sizeof *counts);
        return 0;
    }
    uint32_t hi_excl = hi >= max_val - 1u ? max_val : hi + 1u;

    /* Fast path 1: full range [0, max_val) -> interval lengths directly. */
    if (lo == 0u && hi_excl == max_val) {
        if (counts != NULL) {
            for (size_t i = 0u; i < k; i++)
                counts[i] = iv[i].b - iv[i].a;
        } else {
            uint64_t sum = 0u;
            for (size_t i = 0u; i < k; i++)
                sum += iv[i].b - iv[i].a;
            *total_out = sum;
        }
        return 0;
    }

    if (counts != NULL) {
        if (k > UINT32_MAX) {
            wm_set_err(c, WM_E_NOMEM, 0);
            return -1;
        }
        memset(counts, 0, k * sizeof *counts);
    }

    if (ensure_iv_cap(c, k, counts != NULL) != 0)
        return -1;

    /* Load non-empty intervals into iv_b[0..nb), coalescing touching intervals in sum-only mode. */
    size_t nb = 0u;
    for (size_t i = 0u; i < k; i++) {
        uint64_t a = iv[i].a, b = iv[i].b;
        if (a == b)
            continue;
        if (counts == NULL && nb > 0u && c->iv_b[nb - 1u].b == a) {
            c->iv_b[nb - 1u].b = b;
        } else {
            c->iv_b[nb] = (struct wm_interval){a, b};
            if (counts != NULL)
                c->orig_b[nb] = (uint32_t)i;
            nb++;
        }
    }
    if (nb == 0u)
        return 0;

    uint32_t *ob = counts != NULL ? c->orig_b : NULL;
    uint32_t *oa = counts != NULL ? c->orig_a : NULL;

    /* Fast path 2: [0, hi_excl) -> single path less(hi_excl). */
    if (lo == 0u) {
        int last_hi = last_one_level(hi_excl, wm->params.wm_bits);
        if (last_hi < 0)
            return 0;
        return bfs_one_branch(c, c->iv_b, ob, nb, hi_excl, 0u, (unsigned)last_hi, +1, counts, total_out);
    }

    /* Fast path 3: [lo, max_val) -> (b - a) - less(lo). */
    if (hi_excl == max_val) {
        if (counts != NULL) {
            for (size_t i = 0u; i < nb; i++)
                counts[ob[i]] = c->iv_b[i].b - c->iv_b[i].a;
        } else {
            uint64_t sum = 0u;
            for (size_t i = 0u; i < nb; i++)
                sum += c->iv_b[i].b - c->iv_b[i].a;
            *total_out = sum;
        }
        int last_lo = last_one_level(lo, wm->params.wm_bits);
        if (last_lo < 0)
            return 0;
        return bfs_one_branch(c, c->iv_b, ob, nb, lo, 0u, (unsigned)last_lo, -1, counts, total_out);
    }

    /* General case: shared-prefix dual-path BFS (0 < lo < hi_excl < max_val). */
    uint32_t diff = lo ^ hi_excl;
    unsigned lcp = 0u;
    while (lcp < wm->params.wm_bits && ((diff >> (wm->params.wm_bits - 1u - lcp)) & 1u) == 0u)
        lcp++;
    int last_lo = last_one_level(lo, wm->params.wm_bits);
    int last_hi = last_one_level(hi_excl, wm->params.wm_bits);

    for (unsigned d = 0u; d < lcp && nb > 0u; d++) {
        if (ensure_u_cap(c, 2u * nb) != 0)
            return -1;
        size_t nu = 0u, ui = 0u;
        pack_branch_endpoints(c->iv_b, nb, c->u_pos, &nu, &ui);
        if (level_rank1_sorted(c, d, c->u_pos, nu, c->u_r1) != 0)
            return -1;
        unsigned bit = (lo >> (wm->params.wm_bits - 1u - d)) & 1u;
        size_t next_nb = 0u;
        if (update_branch(c, c->iv_b, ob, nb, c->u_r1, ui, wm->zeros[d], bit, 0, 1, counts, total_out,
                          &next_nb) != 0)
            return -1;
        nb = next_nb;
    }
    if (nb == 0u)
        return 0;

    /* Split level d = lcp: lo has bit 0, hi_excl has bit 1 -> ONE rank1 feeds both branches! */
    if (ensure_u_cap(c, 2u * nb) != 0)
        return -1;
    size_t split_nu = 0u, split_ui = 0u;
    pack_branch_endpoints(c->iv_b, nb, c->u_pos, &split_nu, &split_ui);
    if (level_rank1_sorted(c, lcp, c->u_pos, split_nu, c->u_r1) != 0)
        return -1;

    uint64_t z = wm->zeros[lcp];
    int want_a = last_lo > (int)lcp;
    int want_b = last_hi > (int)lcp;
    size_t na = 0u, new_nb = 0u;
    size_t ui = split_ui;
    uint64_t prev_b = 0u;
    uint64_t prev_r0 = 0u, prev_r1 = 0u;
    for (size_t i = 0u; i < nb; i++) {
        uint64_t a = c->iv_b[i].a, b = c->iv_b[i].b;
        uint64_t r1a;
        if (i == 0u) {
            r1a = c->u_r1[ui];
        } else {
            if (a != prev_b)
                ui++;
            r1a = c->u_r1[ui];
        }
        ui++;
        uint64_t r1b = c->u_r1[ui];
        prev_b = b;

        uint64_t r0a = a - r1a, r0b = b - r1b;
        if (r0b < r0a || r1b < r1a || r0b > z || z + r1b > wm->n ||
            (i > 0u && (r0a < prev_r0 || r1a < prev_r1))) {
            wm_set_err(c, WM_E_CORRUPT, 0);
            return -1;
        }
        prev_r0 = r0b;
        prev_r1 = r1b;

        uint64_t add0 = r0b - r0a;
        if (counts != NULL)
            counts[ob[i]] = add0;
        else
            *total_out += add0;

        if (want_a && r0a < r0b) {
            if (oa == NULL && na > 0u && c->iv_a[na - 1u].b == r0a) {
                c->iv_a[na - 1u].b = r0b;
            } else {
                c->iv_a[na] = (struct wm_interval){r0a, r0b};
                if (oa != NULL)
                    oa[na] = ob[i];
                na++;
            }
        }
        if (want_b && r1a < r1b) {
            uint64_t b0 = z + r1a, b1 = z + r1b;
            if (ob == NULL && new_nb > 0u && c->iv_b[new_nb - 1u].b == b0) {
                c->iv_b[new_nb - 1u].b = b1;
            } else {
                c->iv_b[new_nb] = (struct wm_interval){b0, b1};
                if (ob != NULL)
                    ob[new_nb] = ob[i];
                new_nb++;
            }
        }
    }
    nb = new_nb;

    int max_last = last_lo > last_hi ? last_lo : last_hi;
    for (unsigned d = lcp + 1u; (int)d <= max_last; d++) {
        if ((int)d > last_lo)
            na = 0u;
        if ((int)d > last_hi)
            nb = 0u;
        if (na == 0u && nb == 0u)
            break;

        if (ensure_u_cap(c, 2u * (na + nb)) != 0)
            return -1;
        size_t nu = 0u, ui_a = 0u, ui_b = 0u;
        if (na > 0u && nb > 0u) {
            int a_first = c->iv_a[na - 1u].b <= c->iv_b[0].a;
            if (!a_first && c->iv_b[nb - 1u].b > c->iv_a[0].a) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
            if (a_first) {
                pack_branch_endpoints(c->iv_a, na, c->u_pos, &nu, &ui_a);
                pack_branch_endpoints(c->iv_b, nb, c->u_pos, &nu, &ui_b);
            } else {
                pack_branch_endpoints(c->iv_b, nb, c->u_pos, &nu, &ui_b);
                pack_branch_endpoints(c->iv_a, na, c->u_pos, &nu, &ui_a);
            }
        } else if (na > 0u) {
            pack_branch_endpoints(c->iv_a, na, c->u_pos, &nu, &ui_a);
        } else {
            pack_branch_endpoints(c->iv_b, nb, c->u_pos, &nu, &ui_b);
        }

        if (level_rank1_sorted(c, d, c->u_pos, nu, c->u_r1) != 0)
            return -1;
        uint64_t zd = wm->zeros[d];

        /* Update upper-bound branch (+1) first, then lower-bound branch (-1) so underflow checks stay exact. */
        if (nb > 0u) {
            unsigned bit_b = (hi_excl >> (wm->params.wm_bits - 1u - d)) & 1u;
            size_t next_nb = 0u;
            if (update_branch(c, c->iv_b, ob, nb, c->u_r1, ui_b, zd, bit_b, +1, (int)d < last_hi, counts,
                              total_out, &next_nb) != 0)
                return -1;
            nb = next_nb;
        }
        if (na > 0u) {
            unsigned bit_a = (lo >> (wm->params.wm_bits - 1u - d)) & 1u;
            size_t next_na = 0u;
            if (update_branch(c, c->iv_a, oa, na, c->u_r1, ui_a, zd, bit_a, -1, (int)d < last_lo, counts,
                              total_out, &next_na) != 0)
                return -1;
            na = next_na;
        }
    }
    return 0;
}

#ifdef GPSTILES_WASM
#define LOOK_AHEAD 64u /* ends of intervals */

/* The few points of a small interval easily seem to be all in the other half if a chunk is made up. The count above ends there,
 * and would ask for one more level in each run. Where the ends of an interval lead to is known better, whether there is anything
 * between them or not: so some are followed down to the last level, along the path of `bound`. (The browser reader doesn't have
 * wm_select(), wm_access(), wm_range_positions() and wm_order_many(), which look at one place at a time.) */
static void look_ahead(struct wm_cursor *c, const struct wm_interval *iv, size_t k, uint64_t bound)
{
    const struct wm_index *wm = c->wm;
    if (wm->remote == NULL || bound == 0u || bound >> wm->params.wm_bits != 0u || ensure_u_cap(c, LOOK_AHEAD) != 0)
        return;
    const int last = last_one_level((uint32_t)bound, wm->params.wm_bits);
    const size_t step = (k - 1u) / (LOOK_AHEAD / 2u) + 1u;
    size_t n = 0u;
    for (size_t i = 0u; i < k; i += step) {
        const uint64_t ends[2] = {iv[i].a, iv[i].b};
        for (unsigned j = 0u; j < 2u; j++)
            if (n == 0u || ends[j] > c->u_pos[n - 1u])
                c->u_pos[n++] = ends[j];
    }
    for (unsigned d = 0u; (int)d <= last; d++) {
        if (level_rank1_sorted(c, d, c->u_pos, n, c->u_r1) != 0)
            return;
        const int one = (bound >> (wm->params.wm_bits - 1u - d)) & 1u;
        size_t m = 0u;
        for (size_t i = 0u; i < n; i++) {
            const uint64_t to = one ? wm->zeros[d] + c->u_r1[i] : c->u_pos[i] - c->u_r1[i];
            if (m == 0u || to > c->u_pos[m - 1u])
                c->u_pos[m++] = to;
        }
        n = m;
    }
}

#define LOOK_AHEAD_IF_LOST(c, iv, k, lo, hi)                                                                                    \
    do {                                                                                                                       \
        if (remote_missing != 0u && (c) != NULL && (k) != 0u && !remote_enough) {                                               \
            look_ahead(c, iv, k, lo);                                                                                           \
            look_ahead(c, iv, k, (uint64_t)(hi) + 1u);                                                                          \
        }                                                                                                                      \
    } while (0)
#else
#define LOOK_AHEAD_IF_LOST(c, iv, k, lo, hi) ((void)0)
#endif

int wm_range_count_many(struct wm_cursor *c, const struct wm_interval *iv, size_t k,
                        uint32_t lo, uint32_t hi, uint64_t *counts)
{
    hi = open_end(c, hi);
    const int rc = wm_range_count_core(c, iv, k, lo, hi, counts, NULL);
    LOOK_AHEAD_IF_LOST(c, iv, k, lo, hi);
    return rc;
}

int wm_range_count_total(struct wm_cursor *c, const struct wm_interval *iv, size_t k,
                         uint32_t lo, uint32_t hi, uint64_t *total_out)
{
    hi = open_end(c, hi);
    const int rc = wm_range_count_core(c, iv, k, lo, hi, NULL, total_out);
    LOOK_AHEAD_IF_LOST(c, iv, k, lo, hi);
    return rc;
}

#ifndef WM_HIST_NODE_CAP
#define WM_HIST_NODE_CAP 16384u
#endif

int wm_histogram_window(struct wm_cursor *c, const struct wm_interval *iv, size_t k, uint32_t depth, uint32_t first,
                        uint32_t n, uint64_t *counts)
{
    if (c != NULL) {
        c->err = WM_OK;
        c->sys_errno = 0;
    }
    if (c == NULL || c->wm == NULL || counts == NULL || (k > 0u && iv == NULL)) {
        if (c != NULL)
            wm_set_err(c, WM_E_ARG, 0);
        return -1;
    }

    const struct wm_index *wm = c->wm;
    const unsigned wm_bits = wm->params.wm_bits;
    if (depth == 0u || depth > wm_bits || n == 0u || n > 256u || first > (UINT32_C(1) << depth) - n) {
        wm_set_err(c, WM_E_ARG, 0);
        return -1;
    }

    uint64_t total_input = 0u;
    for (size_t i = 0u; i < k; i++) {
        if (iv[i].a > iv[i].b || iv[i].b > wm->n || (i > 0u && iv[i].a < iv[i - 1u].b)) {
            wm_set_err(c, WM_E_ARG, 0);
            return -1;
        }
        total_input += iv[i].b - iv[i].a;
    }
    if (k == 0u || total_input == 0u) {
        memset(counts, 0, n * sizeof *counts);
        return 0;
    }
    tilefile_explain_inc_intervals((uint64_t)k);

    uint64_t local_counts[256];
    memset(local_counts, 0, n * sizeof local_counts[0]);

    /* Points of one interval are in at most this many nodes of any level above the last: n prefixes have n/2 + 1 parents. */
    const size_t all_split = (size_t)1u << (depth - 1u), win_split = (size_t)n / 2u + 1u;
    const size_t max_split = all_split < win_split ? all_split : win_split;
    const size_t slice_cap = (size_t)WM_HIST_NODE_CAP > 0u ? (size_t)WM_HIST_NODE_CAP : 1u;

    size_t pos = 0u;
    while (pos < k) {
        while (pos < k && iv[pos].a == iv[pos].b)
            pos++;
        if (pos >= k)
            break;

        /* Pack a byte-bounded slice whose exact worst-case frontier at level depth-1 fits in need_nodes. */
        size_t s = pos;
        size_t need_nodes = 0u;
        while (pos < k) {
            uint64_t len = iv[pos].b - iv[pos].a;
            if (len == 0u) {
                pos++;
                continue;
            }
            size_t contrib = len < (uint64_t)max_split ? (size_t)len : max_split;
            if (need_nodes > 0u && need_nodes + contrib > slice_cap)
                break;
            need_nodes += contrib;
            pos++;
        }
        if (need_nodes == 0u)
            continue;

        if (ensure_iv_cap(c, 2u * need_nodes, 1) != 0 || ensure_u_cap(c, 2u * need_nodes) != 0)
            return -1;

        struct wm_interval *cur_iv = c->iv_a;
        uint32_t *cur_pref = c->orig_a;
        struct wm_interval *next_iv = c->iv_b;
        uint32_t *next_pref = c->orig_b;

        size_t cur_n = 0u;
        for (size_t i = s; i < pos; i++) {
            uint64_t a = iv[i].a, b = iv[i].b;
            if (a == b)
                continue;
            if (cur_n > 0u && cur_iv[cur_n - 1u].b == a) {
                cur_iv[cur_n - 1u].b = b;
            } else {
                cur_iv[cur_n] = (struct wm_interval){a, b};
                cur_pref[cur_n] = 0u;
                cur_n++;
            }
        }

        const uint64_t limit_n = wm->n;
        for (unsigned d = 0u; d < depth && cur_n > 0u; d++) {
            size_t nu = 0u, ui = 0u;
            pack_branch_endpoints(cur_iv, cur_n, c->u_pos, &nu, &ui);
            if (level_rank1_sorted(c, d, c->u_pos, nu, c->u_r1) != 0)
                return -1;

            const uint64_t z = wm->zeros[d];
            const int last = (d + 1u == depth);
            size_t n0 = 0u, n1 = 0u;
            struct wm_interval *iv0 = next_iv;
            struct wm_interval *iv1 = next_iv + need_nodes;
            uint32_t *pr0 = next_pref;
            uint32_t *pr1 = next_pref + need_nodes;
            uint64_t prev_b = 0u;

            for (size_t i = 0u; i < cur_n; i++) {
                uint64_t a = cur_iv[i].a, b = cur_iv[i].b;
                uint64_t r1a;
                if (i == 0u) {
                    r1a = c->u_r1[ui];
                } else {
                    if (a != prev_b)
                        ui++;
                    r1a = c->u_r1[ui];
                }
                ui++;
                uint64_t r1b = c->u_r1[ui];
                prev_b = b;

                uint64_t r0a = a - r1a, r0b = b - r1b;
                if (r0b < r0a || r1b < r1a || r0b > z || z + r1b > limit_n) {
                    wm_set_err(c, WM_E_CORRUPT, 0);
                    return -1;
                }
                uint64_t len0 = r0b - r0a;
                uint64_t len1 = r1b - r1a;
                uint32_t p = cur_pref[i];

                if (last) {
                    const uint32_t leaf0 = (p << 1) - first, leaf1 = leaf0 + 1u; /* before `first`: wraps to a large number */
                    if ((len0 > 0u && leaf0 >= n) || (len1 > 0u && leaf1 >= n)) {
                        tilefile_record_error("wm", "histogram point outside the file's first and last bucket", a, 1, 0);
                        wm_set_err(c, WM_E_CORRUPT, 0);
                        return -1;
                    }
                    if (len0 > 0u)
                        local_counts[leaf0] += len0;
                    if (len1 > 0u)
                        local_counts[leaf1] += len1;
                } else {
                    if (len0 > 0u) {
                        uint32_t np0 = (p << 1) | 0u;
                        if (n0 > 0u && r0a < iv0[n0 - 1u].b) {
                            wm_set_err(c, WM_E_CORRUPT, 0);
                            return -1;
                        }
                        if (n0 > 0u && pr0[n0 - 1u] == np0 && iv0[n0 - 1u].b == r0a) {
                            iv0[n0 - 1u].b = r0b;
                        } else {
                            if (n0 >= need_nodes) {
                                wm_set_err(c, WM_E_CORRUPT, 0);
                                return -1;
                            }
                            iv0[n0] = (struct wm_interval){r0a, r0b};
                            pr0[n0] = np0;
                            n0++;
                        }
                    }
                    if (len1 > 0u) {
                        uint64_t na1 = z + r1a, nb1 = z + r1b;
                        uint32_t np1 = (p << 1) | 1u;
                        if (n1 > 0u && na1 < iv1[n1 - 1u].b) {
                            wm_set_err(c, WM_E_CORRUPT, 0);
                            return -1;
                        }
                        if (n1 > 0u && pr1[n1 - 1u] == np1 && iv1[n1 - 1u].b == na1) {
                            iv1[n1 - 1u].b = nb1;
                        } else {
                            if (n1 >= need_nodes) {
                                wm_set_err(c, WM_E_CORRUPT, 0);
                                return -1;
                            }
                            iv1[n1] = (struct wm_interval){na1, nb1};
                            pr1[n1] = np1;
                            n1++;
                        }
                    }
                }
            }

            if (!last) {
                if (n0 + n1 > need_nodes) {
                    wm_set_err(c, WM_E_CORRUPT, 0);
                    return -1;
                }
                if (n1 > 0u) {
                    memmove(next_iv + n0, iv1, n1 * sizeof *next_iv);
                    memmove(next_pref + n0, pr1, n1 * sizeof *next_pref);
                }
                struct wm_interval *tmp_iv = cur_iv;
                cur_iv = next_iv;
                next_iv = tmp_iv;
                uint32_t *tmp_pr = cur_pref;
                cur_pref = next_pref;
                next_pref = tmp_pr;
                cur_n = n0 + n1;
            }
        }
    }

    uint64_t sum = 0u;
    for (size_t i = 0u; i < n; i++)
        sum += local_counts[i];
    if (sum != total_input) {
        wm_set_err(c, WM_E_CORRUPT, 0);
        return -1;
    }
    memcpy(counts, local_counts, n * sizeof *counts);
    return 0;
}

#ifndef GPSTILES_WASM
/* A node of the index with questions in it: ask[lo..hi). Its points come after `base` others in the order of time. */
struct order_node {
    uint64_t base, zeros;
    uint32_t lo, hi;
    uint32_t child[2]; /* its children's places among the nodes of the next level, or NO_NODE */
};
#define NO_NODE UINT32_MAX
#define WM_ORDER_CAP 65536u /* intervals of one level: with more, a part is asked at a time */

/* Gives a child its questions ask[lo..hi). At the last level, or if what is left of a bucket number is zero, they are
 * answered: a bucket is written, a rank is added to ask[].rank. Returns the child's place among the *n nodes of its level, or
 * NO_NODE if no question is left for it. */
static uint32_t order_child(struct wm_order *ask, uint32_t lo, uint32_t hi, uint64_t base, uint32_t bit, unsigned bits_left,
                            int by_rank, struct order_node *level, uint32_t *n)
{
    if (by_rank) {
        for (uint32_t i = lo; i < hi; i++)
            ask[i].bucket = ask[i].bucket << 1 | bit;
        if (bits_left == 0u)
            return NO_NODE;
    } else {
        while (lo < hi && (ask[lo].bucket & ((UINT32_C(1) << bits_left) - 1u)) == 0u)
            ask[lo++].rank += base;
    }
    if (lo == hi)
        return NO_NODE;
    level[*n] = (struct order_node){.base = base, .lo = lo, .hi = hi};
    return (*n)++;
}

/* The walk for questions that fit in one go. `iv` has k > 0 intervals, `points` in all; nodes has room for 2 * m. */
static int order_walk(struct wm_cursor *c, const struct wm_interval *iv, size_t k, uint64_t points, struct wm_order *ask,
                      uint32_t m, int by_rank, struct order_node *nodes)
{
    const struct wm_index *wm = c->wm;
    const unsigned bits = wm->params.wm_bits;
    size_t cap = k * m; /* an interval goes on in at most one node for each question, and no interval is empty */
    if ((uint64_t)cap > points)
        cap = (size_t)points;
    if (ensure_iv_cap(c, cap, 1) != 0 || ensure_u_cap(c, 2u * cap) != 0)
        return -1;
    struct wm_interval *cur = c->iv_a, *next = c->iv_b;
    uint32_t *cur_node = c->orig_a, *next_node = c->orig_b;
    struct order_node *level = nodes, *below = nodes + m;
    uint32_t level_n = 0u;
    size_t n = 0u;
    if (order_child(ask, 0u, m, 0u, 0u, bits, by_rank, level, &level_n) == NO_NODE)
        return 0;
    for (size_t i = 0u; i < k; i++) {
        if (iv[i].a == iv[i].b)
            continue;
        if (n > 0u && cur[n - 1u].b == iv[i].a) {
            cur[n - 1u].b = iv[i].b;
        } else {
            cur[n] = iv[i];
            cur_node[n++] = 0u;
        }
    }

    for (unsigned d = 0u; d < bits && n > 0u; d++) {
        size_t nu = 0u, ui = 0u;
        pack_branch_endpoints(cur, n, c->u_pos, &nu, &ui);
        if (level_rank1_sorted(c, d, c->u_pos, nu, c->u_r1) != 0)
            return -1;

        /* How many points of each node have a 0 here: they come first in the order of time. */
        const uint64_t z = wm->zeros[d];
        size_t u = 0u;
        for (size_t i = 0u; i < n; i++, u++) {
            if (i > 0u && cur[i].a == cur[i - 1u].b)
                u--;
            uint64_t a1 = c->u_r1[u], b1 = c->u_r1[++u];
            if (b1 < a1 || cur[i].b - b1 < cur[i].a - a1 || cur[i].b - b1 > z || z + b1 > wm->n) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
            level[cur_node[i]].zeros += (cur[i].b - b1) - (cur[i].a - a1);
        }

        /* Questions about those points go to the child for 0, the others to the one for 1. In the index all children for 0
         * come before all for 1, each kind in the order of its parents. */
        const unsigned left = bits - 1u - d;
        uint32_t below_n = 0u;
        for (uint32_t i = 0u; i < level_n; i++) {
            struct order_node *q = &level[i];
            uint32_t mid = q->lo;
            while (mid < q->hi && (by_rank ? ask[mid].rank - q->base < q->zeros : (ask[mid].bucket >> left & 1u) == 0u))
                mid++;
            q->child[1] = mid; /* for the second loop */
            q->child[0] = order_child(ask, q->lo, mid, q->base, 0u, left, by_rank, below, &below_n);
        }
        for (uint32_t i = 0u; i < level_n; i++) {
            struct order_node *q = &level[i];
            q->child[1] = order_child(ask, q->child[1], q->hi, q->base + q->zeros, 1u, left, by_rank, below, &below_n);
        }

        size_t next_n = 0u;
        for (uint32_t bit = 0u; bit < 2u && below_n > 0u; bit++) {
            u = 0u;
            for (size_t i = 0u; i < n; i++, u++) {
                if (i > 0u && cur[i].a == cur[i - 1u].b)
                    u--;
                uint64_t a1 = c->u_r1[u], b1 = c->u_r1[++u];
                uint64_t a = bit ? z + a1 : cur[i].a - a1, b = bit ? z + b1 : cur[i].b - b1;
                uint32_t to = level[cur_node[i]].child[bit];
                if (to == NO_NODE || a == b)
                    continue;
                if (next_n > 0u && next_node[next_n - 1u] == to && next[next_n - 1u].b == a) {
                    next[next_n - 1u].b = b;
                } else {
                    if (next_n == cap || (next_n > 0u && a < next[next_n - 1u].b)) {
                        wm_set_err(c, WM_E_CORRUPT, 0);
                        return -1;
                    }
                    next[next_n] = (struct wm_interval){a, b};
                    next_node[next_n++] = to;
                }
            }
        }
        struct wm_interval *t_iv = cur;
        cur = next;
        next = t_iv;
        uint32_t *t_node = cur_node;
        cur_node = next_node;
        next_node = t_node;
        struct order_node *t_level = level;
        level = below;
        below = t_level;
        n = next_n;
        level_n = below_n;
    }
    /* Without points left in a node, its questions about bucket numbers have their answer. */
    for (uint32_t i = 0u; i < level_n; i++) {
        for (uint32_t q = level[i].lo; q < level[i].hi; q++)
            ask[q].rank += level[i].base;
    }
    return 0;
}

/* Answers questions about ranks from the bucket of every point. */
static int order_by_reading(struct wm_cursor *c, const struct wm_interval *iv, size_t k, struct wm_order *ask, size_t m)
{
    const uint32_t buckets = UINT32_C(1) << c->wm->params.wm_bits;
    uint64_t *n = sys_calloc(buckets, sizeof *n);
    uint16_t *b = sys_malloc(WM_EXTRACT_LIMIT * sizeof *b);
    int rc = n == NULL || b == NULL ? -1 : 0;
    if (rc != 0)
        wm_set_err(c, WM_E_NOMEM, 0);
    uint64_t done = 0u; /* points of iv[i], if it is too long to be read at once */
    size_t i = 0u;
    while (rc == 0 && i < k) { /* as many intervals as fit, or a part of one */
        uint64_t points = 0u;
        size_t end = i;
        for (; done == 0u && end < k && iv[end].b - iv[end].a <= WM_EXTRACT_LIMIT - points; end++)
            points += iv[end].b - iv[end].a;
        if (end > i) {
            rc = wm_extract_many(c, iv + i, end - i, 0u, UINT32_MAX, 1, b);
            i = end;
        } else {
            const uint64_t at = iv[i].a + done, left = iv[i].b - at;
            points = left < WM_EXTRACT_LIMIT ? left : WM_EXTRACT_LIMIT;
            rc = wm_extract(c, at, at + points, b);
            done = points == left ? 0u : done + points;
            i += points == left;
        }
        for (uint64_t p = 0u; rc == 0 && p < points; p++)
            n[b[p]]++;
    }
    uint64_t before = 0u;
    i = 0u;
    for (uint32_t t = 0u; rc == 0 && t < buckets; t++) {
        before += n[t];
        while (i < m && ask[i].rank < before)
            ask[i++].bucket = t;
    }
    free(b);
    free(n);
    return rc;
}

int wm_order_many(struct wm_cursor *c, const struct wm_interval *iv, size_t k, struct wm_order *ask, size_t m, int by_rank)
{
    if (c == NULL)
        return -1;
    c->err = WM_OK;
    c->sys_errno = 0;
    uint64_t points = 0u;
    int bad = c->wm == NULL || (k > 0u && iv == NULL) || (m > 0u && ask == NULL) || m > WM_ORDER_CAP;
    for (size_t i = 0u; !bad && i < k; i++) {
        bad = iv[i].a > iv[i].b || iv[i].b > c->wm->n || (i > 0u && iv[i].a < iv[i - 1u].b);
        points += iv[i].b - iv[i].a;
    }
    for (size_t i = 0u; !bad && i < m; i++) {
        bad = by_rank ? ask[i].rank >= points || (i > 0u && ask[i].rank < ask[i - 1u].rank)
                      : ask[i].bucket > UINT32_C(1) << c->wm->params.wm_bits || (i > 0u && ask[i].bucket < ask[i - 1u].bucket);
    }
    if (bad) {
        wm_set_err(c, WM_E_ARG, 0);
        return -1;
    }
    tilefile_explain_inc_intervals((uint64_t)k);
    for (size_t i = m; !by_rank && i > 0u && ask[i - 1u].bucket >> c->wm->params.wm_bits != 0u; m = --i)
        ask[i - 1u].rank = points; /* above every bucket */
    for (size_t i = 0u; i < m; i++) {
        if (by_rank)
            ask[i].bucket = 0u;
        else
            ask[i].rank = 0u;
    }
    if (m == 0u || points == 0u)
        return 0;
    /* If all questions about all intervals don't fit in one walk: ranks need all intervals, so a few questions are asked at a
     * time; or, with many more of them than points in an interval, every point is looked at, which is faster then (measured). */
    size_t step = m;
    if (by_rank && points > WM_ORDER_CAP && k > WM_ORDER_CAP / m) {
        if (points / k < m / 8u)
            return order_by_reading(c, iv, k, ask, m);
        step = k < WM_ORDER_CAP ? WM_ORDER_CAP / k : 1u;
    }
    struct order_node *nodes = sys_malloc(2u * step * sizeof *nodes);
    if (nodes == NULL) {
        wm_set_err(c, WM_E_NOMEM, 0);
        return -1;
    }
    int rc = 0;
    for (size_t at = 0u; by_rank && at < m && rc == 0; at += step)
        rc = order_walk(c, iv, k, points, ask + at, (uint32_t)(m - at < step ? m - at : step), 1, nodes);
    /* The points below a bucket add up: all questions are asked of a few intervals at a time, and share the upper levels. */
    for (size_t i = 0u, end = 0u; !by_rank && i < k && rc == 0; i = end) {
        uint64_t n = 0u;
        do
            n += iv[end].b - iv[end].a;
        while (++end < k && ((end + 1u - i) * m <= WM_ORDER_CAP || n + (iv[end].b - iv[end].a) <= WM_ORDER_CAP));
        rc = order_walk(c, iv + i, end - i, n, ask, (uint32_t)m, 0, nodes);
    }
    free(nodes);
    return rc;
}
#endif /* !GPSTILES_WASM */

/* Fused single-pass update & branchless compaction for a contiguous partition pos[0..n] (n + 1
 * strictly increasing endpoints). Hoists bit/sign/keep_next outside the inner loop and uses
 * branchless wn += (nb > prev_m) to eliminate 50/50 survival mispredictions as slices collapse. */
static int update_partition(struct wm_cursor *c, uint64_t *restrict pos, uint32_t *restrict orig, size_t n,
                            const uint64_t *restrict r1, uint64_t z, unsigned bit, int sign,
                            int keep_next, uint64_t *restrict counts, uint64_t *restrict sum_io, size_t *out_n)
{
    const uint64_t limit_n = c->wm->n;
    uint64_t a = pos[0], r1a = r1[0];
    uint64_t r0a = a - r1a;
    size_t wn = 0u;

    if (bit == 0u) {
        if (r0a > limit_n) {
            wm_set_err(c, WM_E_CORRUPT, 0);
            return -1;
        }
        for (size_t i = 0u; i < n; i++) {
            uint64_t b = pos[i + 1u];
            uint64_t r1b = r1[i + 1u];
            uint64_t r0b = b - r1b;
            if ((r0b < r0a) | (r1b < r1a) | (r0b > limit_n)) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
            if (keep_next) {
                pos[wn] = r0a;
                orig[wn] = orig[i];
                wn += (size_t)(r0b > r0a);
            }
            r1a = r1b;
            r0a = r0b;
        }
        if (keep_next && wn > 0u)
            pos[wn] = r0a;
        *out_n = wn;
        return 0;
    }

    uint64_t prev_m = z + r1a;
    if (prev_m > limit_n) {
        wm_set_err(c, WM_E_CORRUPT, 0);
        return -1;
    }
    if (sign == 0) {
        for (size_t i = 0u; i < n; i++) {
            uint64_t b = pos[i + 1u];
            uint64_t r1b = r1[i + 1u];
            uint64_t r0b = b - r1b;
            uint64_t nb = z + r1b;
            if ((r0b < r0a) | (r1b < r1a) | (nb > limit_n)) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
            if (keep_next) {
                pos[wn] = prev_m;
                orig[wn] = orig[i];
                wn += (size_t)(nb > prev_m);
            }
            prev_m = nb;
            r1a = r1b;
            r0a = r0b;
        }
    } else if (sign > 0) {
        uint64_t acc = *sum_io;
        if (keep_next) {
            for (size_t i = 0u; i < n; i++) {
                uint64_t b = pos[i + 1u];
                uint64_t r1b = r1[i + 1u];
                uint64_t r0b = b - r1b;
                uint64_t nb = z + r1b;
                if ((r0b < r0a) | (r1b < r1a) | (nb > limit_n)) {
                    wm_set_err(c, WM_E_CORRUPT, 0);
                    return -1;
                }
                uint64_t add0 = r0b - r0a;
                uint32_t idx = orig[i];
                counts[idx] += add0;
                acc += add0;
                pos[wn] = prev_m;
                orig[wn] = idx;
                wn += (size_t)(nb > prev_m);
                prev_m = nb;
                r1a = r1b;
                r0a = r0b;
            }
        } else {
            for (size_t i = 0u; i < n; i++) {
                uint64_t b = pos[i + 1u];
                uint64_t r1b = r1[i + 1u];
                uint64_t r0b = b - r1b;
                if ((r0b < r0a) | (r1b < r1a) | (z + r1b > limit_n)) {
                    wm_set_err(c, WM_E_CORRUPT, 0);
                    return -1;
                }
                uint64_t add0 = r0b - r0a;
                counts[orig[i]] += add0;
                acc += add0;
                r1a = r1b;
                r0a = r0b;
            }
        }
        *sum_io = acc;
    } else {
        uint64_t acc = *sum_io;
        if (keep_next) {
            for (size_t i = 0u; i < n; i++) {
                uint64_t b = pos[i + 1u];
                uint64_t r1b = r1[i + 1u];
                uint64_t r0b = b - r1b;
                uint64_t nb = z + r1b;
                if ((r0b < r0a) | (r1b < r1a) | (nb > limit_n)) {
                    wm_set_err(c, WM_E_CORRUPT, 0);
                    return -1;
                }
                uint64_t add0 = r0b - r0a;
                uint32_t idx = orig[i];
                if (add0 > counts[idx] || add0 > acc) {
                    wm_set_err(c, WM_E_CORRUPT, 0);
                    return -1;
                }
                counts[idx] -= add0;
                acc -= add0;
                pos[wn] = prev_m;
                orig[wn] = idx;
                wn += (size_t)(nb > prev_m);
                prev_m = nb;
                r1a = r1b;
                r0a = r0b;
            }
        } else {
            for (size_t i = 0u; i < n; i++) {
                uint64_t b = pos[i + 1u];
                uint64_t r1b = r1[i + 1u];
                uint64_t r0b = b - r1b;
                if ((r0b < r0a) | (r1b < r1a) | (z + r1b > limit_n)) {
                    wm_set_err(c, WM_E_CORRUPT, 0);
                    return -1;
                }
                uint64_t add0 = r0b - r0a;
                uint32_t idx = orig[i];
                if (add0 > counts[idx] || add0 > acc) {
                    wm_set_err(c, WM_E_CORRUPT, 0);
                    return -1;
                }
                counts[idx] -= add0;
                acc -= add0;
                r1a = r1b;
                r0a = r0b;
            }
        }
        *sum_io = acc;
    }
    if (keep_next && wn > 0u)
        pos[wn] = prev_m;
    *out_n = wn;
    return 0;
}

static int bfs_one_partition(struct wm_cursor *c, uint64_t *pos, uint32_t *orig, size_t n,
                             uint32_t bound, unsigned start_d, unsigned last_d, int sign,
                             uint64_t *counts, uint64_t *sum_io)
{
    const struct wm_index *wm = c->wm;
    for (unsigned d = start_d; d <= last_d && n > 0u; d++) {
        if (ensure_u_cap(c, n + 1u) != 0)
            return -1;
        if (level_rank1_sorted(c, d, pos, n + 1u, c->u_r1) != 0)
            return -1;
        unsigned bit = (bound >> (wm->params.wm_bits - 1u - d)) & 1u;
        size_t next_n = 0u;
        if (update_partition(c, pos, orig, n, c->u_r1, wm->zeros[d], bit, sign, d < last_d, counts, sum_io,
                             &next_n) != 0)
            return -1;
        n = next_n;
    }
    return 0;
}

int wm_range_count_partition(struct wm_cursor *c, const uint64_t *pts, size_t k,
                             uint32_t lo, uint32_t hi, uint64_t *counts, uint64_t *sum_out)
{
    if (sum_out != NULL)
        *sum_out = 0u;
    if (c != NULL) {
        c->err = WM_OK;
        c->sys_errno = 0;
    }
    if (c == NULL || counts == NULL || (k > 0u && pts == NULL)) {
        if (c != NULL)
            wm_set_err(c, WM_E_ARG, 0);
        return -1;
    }
    if (k == 0u)
        return 0;
    const struct wm_index *wm = c->wm;
    if (pts[0] > wm->n) {
        wm_set_err(c, WM_E_ARG, 0);
        return -1;
    }
    tilefile_explain_inc_intervals((uint64_t)k);

    uint32_t max_val = UINT32_C(1) << wm->params.wm_bits;
    if (lo > hi || lo >= max_val) {
        for (size_t i = 0u; i < k; i++) {
            if (pts[i + 1u] < pts[i] || pts[i + 1u] > wm->n) {
                wm_set_err(c, WM_E_ARG, 0);
                return -1;
            }
        }
        memset(counts, 0, k * sizeof *counts);
        return 0;
    }
    uint32_t hi_excl = hi >= max_val - 1u ? max_val : hi + 1u;

    if (lo == 0u && hi_excl == max_val) {
        uint64_t acc = 0u;
        for (size_t i = 0u; i < k; i++) {
            if (pts[i + 1u] < pts[i] || pts[i + 1u] > wm->n) {
                wm_set_err(c, WM_E_ARG, 0);
                return -1;
            }
            uint64_t len = pts[i + 1u] - pts[i];
            counts[i] = len;
            acc += len;
        }
        if (sum_out != NULL)
            *sum_out = acc;
        return 0;
    }
    if (k > UINT32_MAX) {
        wm_set_err(c, WM_E_NOMEM, 0);
        return -1;
    }
    if (ensure_part_cap(c, k) != 0)
        return -1;

    /* Validate monotonicity and compact any empty pts[i] == pts[i + 1] in a single pass. */
    size_t nb = 0u;
    uint64_t prev_p = pts[0];
    for (size_t i = 0u; i < k; i++) {
        uint64_t nxt = pts[i + 1u];
        if (nxt < prev_p || nxt > wm->n) {
            wm_set_err(c, WM_E_ARG, 0);
            return -1;
        }
        if (nxt > prev_p) {
            c->part_b[nb] = prev_p;
            c->orig_b[nb] = (uint32_t)i;
            nb++;
        }
        prev_p = nxt;
    }
    memset(counts, 0, k * sizeof *counts);
    if (nb == 0u)
        return 0;
    c->part_b[nb] = prev_p;

    uint64_t total_sum = 0u;
    if (lo == 0u) {
        int last_hi = last_one_level(hi_excl, wm->params.wm_bits);
        if (last_hi < 0)
            return 0;
        if (bfs_one_partition(c, c->part_b, c->orig_b, nb, hi_excl, 0u, (unsigned)last_hi, +1, counts,
                              &total_sum) != 0)
            return -1;
        if (sum_out != NULL)
            *sum_out = total_sum;
        return 0;
    }
    if (hi_excl == max_val) {
        for (size_t i = 0u; i < nb; i++) {
            uint64_t len = c->part_b[i + 1u] - c->part_b[i];
            counts[c->orig_b[i]] = len;
            total_sum += len;
        }
        int last_lo = last_one_level(lo, wm->params.wm_bits);
        if (last_lo >= 0 &&
            bfs_one_partition(c, c->part_b, c->orig_b, nb, lo, 0u, (unsigned)last_lo, -1, counts, &total_sum) != 0)
            return -1;
        if (sum_out != NULL)
            *sum_out = total_sum;
        return 0;
    }

    uint32_t diff = lo ^ hi_excl;
    unsigned lcp = 0u;
    while (lcp < wm->params.wm_bits && ((diff >> (wm->params.wm_bits - 1u - lcp)) & 1u) == 0u)
        lcp++;
    int last_lo = last_one_level(lo, wm->params.wm_bits);
    int last_hi = last_one_level(hi_excl, wm->params.wm_bits);

    for (unsigned d = 0u; d < lcp && nb > 0u; d++) {
        if (ensure_u_cap(c, nb + 1u) != 0)
            return -1;
        if (level_rank1_sorted(c, d, c->part_b, nb + 1u, c->u_r1) != 0)
            return -1;
        unsigned bit = (lo >> (wm->params.wm_bits - 1u - d)) & 1u;
        size_t next_nb = 0u;
        if (update_partition(c, c->part_b, c->orig_b, nb, c->u_r1, wm->zeros[d], bit, 0, 1, counts, &total_sum,
                             &next_nb) != 0)
            return -1;
        nb = next_nb;
    }
    if (nb == 0u)
        return 0;

    /* Split level d = lcp: ONE level_rank1_sorted directly on part_b[0..nb] feeds both branches. */
    if (ensure_u_cap(c, nb + 1u) != 0)
        return -1;
    if (level_rank1_sorted(c, lcp, c->part_b, nb + 1u, c->u_r1) != 0)
        return -1;
    uint64_t z = wm->zeros[lcp];
    int want_a = last_lo > (int)lcp;
    int want_b = last_hi > (int)lcp;
    uint64_t a0 = c->part_b[0], r1a = c->u_r1[0];
    uint64_t r0a = a0 - r1a;
    if (r0a > z || z + r1a > wm->n) {
        wm_set_err(c, WM_E_CORRUPT, 0);
        return -1;
    }
    size_t na = 0u, new_nb = 0u;
    for (size_t i = 0u; i < nb; i++) {
        uint64_t b0 = c->part_b[i + 1u];
        uint64_t r1b = c->u_r1[i + 1u];
        uint64_t r0b = b0 - r1b;
        if ((r0b < r0a) | (r1b < r1a) | (r0b > z) | (z + r1b > wm->n)) {
            wm_set_err(c, WM_E_CORRUPT, 0);
            return -1;
        }
        uint64_t add0 = r0b - r0a;
        uint32_t idx = c->orig_b[i];
        counts[idx] = add0;
        total_sum += add0;
        if (want_a) {
            c->part_a[na] = r0a;
            c->orig_a[na] = idx;
            na += (size_t)(r0b > r0a);
        }
        if (want_b) {
            c->part_b[new_nb] = z + r1a;
            c->orig_b[new_nb] = idx;
            new_nb += (size_t)(r1b > r1a);
        }
        r0a = r0b;
        r1a = r1b;
    }
    if (want_a && na > 0u)
        c->part_a[na] = r0a;
    if (want_b && new_nb > 0u)
        c->part_b[new_nb] = z + r1a;
    nb = new_nb;

    int max_last = last_lo > last_hi ? last_lo : last_hi;
    for (unsigned d = lcp + 1u; (int)d <= max_last; d++) {
        if ((int)d > last_lo)
            na = 0u;
        if ((int)d > last_hi)
            nb = 0u;
        if (na == 0u && nb == 0u)
            break;
        uint64_t zd = wm->zeros[d];
        if (wm_active_cache(wm) != NULL) {
            /* Cached mode: evaluate each live branch directly in place (zero u_pos copy) while
             * sharing any touching boundary endpoint so rank counts match uncached mode exactly.
             * Update hi_excl (+1) BEFORE lo (-1) so per-interval underflow checks stay exact. */
            if (na > 0u && nb > 0u && c->part_a[na] > c->part_b[0] && c->part_b[nb] > c->part_a[0]) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
            int touch_ab = (na > 0u && nb > 0u && c->part_a[na] == c->part_b[0]);
            int touch_ba = (na > 0u && nb > 0u && !touch_ab && c->part_b[nb] == c->part_a[0]);
            uint64_t shared_r1 = 0u;
            if (nb > 0u) {
                if (ensure_u_cap(c, nb + 1u) != 0)
                    return -1;
                if (level_rank1_sorted(c, d, c->part_b, nb + 1u, c->u_r1) != 0)
                    return -1;
                if (touch_ab)
                    shared_r1 = c->u_r1[0];
                else if (touch_ba)
                    shared_r1 = c->u_r1[nb];
                unsigned bit_b = (hi_excl >> (wm->params.wm_bits - 1u - d)) & 1u;
                size_t next_nb = 0u;
                if (update_partition(c, c->part_b, c->orig_b, nb, c->u_r1, zd, bit_b, +1, (int)d < last_hi, counts,
                                     &total_sum, &next_nb) != 0)
                    return -1;
                nb = next_nb;
            }
            if (na > 0u) {
                if (ensure_u_cap(c, na + 1u) != 0)
                    return -1;
                if (touch_ab) {
                    if (level_rank1_sorted(c, d, c->part_a, na, c->u_r1) != 0)
                        return -1;
                    c->u_r1[na] = shared_r1;
                } else if (touch_ba) {
                    c->u_r1[0] = shared_r1;
                    if (level_rank1_sorted(c, d, c->part_a + 1u, na, c->u_r1 + 1u) != 0)
                        return -1;
                } else {
                    if (level_rank1_sorted(c, d, c->part_a, na + 1u, c->u_r1) != 0)
                        return -1;
                }
                unsigned bit_a = (lo >> (wm->params.wm_bits - 1u - d)) & 1u;
                size_t next_na = 0u;
                if (update_partition(c, c->part_a, c->orig_a, na, c->u_r1, zd, bit_a, -1, (int)d < last_lo, counts,
                                     &total_sum, &next_na) != 0)
                    return -1;
                na = next_na;
            }
        } else {
            /* Uncached mode: combine both live branches into one sorted u_pos for coalesced pread(). */
            if (ensure_u_cap(c, (na + 1u) + (nb + 1u)) != 0)
                return -1;
            size_t nu = 0u, off_a = 0u, off_b = 0u;
            if (na > 0u && nb > 0u) {
                int a_first = c->part_a[na] <= c->part_b[0];
                if (!a_first && c->part_b[nb] > c->part_a[0]) {
                    wm_set_err(c, WM_E_CORRUPT, 0);
                    return -1;
                }
                if (a_first) {
                    memcpy(c->u_pos, c->part_a, (na + 1u) * sizeof(uint64_t));
                    off_a = 0u;
                    nu = na + 1u;
                    if (c->part_b[0] == c->u_pos[nu - 1u]) {
                        off_b = nu - 1u;
                        memcpy(c->u_pos + nu, c->part_b + 1u, nb * sizeof(uint64_t));
                        nu += nb;
                    } else {
                        off_b = nu;
                        memcpy(c->u_pos + nu, c->part_b, (nb + 1u) * sizeof(uint64_t));
                        nu += nb + 1u;
                    }
                } else {
                    memcpy(c->u_pos, c->part_b, (nb + 1u) * sizeof(uint64_t));
                    off_b = 0u;
                    nu = nb + 1u;
                    if (c->part_a[0] == c->u_pos[nu - 1u]) {
                        off_a = nu - 1u;
                        memcpy(c->u_pos + nu, c->part_a + 1u, na * sizeof(uint64_t));
                        nu += na;
                    } else {
                        off_a = nu;
                        memcpy(c->u_pos + nu, c->part_a, (na + 1u) * sizeof(uint64_t));
                        nu += na + 1u;
                    }
                }
            } else if (na > 0u) {
                memcpy(c->u_pos, c->part_a, (na + 1u) * sizeof(uint64_t));
                nu = na + 1u;
            } else {
                memcpy(c->u_pos, c->part_b, (nb + 1u) * sizeof(uint64_t));
                nu = nb + 1u;
            }
            if (level_rank1_sorted(c, d, c->u_pos, nu, c->u_r1) != 0)
                return -1;
            if (nb > 0u) {
                unsigned bit_b = (hi_excl >> (wm->params.wm_bits - 1u - d)) & 1u;
                size_t next_nb = 0u;
                if (update_partition(c, c->part_b, c->orig_b, nb, c->u_r1 + off_b, zd, bit_b, +1, (int)d < last_hi,
                                     counts, &total_sum, &next_nb) != 0)
                    return -1;
                nb = next_nb;
            }
            if (na > 0u) {
                unsigned bit_a = (lo >> (wm->params.wm_bits - 1u - d)) & 1u;
                size_t next_na = 0u;
                if (update_partition(c, c->part_a, c->orig_a, na, c->u_r1 + off_a, zd, bit_a, -1, (int)d < last_lo,
                                     counts, &total_sum, &next_na) != 0)
                    return -1;
                na = next_na;
            }
        }
    }
    if (sum_out != NULL)
        *sum_out = total_sum;
    return 0;
}

int wm_range_count(struct wm_cursor *c, uint64_t a, uint64_t b, uint32_t lo, uint32_t hi, uint64_t *out)
{
    if (c != NULL) {
        c->err = WM_OK;
        c->sys_errno = 0;
    }
    if (out == NULL) {
        if (c != NULL)
            wm_set_err(c, WM_E_ARG, 0);
        return -1;
    }
    struct wm_interval iv = {a, b};
    return wm_range_count_many(c, &iv, 1u, lo, hi, out);
}

#ifndef GPSTILES_WASM
int wm_access(struct wm_cursor *c, uint64_t pos, uint16_t *bucket_out)
{
    if (c != NULL) {
        c->err = WM_OK;
        c->sys_errno = 0;
    }
    if (c == NULL || bucket_out == NULL || pos >= c->wm->n) {
        if (c != NULL)
            wm_set_err(c, WM_E_ARG, 0);
        return -1;
    }
    const struct wm_index *wm = c->wm;
    uint16_t val = 0;
    uint64_t p = pos;
    for (unsigned d = 0; d < wm->params.wm_bits; d++) {
        uint64_t ln = p / WM_LINE_BITS;
        unsigned off = (unsigned)(p - ln * WM_LINE_BITS);
        struct wm_line line;
        struct blkcache *cache = wm_active_cache(wm);
        if (cache != NULL) {
            uint64_t chk = ln / WM_CHUNK_LINES;
            struct blkcache_entry *ent = NULL;
            if (wm_fetch_chunk_cached(c, cache, d, chk, &ent) != 0)
                return -1;
            const struct wm_line *lines = (const struct wm_line *)blkcache_data(ent);
            line = lines[ln - chk * WM_CHUNK_LINES];
            blkcache_release(ent);
        } else {
            uint64_t buf_lo = 0;
            if (read_verified_lines(c, d, ln, ln + 1u, &buf_lo) != 0)
                return -1;
            if (decode_and_check_line(wm, d, ln, c->io + (size_t)(ln - buf_lo) * WM_LINE_BYTES, &line) != 0) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
        }
        unsigned bit = (unsigned)((line.w[off >> 6] >> (off & 63u)) & 1u);
        uint64_t r1 = rank1_in_line(&line, off);
        tilefile_explain_inc_ranks(1u);
        uint64_t ones = wm->n - wm->zeros[d];
        if (r1 > p || r1 > ones || p - r1 > wm->zeros[d]) {
            wm_set_err(c, WM_E_CORRUPT, 0);
            return -1;
        }
        val = (uint16_t)(((unsigned)val << 1u) | bit);
        if (bit != 0u) {
            p = wm->zeros[d] + r1;
        } else {
            p = p - r1;
        }
        if (p >= wm->n && d + 1u < wm->params.wm_bits) {
            wm_set_err(c, WM_E_CORRUPT, 0);
            return -1;
        }
    }
    if (val > wm->params.max_bucket) {
        wm_set_err(c, WM_E_CORRUPT, 0);
        return -1;
    }
    *bucket_out = val;
    return 0;
}
#endif

/* ---- The buckets of many points ---- */

#define WM_CHUNK_BITS ((uint64_t)WM_CHUNK_LINES * WM_LINE_BITS)

/* Points next to each other in a level of the index that have the same bits above it, `prefix`. */
struct wm_run {
    uint64_t pos;
    uint32_t n, prefix;
};

/* Gives the chunks of one level that runs need, one after the other: checked, from the cache or from the file. Chunks
 * next to each other are read together. */
struct chunk_reader {
    struct wm_cursor *c;
    unsigned level;
    struct blkcache *cache; /* NULL: `own` has the lines */
    uint64_t dataset_id;
    struct blkcache_entry *held;
    uint64_t next, end; /* chunks in c->io that haven't been checked yet: next..end - 1 */
    uint64_t start;     /* the first one that was read with them */
    uint64_t ones;      /* 1-bits before `next` */
    uint64_t drop_off, drop_end; /* bytes that the cache has now, so that the system needn't keep them */
    struct wm_line own[WM_CHUNK_LINES];
};

static void reader_open(struct chunk_reader *r, struct wm_cursor *c, unsigned level)
{
    r->c = c;
    r->level = level;
    r->cache = wm_active_cache(c->wm);
    r->dataset_id = atomic_load_explicit(&c->wm->dataset_id, memory_order_acquire);
    r->held = NULL;
    r->next = r->end = r->start = r->ones = 0u;
    r->drop_off = r->drop_end = 0u;
}

static void reader_close(struct chunk_reader *r)
{
    blkcache_release(r->held);
    r->held = NULL;
    if (r->drop_end > r->drop_off)
        wm_fadvise_dontneed(r->c->wm, r->drop_off, (size_t)(r->drop_end - r->drop_off));
}

/* The cache is the one it was, and the file hasn't got a new number since. */
static int reader_may_cache(const struct chunk_reader *r)
{
    const struct wm_index *wm = r->c->wm;
    return r->cache != NULL && wm_active_cache(wm) == r->cache &&
           atomic_load_explicit(&wm->dataset_id, memory_order_acquire) == r->dataset_id;
}

static struct blkcache_entry *reader_cached(const struct chunk_reader *r, uint64_t chk)
{
    return reader_may_cache(r) ? blkcache_get(r->cache, wm_cache_key_id(r->dataset_id, r->level, chk)) : NULL;
}

/* Reads chunk `chk`, which run[i] needs, and those after it that run[i..n) needs without a gap and the cache hasn't got. */
static int reader_read(struct chunk_reader *r, uint64_t chk, const struct wm_run *run, size_t i, size_t n)
{
    struct wm_cursor *c = r->c;
    const struct wm_index *wm = c->wm;
    uint64_t end = chk + 1u;
    for (; end - chk < WM_IO_MAX / (WM_CHUNK_LINES * WM_LINE_BYTES); end++) {
        while (i < n && run[i].pos + run[i].n <= end * WM_CHUNK_BITS)
            i++;
        if (i == n || run[i].pos >= (end + 1u) * WM_CHUNK_BITS)
            break;
        struct blkcache_entry *e = reader_cached(r, end);
        blkcache_release(e);
        if (e != NULL)
            break;
    }
    const uint64_t first = chk * WM_CHUNK_LINES, last = end * WM_CHUNK_LINES < wm->lpl ? end * WM_CHUNK_LINES : wm->lpl;
    const size_t bytes = (size_t)(last - first) * WM_LINE_BYTES;
    const uint64_t off = wm->lvl_off[r->level] + first * WM_LINE_BYTES;
    if (wm_charge_payload(c, bytes) != 0)
        return -1;
    if (wm_ensure_io(c) != 0) {
        wm_set_err(c, WM_E_NOMEM, ENOMEM);
        return -1;
    }
    enum wm_err err = WM_OK;
    int sys_err = 0;
    if (wm_read_chunks(wm, c, r->level, chk, bytes, off, &err, &sys_err) != 0) {
        wm_set_err_at(c, err, sys_err, err == WM_E_IO ? "pread I/O error" : "truncated wavelet-matrix read", off, 1);
        return -1;
    }
    c->io_reads++;
    tilefile_explain_inc_chunk_reads(1u);
    if (c->last_level >= 0 && (int)r->level < c->last_level)
        c->level_regressions++;
    c->last_level = (int)r->level;
    r->start = r->next = chk;
    r->end = end;
    r->ones = chunk_prefix1(wm, r->level, chk);
    return 0;
}

/* The lines of chunk `chk`, which comes after the one asked before and which run[i] needs; NULL after an error. */
static const struct wm_line *reader_chunk(struct chunk_reader *r, uint64_t chk, const struct wm_run *run, size_t i, size_t n)
{
    struct wm_cursor *c = r->c;
    blkcache_release(r->held);
    r->held = NULL;
    if (r->next == r->end) {
        r->held = reader_cached(r, chk);
        if (r->held != NULL) {
            tilefile_explain_inc_cache_hits(1u);
            return blkcache_data(r->held);
        }
        if (reader_read(r, chk, run, i, n) != 0)
            return NULL;
    }
    const unsigned char *raw = c->io + (size_t)(chk - r->start) * WM_CHUNK_LINES * WM_LINE_BYTES;
    r->next++;
    if (r->cache == NULL)
        return wm_verify_chunk_into(c, r->level, chk, raw, r->own, &r->ones) == 0 ? r->own : NULL;

    const uint64_t first = chk * WM_CHUNK_LINES, rest = c->wm->lpl - first;
    const size_t bytes = (size_t)(rest < WM_CHUNK_LINES ? rest : WM_CHUNK_LINES) * WM_LINE_BYTES;
    r->held = blkcache_alloc(bytes);
    if (r->held == NULL) {
        wm_set_err(c, WM_E_NOMEM, ENOMEM);
        return NULL;
    }
    if (wm_verify_chunk_into(c, r->level, chk, raw, blkcache_data_mut(r->held), &r->ones) != 0)
        return NULL;
    if (!MADE_UP(c, raw) && reader_may_cache(r)) {
        int admitted = 0;
        r->held = blkcache_put(r->cache, wm_cache_key_id(r->dataset_id, r->level, chk), r->held, 1, &admitted);
        const uint64_t off = c->wm->lvl_off[r->level] + first * WM_LINE_BYTES;
        if (admitted && off != r->drop_end) {
            if (r->drop_end > r->drop_off)
                wm_fadvise_dontneed(c->wm, r->drop_off, (size_t)(r->drop_end - r->drop_off));
            r->drop_off = off;
        }
        if (admitted)
            r->drop_end = off + bytes;
    }
    return blkcache_data(r->held);
}

struct wm_extract {
    uint32_t lo, hi;
    int exact;
    uint16_t *out;
};

/* Points who[0..n) have the bits `prefix`, with `left` bits to come. Returns 1 if they go on to the next level, as a new run
 * or as part of the last one, and 0 if nothing more is to be found out about them. */
static int extract_child(const struct wm_extract *x, uint32_t prefix, unsigned left, uint64_t pos, const uint32_t *who,
                         uint32_t n, struct wm_run *run, size_t *runs)
{
    const uint32_t first = prefix << left, last = first + ((UINT32_C(1) << left) - 1u);
    if (n == 0u || last < x->lo || first > x->hi)
        return 0;
    if (left == 0u || (!x->exact && first >= x->lo && last <= x->hi)) {
        for (uint32_t i = 0u; i < n; i++)
            x->out[who[i]] = (uint16_t)first;
        return 0;
    }
    struct wm_run *before = *runs > 0u ? &run[*runs - 1u] : NULL;
    if (before != NULL && before->prefix == prefix && before->pos + before->n == pos)
        before->n += n;
    else
        run[(*runs)++] = (struct wm_run){.pos = pos, .n = n, .prefix = prefix};
    return 1;
}

/* Room for `points` numbers and `runs` runs, three times each, and a little more: the next batch may be a little larger. */
static int ensure_extract_room(struct wm_cursor *c, size_t points, size_t runs)
{
    const size_t need = 3u * (points * sizeof(uint32_t) + runs * sizeof(struct wm_run));
    if (need <= c->room_bytes)
        return 0;
    free(c->room); /* first: with a large batch, two of them are much memory */
    c->room_bytes = 0u;
    c->room = sys_malloc(need + need / 16u);
    if (c->room == NULL) {
        wm_set_err(c, WM_E_NOMEM, 0);
        return -1;
    }
    c->room_bytes = need + need / 16u;
    return 0;
}

/* Goes down the index once, with all points. In every level the points of a node are next to each other: a run. So it takes
 * one rank for each run, and for each point only its bit, which sorts it into the node's left or right child. */
int wm_extract_many(struct wm_cursor *c, const struct wm_interval *iv, size_t k, uint32_t lo, uint32_t hi, int exact,
                    uint16_t *out)
{
    if (c == NULL)
        return -1;
    c->err = WM_OK;
    c->sys_errno = 0;
    const struct wm_index *wm = c->wm;
    const unsigned bits = wm->params.wm_bits;
    uint64_t points = 0u;
    int bad = lo > hi || (k > 0u && iv == NULL);
    for (size_t i = 0u; !bad && i < k; i++) {
        points += iv[i].b - iv[i].a;
        bad = iv[i].a > iv[i].b || iv[i].b > wm->n || (i > 0u && iv[i].a < iv[i - 1u].b) || points > WM_EXTRACT_LIMIT;
    }
    if (bad || (points > 0u && out == NULL)) {
        wm_set_err(c, WM_E_ARG, 0);
        return -1;
    }
    if (points == 0u)
        return 0;
    if (wm_charge_positions(c, points * bits) != 0)
        return -1;
    tilefile_explain_inc_wm_extracts(1u);

    /* A level has at most twice as many runs as the one above it, and never more than points. */
    const size_t m = (size_t)points, most = k <= m >> (bits - 1u) ? k << (bits - 1u) : m;
    if (ensure_extract_room(c, m, most) != 0)
        return -1;
    struct wm_run *run = c->room, *next = run + most, *next1 = next + most;
    uint32_t *who = (uint32_t *)(void *)(next1 + most), *zero = who + m, *one = zero + m;
    hi = open_end(c, hi); /* or the group with the last bucket and unused ones after it doesn't lie inside */
    const struct wm_extract x = {.lo = lo, .hi = hi, .exact = exact, .out = out};
    const uint16_t outside = lo > 0u || hi >= wm->params.max_bucket ? 0u : (uint16_t)(hi + 1u);
    size_t n = 0u;
    for (size_t i = 0u; i < k; i++) {
        if (n > 0u && run[n - 1u].pos + run[n - 1u].n == iv[i].a)
            run[n - 1u].n += (uint32_t)(iv[i].b - iv[i].a);
        else if (iv[i].b > iv[i].a)
            run[n++] = (struct wm_run){.pos = iv[i].a, .n = (uint32_t)(iv[i].b - iv[i].a), .prefix = 0u};
    }
    for (size_t i = 0u; i < m; i++) {
        who[i] = (uint32_t)i;
        out[i] = outside;
    }

    const uint64_t noted = remote_noted();
    unsigned lost = bits; /* the first level with a chunk that isn't here yet */
    uint64_t ranks = 0u;
    int rc = 0;
    for (unsigned d = 0u; rc == 0 && d < bits && n > 0u; d++) {
        const unsigned left = bits - 1u - d;
        const uint64_t z = wm->zeros[d];
        const uint32_t *from = who;
        const struct wm_line *lines = NULL;
        uint64_t chk = UINT64_MAX, before = UINT64_MAX, r1 = 0u; /* r1: 1-bits before position `before` */
        size_t nz = 0u, no = 0u, zeros = 0u, ones = 0u;          /* points and runs that go on, by their bit */
        struct chunk_reader r;
        reader_open(&r, c, d);
        for (size_t i = 0u; i < n; i++) {
            const uint64_t end = run[i].pos + run[i].n;
            const size_t z0 = nz, o0 = no;
            for (uint64_t p = run[i].pos; p < end;) {
                const uint64_t ln = p / WM_LINE_BITS;
                unsigned off = (unsigned)(p - ln * WM_LINE_BITS);
                if (ln / WM_CHUNK_LINES != chk) {
                    chk = ln / WM_CHUNK_LINES;
                    lines = reader_chunk(&r, chk, run, i, n);
                    if (lines == NULL) {
                        rc = -1;
                        goto level_done;
                    }
                }
                const struct wm_line *line = &lines[ln % WM_CHUNK_LINES];
                if (p == run[i].pos && p != before) {
                    r1 = rank1_in_line(line, off);
                    ranks++;
                }
                unsigned todo = end - p < WM_LINE_BITS - off ? (unsigned)(end - p) : WM_LINE_BITS - off;
                p += todo;
                while (todo > 0u) {
                    uint64_t w = line->w[off >> 6] >> (off & 63u);
                    unsigned in_word = 64u - (off & 63u);
                    if (in_word > todo)
                        in_word = todo;
                    off += in_word;
                    todo -= in_word;
                    for (; in_word > 0u; in_word--, w >>= 1) { /* without a branch: the bits are as good as random */
                        zero[nz] = one[no] = *from++;
                        no += w & 1u;
                        nz += ~w & 1u;
                    }
                }
            }
            const uint32_t n1 = (uint32_t)(no - o0), n0 = (uint32_t)(nz - z0);
            if (r1 > run[i].pos || run[i].pos - r1 + n0 > z || z + r1 + n1 > wm->n) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                rc = -1;
                goto level_done;
            }
            const uint32_t prefix = run[i].prefix << 1;
            if (!extract_child(&x, prefix, left, run[i].pos - r1, zero + z0, n0, next, &zeros))
                nz = z0;
            if (!extract_child(&x, prefix | 1u, left, z + r1, one + o0, n1, next1, &ones))
                no = o0;
            before = end;
            r1 += n1;
        }
level_done:
        reader_close(&r);
        /* The next level has all left children first, in the order of their parents, and then all right ones. */
        memcpy(zero + nz, one, no * sizeof *one);
        memcpy(next + zeros, next1, ones * sizeof *next1);
        n = zeros + ones;
        uint32_t *swap_who = who;
        who = zero;
        zero = swap_who;
        struct wm_run *swap_run = run;
        run = next;
        next = swap_run;
        if (rc == 0 && remote_noted() != noted) {
            if (lost == bits)
                lost = d;
            /* Under a made-up chunk a lone point goes one way or the other. One level further down that is worth a try. After that
             * it would nearly always be asked for chunks that nobody needs: so the buckets are made up, too. */
            if (lost < d && nz + no < 2u * n) {
                for (size_t i = 0u, at = 0u; i < n; i++)
                    for (uint32_t j = 0u; j < run[i].n; j++, at++)
                        out[who[at]] = (uint16_t)((run[i].prefix << left) + ((at * 40503u >> 4) & ((UINT32_C(1) << left) - 1u)));
                break;
            }
        }
    }
    tilefile_explain_inc_ranks(ranks);
    for (size_t i = 0u; rc == 0 && i < m; i++) {
        if (out[i] > wm->params.max_bucket) {
            if (remote_noted() != noted) {
                out[i] = (uint16_t)wm->params.max_bucket;
                continue;
            }
            wm_set_err(c, WM_E_CORRUPT, 0);
            rc = -1;
        }
    }
    return rc;
}

int wm_extract(struct wm_cursor *c, uint64_t a, uint64_t b, uint16_t *out)
{
    const struct wm_interval iv = {a, b};
    return wm_extract_many(c, &iv, 1u, 0u, UINT32_MAX, 1, out);
}

#ifndef GPSTILES_WASM
static unsigned select_bit_in_u64(uint64_t word, unsigned kth)
{
    for (unsigned bit = 0; bit < 64u; bit++) {
        if ((word >> bit) & 1u) {
            if (kth == 0u)
                return bit;
            kth--;
        }
    }
    return 64u;
}

int wm_select(struct wm_cursor *c, uint16_t bucket, uint64_t kth, int *found_out, uint64_t *pos_out)
{
    if (c != NULL) {
        c->err = WM_OK;
        c->sys_errno = 0;
    }
    if (c == NULL || found_out == NULL || pos_out == NULL) {
        if (c != NULL)
            wm_set_err(c, WM_E_ARG, 0);
        return -1;
    }
    *found_out = 0;
    *pos_out = 0;
    const struct wm_index *wm = c->wm;
    if ((uint32_t)bucket > wm->params.max_bucket)
        return 0;

    /* 1. Top-down: locate leaf interval [a, b) for `bucket`. */
    uint64_t a = 0u, b = wm->n;
    for (unsigned d = 0; d < wm->params.wm_bits; d++) {
        uint64_t pts[2] = {a, b}, r1[2] = {0, 0};
        if (level_rank1_sorted(c, d, pts, 2u, r1) != 0)
            return -1;
        unsigned bit = ((unsigned)bucket >> (wm->params.wm_bits - 1u - d)) & 1u;
        if (bit == 0u) {
            uint64_t r0a = a - r1[0], r0b = b - r1[1];
            if (r0b < r0a) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
            a = r0a;
            b = r0b;
        } else {
            if (r1[1] < r1[0]) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
            a = wm->zeros[d] + r1[0];
            b = wm->zeros[d] + r1[1];
        }
        if (a == b)
            return 0;
    }
    if (kth >= b - a)
        return 0;

    /* 2. Bottom-up: invert rank0/rank1 at each level via in-RAM chunk binary search + 1 pread(). */
    uint64_t p = a + kth;
    for (unsigned step = wm->params.wm_bits; step > 0u; step--) {
        unsigned d = step - 1u;
        unsigned bit = ((unsigned)bucket >> (wm->params.wm_bits - 1u - d)) & 1u;
        uint64_t target = 0;
        if (bit == 1u) {
            if (p < wm->zeros[d] || p - wm->zeros[d] >= wm->n - wm->zeros[d]) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
            target = p - wm->zeros[d];
        } else {
            if (p >= wm->zeros[d]) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
            target = p;
        }

        /* Binary search chunks [0, cpl) purely in RAM to find the single 4 KiB chunk holding target. */
        uint64_t lo = 0u, hi = wm->cpl;
        while (lo + 1u < hi) {
            uint64_t mid = lo + (hi - lo) / 2u;
            uint64_t pref1 = chunk_prefix1(wm, d, mid);
            uint64_t pref = bit == 1u ? pref1 : (mid * WM_CHUNK_LINES * WM_LINE_BITS - pref1);
            if (pref <= target)
                lo = mid;
            else
                hi = mid;
        }
        uint64_t cl0 = lo * WM_CHUNK_LINES;
        uint64_t cl1 = cl0 + WM_CHUNK_LINES;
        if (cl1 > wm->lpl)
            cl1 = wm->lpl;
        struct blkcache_entry *ent = NULL;
        const struct wm_line *cached_lines = NULL;
        uint64_t buf_lo = 0;
        struct blkcache *cache = wm_active_cache(wm);
        if (cache != NULL) {
            if (wm_fetch_chunk_cached(c, cache, d, lo, &ent) != 0)
                return -1;
            cached_lines = (const struct wm_line *)blkcache_data(ent);
        } else {
            if (read_verified_lines(c, d, cl0, cl1, &buf_lo) != 0)
                return -1;
        }

        int hit = 0;
        for (uint64_t ln = cl0; ln < cl1; ln++) {
            struct wm_line line;
            uint64_t pc = 0;
            if (cached_lines != NULL) {
                line = cached_lines[ln - cl0];
                pc = line_popcount7(line.w);
            } else {
                const unsigned char *raw = c->io + (size_t)(ln - buf_lo) * WM_LINE_BYTES;
                if (decode_and_check_line_pc(wm, d, ln, raw, &line, &pc) != 0) {
                    wm_set_err(c, WM_E_CORRUPT, 0);
                    return -1;
                }
            }
            uint64_t base = ln * WM_LINE_BITS;
            uint64_t nb = base < wm->n ? (wm->n - base < WM_LINE_BITS ? wm->n - base : WM_LINE_BITS) : 0u;
            if (nb == 0u)
                continue;
            uint64_t line_pref = bit == 1u ? line.prefix1 : (base - line.prefix1);
            uint64_t line_cnt = bit == 1u ? pc : (nb - pc);
            if (target >= line_pref && target < line_pref + line_cnt) {
                unsigned rem = (unsigned)(target - line_pref);
                for (unsigned wi = 0; wi < 7u; wi++) {
                    uint64_t wstart = (uint64_t)wi * 64u;
                    if (wstart >= nb)
                        break;
                    unsigned wb = (unsigned)(nb - wstart < 64u ? nb - wstart : 64u);
                    uint64_t vmask = wb == 64u ? UINT64_MAX : ((UINT64_C(1) << wb) - 1u);
                    uint64_t w = bit == 1u ? (line.w[wi] & vmask) : ((~line.w[wi]) & vmask);
                    unsigned wc = (unsigned)popcount64(w);
                    if (rem < wc) {
                        unsigned bpos = select_bit_in_u64(w, rem);
                        if (bpos >= wb) {
                            blkcache_release(ent);
                            wm_set_err(c, WM_E_CORRUPT, 0);
                            return -1;
                        }
                        p = base + wstart + (uint64_t)bpos;
                        hit = 1;
                        break;
                    }
                    rem -= wc;
                }
                break;
            }
        }
        blkcache_release(ent);
        if (!hit || p >= wm->n) {
            wm_set_err(c, WM_E_CORRUPT, 0);
            return -1;
        }
    }

    *found_out = 1;
    *pos_out = p;
    return 0;
}

int wm_range_positions(struct wm_cursor *c, uint64_t a, uint64_t b, uint32_t lo, uint32_t hi,
                       int (*fn)(uint64_t pos, uint16_t bucket, void *ctx), void *ctx)
{
    if (c != NULL) {
        c->err = WM_OK;
        c->sys_errno = 0;
    }
    if (c == NULL || fn == NULL || a > b || b > c->wm->n) {
        if (c != NULL)
            wm_set_err(c, WM_E_ARG, 0);
        return -1;
    }
    if (a == b || lo > hi || lo > c->wm->params.max_bucket)
        return 0;

    uint16_t *batch = sys_malloc(WM_EXTRACT_MAX * sizeof *batch);
    if (batch == NULL) {
        wm_set_err(c, WM_E_NOMEM, 0);
        return -1;
    }
    int rc = 0;
    uint64_t pos = a;
    while (pos < b) {
        uint64_t rem = b - pos;
        size_t take = rem > WM_EXTRACT_MAX ? WM_EXTRACT_MAX : (size_t)rem;
        if (wm_extract(c, pos, pos + (uint64_t)take, batch) != 0) {
            rc = -1;
            break;
        }
        for (size_t i = 0; i < take; i++) {
            uint16_t bkt = batch[i];
            if (bkt >= lo && bkt <= hi) {
                if (fn(pos + (uint64_t)i, bkt, ctx) != 0) {
                    rc = 1;
                    break;
                }
            }
        }
        if (rc != 0)
            break;
        pos += (uint64_t)take;
    }
    free(batch);
    return rc;
}
#endif /* !GPSTILES_WASM */
