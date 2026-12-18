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

#define WM_CRC_CHUNK (16u * 1024u * 1024u)
#define WM_STAGE_SIZE 65536u
#define WM_OPEN_STAGE_SIZE (256u * 1024u)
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
static pthread_once_t g_wm_popcnt_once = PTHREAD_ONCE_INIT;
static int g_wm_popcnt_real = 1;       /* 1=sw, 2=hw; initialized strictly inside pthread_once */
static _Atomic int g_wm_popcnt_state = 0; /* 0=uninit, 1=sw, 2=hw */

static void wm_x86_popcnt_init(void)
{
    __builtin_cpu_init();
    g_wm_popcnt_real = __builtin_cpu_supports("popcnt") ? 2 : 1;
    atomic_store_explicit(&g_wm_popcnt_state, g_wm_popcnt_real, memory_order_release);
}

static inline int wm_x86_popcnt_supported(void)
{
    int s = atomic_load_explicit(&g_wm_popcnt_state, memory_order_acquire);
    if (s == 0) {
        pthread_once(&g_wm_popcnt_once, wm_x86_popcnt_init);
        s = atomic_load_explicit(&g_wm_popcnt_state, memory_order_acquire);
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

int wm_has_hw_popcnt(void)
{
    return wm_x86_popcnt_supported();
}

void wm_set_sw_popcnt_for_test(int enable)
{
    pthread_once(&g_wm_popcnt_once, wm_x86_popcnt_init);
    atomic_store_explicit(&g_wm_popcnt_state, enable ? 1 : g_wm_popcnt_real, memory_order_release);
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
        ssize_t got = pread(fd, dst, chunk, (off_t)off);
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
    if (fwrite(e->stage, 1, e->stage_used, e->out) != e->stage_used)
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
        if (fwrite(buf, 1, *used, f) != *used)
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
    if (fwrite(buf, 1, *used, f) != *used)
        return -1;
    *used = 0;
    return 0;
}

static int rewind_truncate(FILE *f)
{
    if (fflush(f) != 0 || fseeko(f, 0, SEEK_SET) != 0)
        return -1;
    int fd = fileno(f);
    if (fd < 0 || ftruncate(fd, 0) != 0)
        return -1;
    clearerr(f);
    return 0;
}

enum build_status wm_write_section(FILE *out, FILE *spool, uint64_t n, const struct wm_params *p,
                                   const struct wm_tmp_factory *tmp, uint64_t mem_budget,
                                   uint64_t *wm_bytes_out, uint32_t *wm_crc32_out)
{
    uint64_t lpl = 0, cpl = 0, crc_off = 0, ones_off = 0, total_bytes = 0;
    if (out == NULL || spool == NULL || p == NULL ||
        wm_layout(n, p->wm_bits, &lpl, &cpl, &crc_off, &ones_off, &total_bytes) != 0)
        return BUILD_WRITE_ERROR;

    if (fflush(out) != 0)
        return BUILD_WRITE_ERROR;
    if (fflush(spool) != 0 || fseeko(spool, 0, SEEK_SET) != 0)
        return BUILD_TEMP_ERROR;
    off_t wm_off_signed = ftello(out);
    if (wm_off_signed < 0 || total_bytes > (uint64_t)INT64_MAX - (uint64_t)wm_off_signed)
        return BUILD_WRITE_ERROR;

    if ((uint64_t)p->wm_bits * cpl > SIZE_MAX / sizeof(uint32_t))
        return BUILD_NO_MEMORY;
    size_t total_chunks = (size_t)((uint64_t)p->wm_bits * cpl);
    uint32_t *chunk_crcs = calloc(total_chunks, sizeof *chunk_crcs);
    uint16_t *chunk_ones = calloc(total_chunks, sizeof *chunk_ones);
    unsigned char *stage = malloc(WM_STAGE_SIZE);
    if (chunk_crcs == NULL || chunk_ones == NULL || stage == NULL) {
        free(chunk_crcs);
        free(chunk_ones);
        free(stage);
        return BUILD_NO_MEMORY;
    }

    unsigned char hdr[WM_HEADER_SIZE];
    memset(hdr, 0, sizeof hdr);
    if (fwrite(hdr, 1, sizeof hdr, out) != sizeof hdr) {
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
        ram_a = malloc((size_t)n * sizeof *ram_a);
        ram_b = p->wm_bits > 1u ? malloc((size_t)n * sizeof *ram_b) : NULL;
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
        uint64_t loaded = 0;
        while (loaded < n) {
            uint64_t rem = n - loaded;
            size_t take = rem > (WM_STAGE_SIZE / 2u) ? (WM_STAGE_SIZE / 2u) : (size_t)rem;
            errno = 0;
            if (fread(stage, 2u, take, spool) != take) {
                saved_err = errno != 0 ? errno : EIO;
                status = BUILD_TEMP_ERROR;
                goto cleanup;
            }
            for (size_t i = 0; i < take; i++)
                ram_a[loaded + i] = load_le16(stage + 2u * i);
            loaded += (uint64_t)take;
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
        unsigned char *rbuf = malloc(WM_STAGE_SIZE);
        unsigned char *wbuf0 = malloc(WM_STAGE_SIZE);
        unsigned char *wbuf1 = malloc(WM_STAGE_SIZE);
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
                    fclose(f_out0);
                if (f_out1)
                    fclose(f_out1);
                if (f_in0)
                    fclose(f_in0);
                if (f_in1)
                    fclose(f_in1);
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
                if (fseeko(f_in0, 0, SEEK_SET) != 0 || fseeko(f_in1, 0, SEEK_SET) != 0) {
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
                    if (fread(rbuf, 2u, take, srcs[s]) != take) {
                        saved_err = errno != 0 ? errno : EIO;
                        status = BUILD_TEMP_ERROR;
                        break;
                    }
                    for (size_t i = 0; i < take; i++) {
                        uint16_t v = load_le16(rbuf + 2u * i);
                        unsigned bit = ((unsigned)v >> shift) & 1u;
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
            fclose(f_in0);
        if (f_in1)
            fclose(f_in1);
        if (f_out0)
            fclose(f_out0);
        if (f_out1)
            fclose(f_out1);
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
        if (fwrite(stage, 1, bytes, out) != bytes) {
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
        if (fwrite(stage, 1, bytes, out) != bytes) {
            saved_err = errno != 0 ? errno : EIO;
            status = BUILD_WRITE_ERROR;
            goto cleanup;
        }
        idx += take;
    }

    if (fflush(out) != 0 || fseeko(out, wm_off_signed, SEEK_SET) != 0 ||
        fwrite(hdr, 1, WM_HEADER_SIZE, out) != WM_HEADER_SIZE || fflush(out) != 0 ||
        fseeko(out, wm_off_signed + (off_t)total_bytes, SEEK_SET) != 0) {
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
    uint64_t dataset_id;     /* monotonic handle ID for cache keys */
};

static struct blkcache_key wm_cache_key(const struct wm_index *wm, unsigned d, uint64_t chk)
{
    return (struct blkcache_key){
        .dataset_id = wm->dataset_id,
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

/* Decodes one 64-byte LE wm_line, enforces all structural anti-underflow invariants, and
 * optionally returns the line's exact 1-bit popcount in *pc_out. */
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

    struct wm_index *wm = calloc(1, sizeof *wm);
    unsigned char *stage = malloc(WM_OPEN_STAGE_SIZE);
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

    enum wm_err io_err = WM_OK;
    int sys_err = 0;
    unsigned char hdr[WM_HEADER_SIZE];
    if (wm_read_src(wm, hdr, WM_HEADER_SIZE, wm_off, &io_err, &sys_err) != 0) {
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

    /* Verify first line (prefix1 == 0) and last line (exact total_ones & zero tail bits) of every
     * level BEFORE allocating chunk tables (rejects zeroed sparse holes in O(wm_bits) I/O). */
    for (unsigned d = 0; d < hdr_wm_bits; d++) {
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

    wm->chunk_crcs = malloc(total_chunks * sizeof *wm->chunk_crcs);
    wm->chunk_ones = malloc(total_chunks * sizeof *wm->chunk_ones);
    wm->super_prefix1 = malloc(total_super * sizeof *wm->super_prefix1);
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

    /* Verify no stored value exceeds the declared max_bucket (prevents contradictory counts when
     * max_bucket < 2^wm_bits - 1 and full-range [0, max_bucket] takes the unfiltered shortcut). */
    uint32_t domain_max = (UINT32_C(1) << hdr_wm_bits) - 1u;
    if (max_bucket < domain_max) {
        struct wm_cursor *vc = wm_cursor_new(wm);
        if (vc == NULL) {
            wm_close(wm);
            return TILEFILE_NO_MEMORY;
        }
        uint64_t above = 0;
        int rc = wm_range_count(vc, 0u, n, max_bucket + 1u, domain_max, &above);
        enum wm_err we = wm_cursor_error(vc);
        int werr = wm_cursor_errno(vc);
        wm_cursor_free(vc);
        if (rc != 0 || above != 0u) {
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
        blkcache_purge(wm->cache, wm->dataset_id);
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
    wm->dataset_id = dataset_id;
}

const struct wm_params *wm_get_params(const struct wm_index *wm)
{
    return wm != NULL ? &wm->params : NULL;
}

/* ============================================================================
 * Per-Query Heap Cursor & Pure-pread() Coalesced Query Engine
 * ============================================================================ */

#define WM_LEVEL_PIN_MIN_CACHE (8u * 1024u * 1024u)

struct wm_cursor {
    const struct wm_index *wm;
    unsigned char *io; /* 64-byte aligned WM_IO_MAX bytes on heap */
    uint64_t *pos_a;
    uint64_t *pos_b;
    uint64_t *ranks;
    uint64_t *comb_pos;   /* 2 * cap for true level-synchronous dual-path BFS */
    uint64_t *comb_ranks; /* 2 * cap */
    size_t cap;
    enum wm_err err;
    int sys_errno;
    uint64_t io_reads;
    uint64_t level_regressions;
    int last_level;
    /* Per-request 2-slot-per-level pin cache (lo + hi dual-path branches, used only when cache >= 8 MiB);
     * ALWAYS released in wm_cursor_release / wm_cursor_free so zero pins ever outlive a query. */
    struct blkcache_entry *lvl_pin[WM_MAX_BITS][2];
    uint64_t lvl_pin_chk[WM_MAX_BITS][2];
    uint8_t lvl_pin_next[WM_MAX_BITS];
    int tls_pooled;
    int in_use;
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
}

static pthread_once_t g_wm_tls_once = PTHREAD_ONCE_INIT;
static pthread_key_t g_wm_tls_key;
static int g_wm_tls_ready = 0;

static void wm_tls_destroy(void *ptr)
{
    wm_cursor_free((struct wm_cursor *)ptr);
}

static void wm_tls_atexit(void)
{
    if (!g_wm_tls_ready)
        return;
    struct wm_cursor *c = pthread_getspecific(g_wm_tls_key);
    if (c != NULL && !c->in_use) {
        (void)pthread_setspecific(g_wm_tls_key, NULL);
        wm_cursor_free(c);
    }
}

static void wm_tls_init(void)
{
    if (pthread_key_create(&g_wm_tls_key, wm_tls_destroy) == 0) {
        g_wm_tls_ready = 1;
        (void)atexit(wm_tls_atexit);
    }
}

static int wm_ensure_io(struct wm_cursor *c)
{
    if (c->io != NULL)
        return 0;
    void *io_ptr = NULL;
    if (posix_memalign(&io_ptr, 64u, WM_IO_MAX) != 0 || io_ptr == NULL) {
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
    struct wm_cursor *c = calloc(1, sizeof *c);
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

void wm_cursor_free(struct wm_cursor *c)
{
    if (c == NULL)
        return;
    wm_cursor_unpin_all(c);
    free(c->io);
    free(c->pos_a);
    free(c->pos_b);
    free(c->ranks);
    free(c->comb_pos);
    free(c->comb_ranks);
    free(c);
}

struct wm_cursor *wm_cursor_acquire(const struct wm_index *wm)
{
    if (wm == NULL)
        return NULL;
    int eager_io = wm->cache == NULL;
    pthread_once(&g_wm_tls_once, wm_tls_init);
    if (g_wm_tls_ready) {
        struct wm_cursor *c = pthread_getspecific(g_wm_tls_key);
        if (c == NULL) {
            c = wm_cursor_alloc_internal(wm, eager_io);
            if (c == NULL)
                return NULL;
            if (pthread_setspecific(g_wm_tls_key, c) == 0) {
                c->tls_pooled = 1;
                c->in_use = 1;
            }
            return c;
        }
        if (!c->in_use) {
            c->wm = wm;
            c->err = WM_OK;
            c->sys_errno = 0;
            c->io_reads = 0u;
            c->level_regressions = 0u;
            c->last_level = -1;
            c->in_use = 1;
            return c;
        }
    }
    return wm_cursor_alloc_internal(wm, eager_io);
}

void wm_cursor_release(struct wm_cursor *c)
{
    if (c == NULL)
        return;
    wm_cursor_unpin_all(c);
    if (c->tls_pooled) {
        c->wm = NULL;
        c->in_use = 0;
        return;
    }
    wm_cursor_free(c);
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

static void wm_set_err_at(struct wm_cursor *c, enum wm_err err, int sys_errno, const char *what,
                          uint64_t where, int has_where)
{
    if (c->err == WM_OK) {
        c->err = err;
        c->sys_errno = sys_errno;
        const char *msg = what != NULL ? what
                        : err == WM_E_IO      ? "pread I/O error"
                        : err == WM_E_NOMEM   ? "out of memory"
                        : err == WM_E_CORRUPT ? "corrupt wavelet-matrix chunk"
                                              : "invalid wavelet-matrix argument";
        tilefile_record_error("wm", msg, where, has_where, sys_errno);
    }
}

static void wm_set_err(struct wm_cursor *c, enum wm_err err, int sys_errno)
{
    wm_set_err_at(c, err, sys_errno, NULL, 0, 0);
}

static int ensure_cursor_cap(struct wm_cursor *c, size_t need)
{
    if (need <= c->cap)
        return 0;
    if (need > SIZE_MAX / (2u * sizeof(uint64_t))) {
        wm_set_err(c, WM_E_NOMEM, 0);
        return -1;
    }
    uint64_t *na = malloc(need * sizeof *na);
    uint64_t *nb = malloc(need * sizeof *nb);
    uint64_t *nr = malloc(need * sizeof *nr);
    uint64_t *ncp = malloc(2u * need * sizeof *ncp);
    uint64_t *ncr = malloc(2u * need * sizeof *ncr);
    if (na == NULL || nb == NULL || nr == NULL || ncp == NULL || ncr == NULL) {
        free(na);
        free(nb);
        free(nr);
        free(ncp);
        free(ncr);
        wm_set_err(c, WM_E_NOMEM, 0);
        return -1;
    }
    free(c->pos_a);
    free(c->pos_b);
    free(c->ranks);
    free(c->comb_pos);
    free(c->comb_ranks);
    c->pos_a = na;
    c->pos_b = nb;
    c->ranks = nr;
    c->comb_pos = ncp;
    c->comb_ranks = ncr;
    c->cap = need;
    return 0;
}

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
    if (wm_ensure_io(c) != 0) {
        wm_set_err(c, WM_E_NOMEM, ENOMEM);
        return -1;
    }
    enum wm_err read_err = WM_OK;
    int read_errno = 0;
    uint64_t rd_off = wm->lvl_off[d] + rd_lo * WM_LINE_BYTES;
    if (wm_read_src(wm, c->io, bytes, rd_off, &read_err, &read_errno) != 0) {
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
        if (crc32_chunked(0u, c->io + off, clen) != wm->chunk_crcs[gchk]) {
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
    if (crc32_chunked(0u, raw_chunk, clen) != wm->chunk_crcs[gchk]) {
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

/* Fetches one verified decoded WM chunk from cache, or reads + verifies + admits it on miss.
 * Caller MUST call blkcache_release(*ent_out) when done. Requires wm->cache != NULL. */
static int wm_fetch_chunk_cached(struct wm_cursor *c, unsigned d, uint64_t chk, struct blkcache_entry **ent_out)
{
    const struct wm_index *wm = c->wm;
    struct blkcache_key key = wm_cache_key(wm, d, chk);
    struct blkcache_entry *ent = blkcache_get(wm->cache, key);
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
    if (wm_ensure_io(c) != 0) {
        wm_set_err(c, WM_E_NOMEM, ENOMEM);
        return -1;
    }
    enum wm_err read_err = WM_OK;
    int read_errno = 0;
    if (wm_read_src(wm, c->io, clen, rd_off, &read_err, &read_errno) != 0) {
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
    *ent_out = blkcache_put(wm->cache, key, ent, 1, &admitted);
    if (admitted)
        wm_fadvise_dontneed(wm, rd_off, clen);
    return 0;
}

/* Computes rank1(level d, pos[i]) for a non-decreasing array pos[0..m) using the checked-data
 * CLOCK cache (when attached) or coalesced bounded pread()s (each <= WM_IO_MAX). Stores results
 * into out_r1[0..m). Enforces strict per-line anti-underflow checks and monotonic rank results. */
static int level_rank1_sorted(struct wm_cursor *c, unsigned d, const uint64_t *pos, size_t m, uint64_t *out_r1)
{
    const struct wm_index *wm = c->wm;
    const uint64_t max_lines = (WM_IO_MAX / WM_LINE_BYTES) - WM_CHUNK_LINES; /* leave headroom for chunk widening */
    uint64_t ones = wm->n - wm->zeros[d];

    if (wm->cache != NULL) {
        const uint64_t chk_span = (uint64_t)WM_CHUNK_LINES * WM_LINE_BITS;
        int use_lpin = blkcache_capacity_bytes(wm->cache) >= WM_LEVEL_PIN_MIN_CACHE;
        uint64_t ranks_done = 0u;
        struct blkcache_entry *prefetched = NULL;
        uint64_t prefetched_chk = UINT64_MAX;
        size_t i = 0;
        while (i < m) {
            if (pos[i] > wm->n || (i > 0u && pos[i] < pos[i - 1u])) {
                blkcache_release(prefetched);
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
            uint64_t chk = pos[i] / chk_span;
            uint64_t chk_lo_bit = chk * chk_span;
            uint64_t chk_hi_bit = chk_lo_bit + chk_span;
            size_t chunk_end = i + 1u;
            while (chunk_end < m) {
                uint64_t pj = pos[chunk_end];
                if (pj > wm->n || pj < pos[chunk_end - 1u]) {
                    blkcache_release(prefetched);
                    wm_set_err(c, WM_E_CORRUPT, 0);
                    return -1;
                }
                if (pj >= chk_hi_bit)
                    break;
                chunk_end++;
            }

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
                for (size_t k = i; k < chunk_end; k++) {
                    uint64_t p = pos[k];
                    if (k > i && p == pos[k - 1u]) {
                        out_r1[k] = out_r1[k - 1u];
                        continue;
                    }
                    uint32_t rem = (uint32_t)(p - chk_lo_bit);
                    uint32_t ln_rel = rem / WM_LINE_BITS;
                    unsigned off = (unsigned)(rem - ln_rel * WM_LINE_BITS);
                    uint64_t r1 = rank1_in_line(&lines[ln_rel], off);
                    ranks_done++;
                    if (r1 > p || r1 > ones || p - r1 > wm->zeros[d] || (k > 0u && r1 < out_r1[k - 1u])) {
                        blkcache_release(prefetched);
                        wm_set_err(c, WM_E_CORRUPT, 0);
                        return -1;
                    }
                    out_r1[k] = r1;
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
                ent = blkcache_get(wm->cache, wm_cache_key(wm, d, chk));
            }
            if (ent != NULL) {
                tilefile_explain_inc_cache_hits(1u);
                const struct wm_line *lines = (const struct wm_line *)blkcache_data(ent);
                for (size_t k = i; k < chunk_end; k++) {
                    uint64_t p = pos[k];
                    if (k > i && p == pos[k - 1u]) {
                        out_r1[k] = out_r1[k - 1u];
                        continue;
                    }
                    uint32_t rem = (uint32_t)(p - chk_lo_bit);
                    uint32_t ln_rel = rem / WM_LINE_BITS;
                    unsigned off = (unsigned)(rem - ln_rel * WM_LINE_BITS);
                    uint64_t r1 = rank1_in_line(&lines[ln_rel], off);
                    ranks_done++;
                    if (r1 > p || r1 > ones || p - r1 > wm->zeros[d] || (k > 0u && r1 < out_r1[k - 1u])) {
                        blkcache_release(ent);
                        blkcache_release(prefetched);
                        wm_set_err(c, WM_E_CORRUPT, 0);
                        return -1;
                    }
                    out_r1[k] = r1;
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

            /* Cache miss: coalesce contiguous missing chunks within WM_GAP_LINES and <= WM_IO_MAX. */
            uint64_t chk_lo = chk;
            uint64_t chk_hi = chk;
            uint64_t batch_hi = (pos[chunk_end - 1u] / WM_LINE_BITS) + 1u;
            uint64_t aligned_lo = chk_lo * WM_CHUNK_LINES;
            size_t j = chunk_end;
            while (j < m) {
                if (pos[j] > wm->n || pos[j] < pos[j - 1u]) {
                    blkcache_release(prefetched);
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
                    struct blkcache_entry *probe = blkcache_get(wm->cache, wm_cache_key(wm, d, nchk));
                    if (probe != NULL) {
                        blkcache_release(prefetched);
                        prefetched = probe;
                        prefetched_chk = nchk;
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
            size_t bytes = (size_t)(rd_hi - rd_lo) * WM_LINE_BYTES;
            if (bytes > WM_IO_MAX) {
                blkcache_release(prefetched);
                wm_set_err_at(c, WM_E_CORRUPT, 0, "chunk read exceeds WM_IO_MAX", (uint64_t)d * wm->cpl + chk_lo, 1);
                return -1;
            }
            if (wm_ensure_io(c) != 0) {
                blkcache_release(prefetched);
                wm_set_err(c, WM_E_NOMEM, ENOMEM);
                return -1;
            }
            enum wm_err read_err = WM_OK;
            int read_errno = 0;
            uint64_t rd_off = wm->lvl_off[d] + rd_lo * WM_LINE_BYTES;
            if (wm_read_src(wm, c->io, bytes, rd_off, &read_err, &read_errno) != 0) {
                blkcache_release(prefetched);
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
            uint64_t adv_off = 0u, adv_end = 0u;
            size_t k = i;
            for (uint64_t cidx = chk_lo; cidx <= chk_hi; cidx++) {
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
                const unsigned char *raw_chunk = c->io + (size_t)(cl0 - rd_lo) * WM_LINE_BYTES;
                if (wm_verify_chunk_into(c, d, cidx, raw_chunk, lines, &running) != 0) {
                    blkcache_release(ce);
                    blkcache_release(prefetched);
                    return -1;
                }
                while (k < j && (pos[k] / WM_LINE_BITS) < cl1) {
                    uint64_t p = pos[k];
                    uint64_t ln = p / WM_LINE_BITS;
                    unsigned off = (unsigned)(p - ln * WM_LINE_BITS);
                    uint64_t r1 = rank1_in_line(&lines[ln - cl0], off);
                    ranks_done++;
                    if (r1 > p || r1 > ones || p - r1 > wm->zeros[d] || (k > 0u && r1 < out_r1[k - 1u])) {
                        blkcache_release(ce);
                        blkcache_release(prefetched);
                        wm_set_err(c, WM_E_CORRUPT, 0);
                        return -1;
                    }
                    out_r1[k] = r1;
                    k++;
                }
                int admitted = 0;
                (void)blkcache_put(wm->cache, wm_cache_key(wm, d, cidx), ce, 0, &admitted);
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
            i = j;
        }
        blkcache_release(prefetched);
        tilefile_explain_inc_ranks(ranks_done);
        return 0;
    }

    size_t i = 0;
    while (i < m) {
        if (pos[i] > wm->n) {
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
            if (r1 > p || r1 > ones || p - r1 > wm->zeros[d]) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
            if (k > i && r1 < out_r1[k - 1u]) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
            out_r1[k] = r1;
        }
        i = j;
    }
    tilefile_explain_inc_ranks((uint64_t)m);
    return 0;
}

/* Walks levels [start_d .. wm_bits) for a single bound `bound` on sorted endpoint pairs in
 * `pts[0..2k)`. When bit == 1, adds/subtracts rank0(b) - rank0(a) into counts[0..k). */
static int bfs_one_path(struct wm_cursor *c, uint64_t *pts, size_t k, uint32_t bound, unsigned start_d,
                        int sign, uint64_t *counts)
{
    const struct wm_index *wm = c->wm;
    size_t m = 2u * k;
    for (unsigned d = start_d; d < wm->params.wm_bits; d++) {
        if (level_rank1_sorted(c, d, pts, m, c->ranks) != 0)
            return -1;
        uint64_t z = wm->zeros[d];
        unsigned bit = (bound >> (wm->params.wm_bits - 1u - d)) & 1u;
        if (bit == 1u) {
            for (size_t i = 0; i < k; i++) {
                uint64_t a = pts[2u * i], b = pts[2u * i + 1u];
                uint64_t r1a = c->ranks[2u * i], r1b = c->ranks[2u * i + 1u];
                uint64_t r0a = a - r1a, r0b = b - r1b;
                if (r0b < r0a || r1b < r1a) {
                    wm_set_err(c, WM_E_CORRUPT, 0);
                    return -1;
                }
                uint64_t add0 = r0b - r0a;
                if (sign > 0)
                    counts[i] += add0;
                else {
                    if (add0 > counts[i]) {
                        wm_set_err(c, WM_E_CORRUPT, 0);
                        return -1;
                    }
                    counts[i] -= add0;
                }
                pts[2u * i] = z + r1a;
                pts[2u * i + 1u] = z + r1b;
            }
        } else {
            for (size_t i = 0; i < m; i++)
                pts[i] = pts[i] - c->ranks[i];
        }
        /* Post-mapping monotonicity check catches crafted inter-line prefix1 regressions. */
        for (size_t i = 1u; i < m; i++) {
            if (pts[i] < pts[i - 1u] || pts[i] > wm->n) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
        }
    }
    return 0;
}

int wm_range_count_many(struct wm_cursor *c, const struct wm_interval *iv, size_t k,
                        uint32_t lo, uint32_t hi, uint64_t *counts)
{
    if (c == NULL || counts == NULL || (k > 0u && iv == NULL)) {
        if (c != NULL)
            wm_set_err(c, WM_E_ARG, 0);
        return -1;
    }
    if (k == 0u)
        return 0;
    const struct wm_index *wm = c->wm;
    for (size_t i = 0; i < k; i++) {
        if (iv[i].a > iv[i].b || iv[i].b > wm->n || (i > 0u && iv[i].a < iv[i - 1u].b)) {
            wm_set_err(c, WM_E_ARG, 0);
            return -1;
        }
    }
    tilefile_explain_inc_intervals((uint64_t)k);

    uint32_t max_val = UINT32_C(1) << wm->params.wm_bits;
    if (lo > hi || lo >= max_val) {
        memset(counts, 0, k * sizeof *counts);
        return 0;
    }
    uint32_t hi_excl = hi >= max_val - 1u ? max_val : hi + 1u;

    /* Fast path 1: full range [0, max_val) -> interval lengths directly. */
    if (lo == 0u && hi_excl == max_val) {
        for (size_t i = 0; i < k; i++)
            counts[i] = iv[i].b - iv[i].a;
        return 0;
    }

    size_t m = 2u * k;
    if (ensure_cursor_cap(c, m) != 0)
        return -1;

    /* Fast path 2: [0, hi_excl) -> single path less(hi_excl). */
    if (lo == 0u) {
        for (size_t i = 0; i < k; i++) {
            c->pos_b[2u * i] = iv[i].a;
            c->pos_b[2u * i + 1u] = iv[i].b;
            counts[i] = 0u;
        }
        return bfs_one_path(c, c->pos_b, k, hi_excl, 0u, +1, counts);
    }

    /* Fast path 3: [lo, max_val) -> (b - a) - less(lo). */
    if (hi_excl == max_val) {
        for (size_t i = 0; i < k; i++) {
            c->pos_a[2u * i] = iv[i].a;
            c->pos_a[2u * i + 1u] = iv[i].b;
            counts[i] = iv[i].b - iv[i].a;
        }
        return bfs_one_path(c, c->pos_a, k, lo, 0u, -1, counts);
    }

    /* General case: shared-prefix dual-path BFS (lo < hi_excl < max_val). */
    for (size_t i = 0; i < k; i++) {
        c->pos_b[2u * i] = iv[i].a;
        c->pos_b[2u * i + 1u] = iv[i].b;
        counts[i] = 0u;
    }

    uint32_t diff = lo ^ hi_excl;
    unsigned lcp = 0u;
    while (lcp < wm->params.wm_bits && ((diff >> (wm->params.wm_bits - 1u - lcp)) & 1u) == 0u)
        lcp++;

    for (unsigned d = 0u; d < lcp; d++) {
        if (level_rank1_sorted(c, d, c->pos_b, m, c->ranks) != 0)
            return -1;
        uint64_t z = wm->zeros[d];
        unsigned bit = (lo >> (wm->params.wm_bits - 1u - d)) & 1u;
        if (bit == 1u) {
            for (size_t i = 0; i < m; i++)
                c->pos_b[i] = z + c->ranks[i];
        } else {
            for (size_t i = 0; i < m; i++)
                c->pos_b[i] = c->pos_b[i] - c->ranks[i];
        }
        for (size_t i = 1u; i < m; i++) {
            if (c->pos_b[i] < c->pos_b[i - 1u] || c->pos_b[i] > wm->n) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
        }
    }

    /* Split level d = lcp: lo has bit 0, hi_excl has bit 1 -> ONE rank1 feeds both branches! */
    if (level_rank1_sorted(c, lcp, c->pos_b, m, c->ranks) != 0)
        return -1;
    uint64_t z = wm->zeros[lcp];
    for (size_t i = 0; i < k; i++) {
        uint64_t a = c->pos_b[2u * i], b = c->pos_b[2u * i + 1u];
        uint64_t r1a = c->ranks[2u * i], r1b = c->ranks[2u * i + 1u];
        uint64_t r0a = a - r1a, r0b = b - r1b;
        if (r0b < r0a || r1b < r1a) {
            wm_set_err(c, WM_E_CORRUPT, 0);
            return -1;
        }
        counts[i] = r0b - r0a;
        c->pos_a[2u * i] = r0a;
        c->pos_a[2u * i + 1u] = r0b;
        c->pos_b[2u * i] = z + r1a;
        c->pos_b[2u * i + 1u] = z + r1b;
    }
    for (size_t i = 1u; i < m; i++) {
        if (c->pos_a[i] < c->pos_a[i - 1u] || c->pos_a[i] > wm->n ||
            c->pos_b[i] < c->pos_b[i - 1u] || c->pos_b[i] > wm->n) {
            wm_set_err(c, WM_E_CORRUPT, 0);
            return -1;
        }
    }

    /* True level-synchronous traversal after divergence: advance BOTH lo (pos_a) and hi_excl (pos_b)
     * in one pass per level d = lcp+1 .. wm_bits-1, coalescing reads across both non-overlapping
     * endpoint sets in a single level_rank1_sorted() call per level. */
    for (unsigned d = lcp + 1u; d < wm->params.wm_bits; d++) {
        int a_first = c->pos_a[m - 1u] <= c->pos_b[0];
        if (!a_first && c->pos_b[m - 1u] > c->pos_a[0]) {
            wm_set_err(c, WM_E_CORRUPT, 0);
            return -1;
        }
        if (a_first) {
            memcpy(c->comb_pos, c->pos_a, m * sizeof(uint64_t));
            memcpy(c->comb_pos + m, c->pos_b, m * sizeof(uint64_t));
        } else {
            memcpy(c->comb_pos, c->pos_b, m * sizeof(uint64_t));
            memcpy(c->comb_pos + m, c->pos_a, m * sizeof(uint64_t));
        }
        if (level_rank1_sorted(c, d, c->comb_pos, 2u * m, c->comb_ranks) != 0)
            return -1;
        const uint64_t *ra = a_first ? c->comb_ranks : c->comb_ranks + m;
        const uint64_t *rb = a_first ? c->comb_ranks + m : c->comb_ranks;
        uint64_t zd = wm->zeros[d];
        unsigned bit_a = (lo >> (wm->params.wm_bits - 1u - d)) & 1u;
        unsigned bit_b = (hi_excl >> (wm->params.wm_bits - 1u - d)) & 1u;

        /* Update upper-bound branch (+1) first, then lower-bound branch (-1). */
        if (bit_b == 1u) {
            for (size_t i = 0; i < k; i++) {
                uint64_t a = c->pos_b[2u * i], b = c->pos_b[2u * i + 1u];
                uint64_t r1a = rb[2u * i], r1b = rb[2u * i + 1u];
                uint64_t r0a = a - r1a, r0b = b - r1b;
                if (r0b < r0a || r1b < r1a) {
                    wm_set_err(c, WM_E_CORRUPT, 0);
                    return -1;
                }
                counts[i] += r0b - r0a;
                c->pos_b[2u * i] = zd + r1a;
                c->pos_b[2u * i + 1u] = zd + r1b;
            }
        } else {
            for (size_t i = 0; i < m; i++)
                c->pos_b[i] = c->pos_b[i] - rb[i];
        }

        if (bit_a == 1u) {
            for (size_t i = 0; i < k; i++) {
                uint64_t a = c->pos_a[2u * i], b = c->pos_a[2u * i + 1u];
                uint64_t r1a = ra[2u * i], r1b = ra[2u * i + 1u];
                uint64_t r0a = a - r1a, r0b = b - r1b;
                if (r0b < r0a || r1b < r1a || r0b - r0a > counts[i]) {
                    wm_set_err(c, WM_E_CORRUPT, 0);
                    return -1;
                }
                counts[i] -= r0b - r0a;
                c->pos_a[2u * i] = zd + r1a;
                c->pos_a[2u * i + 1u] = zd + r1b;
            }
        } else {
            for (size_t i = 0; i < m; i++)
                c->pos_a[i] = c->pos_a[i] - ra[i];
        }

        for (size_t i = 1u; i < m; i++) {
            if (c->pos_a[i] < c->pos_a[i - 1u] || c->pos_a[i] > wm->n ||
                c->pos_b[i] < c->pos_b[i - 1u] || c->pos_b[i] > wm->n) {
                wm_set_err(c, WM_E_CORRUPT, 0);
                return -1;
            }
        }
    }
    return 0;
}

int wm_range_count(struct wm_cursor *c, uint64_t a, uint64_t b, uint32_t lo, uint32_t hi, uint64_t *out)
{
    if (out == NULL) {
        if (c != NULL)
            wm_set_err(c, WM_E_ARG, 0);
        return -1;
    }
    struct wm_interval iv = {a, b};
    return wm_range_count_many(c, &iv, 1u, lo, hi, out);
}

int wm_access(struct wm_cursor *c, uint64_t pos, uint16_t *bucket_out)
{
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
        if (wm->cache != NULL) {
            uint64_t chk = ln / WM_CHUNK_LINES;
            struct blkcache_entry *ent = NULL;
            if (wm_fetch_chunk_cached(c, d, chk, &ent) != 0)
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

/* Extracts bucket[a..b) in ascending position order using sorted coalesced reads per level.
 * Each element i in [0, m) tracks its current position cur_pos[i] and original index perm[i].
 * Stable-partitioning (cur_pos, perm) by bit 0 then bit 1 at every level preserves ascending
 * cur_pos order across ALL elements, so level d reads coalesced sorted lines! */
int wm_extract(struct wm_cursor *c, uint64_t a, uint64_t b, uint16_t *out)
{
    if (c == NULL || (b > a && out == NULL) || a > b || b > c->wm->n || b - a > WM_EXTRACT_MAX) {
        if (c != NULL)
            wm_set_err(c, WM_E_ARG, 0);
        return -1;
    }
    size_t m = (size_t)(b - a);
    if (m == 0u)
        return 0;
    tilefile_explain_inc_wm_extracts(1u);
    const struct wm_index *wm = c->wm;
    if (ensure_cursor_cap(c, m) != 0)
        return -1;

    uint16_t stack_perm_cur[64], stack_perm_nxt[64];
    unsigned char stack_bits[64];
    int heap_scratch = m > 64u;
    uint16_t *perm_cur = heap_scratch ? malloc(m * sizeof *perm_cur) : stack_perm_cur;
    uint16_t *perm_nxt = heap_scratch ? malloc(m * sizeof *perm_nxt) : stack_perm_nxt;
    unsigned char *bits = heap_scratch ? malloc(m) : stack_bits;
    if (perm_cur == NULL || perm_nxt == NULL || bits == NULL) {
        if (heap_scratch) {
            free(perm_cur);
            free(perm_nxt);
            free(bits);
        }
        wm_set_err(c, WM_E_NOMEM, 0);
        return -1;
    }

    for (size_t i = 0; i < m; i++) {
        c->pos_a[i] = a + (uint64_t)i;
        perm_cur[i] = (uint16_t)i;
        out[i] = 0u;
    }

    const uint64_t max_lines = (WM_IO_MAX / WM_LINE_BYTES) - WM_CHUNK_LINES;
    uint64_t *cur_p = c->pos_a;
    uint64_t *nxt_p = c->pos_b;

    int rc = 0;
    uint64_t ranks_done = 0u;
    for (unsigned d = 0; d < wm->params.wm_bits; d++) {
        uint64_t ones = wm->n - wm->zeros[d];
        size_t zero_cnt = 0;

        if (wm->cache != NULL) {
            struct blkcache_entry *prefetched = NULL;
            uint64_t prefetched_chk = UINT64_MAX;
            size_t i = 0;
            while (i < m) {
                if (cur_p[i] >= wm->n || (i > 0u && cur_p[i] <= cur_p[i - 1u])) {
                    blkcache_release(prefetched);
                    wm_set_err(c, WM_E_CORRUPT, 0);
                    rc = -1;
                    goto done;
                }
                uint64_t chk = (cur_p[i] / WM_LINE_BITS) / WM_CHUNK_LINES;
                size_t chunk_end = i + 1u;
                while (chunk_end < m) {
                    if (cur_p[chunk_end] >= wm->n || cur_p[chunk_end] <= cur_p[chunk_end - 1u]) {
                        blkcache_release(prefetched);
                        wm_set_err(c, WM_E_CORRUPT, 0);
                        rc = -1;
                        goto done;
                    }
                    if ((cur_p[chunk_end] / WM_LINE_BITS) / WM_CHUNK_LINES != chk)
                        break;
                    chunk_end++;
                }

                struct blkcache_entry *ent = NULL;
                if (prefetched != NULL && prefetched_chk == chk) {
                    ent = prefetched;
                    prefetched = NULL;
                    prefetched_chk = UINT64_MAX;
                } else {
                    ent = blkcache_get(wm->cache, wm_cache_key(wm, d, chk));
                }
                if (ent != NULL) {
                    tilefile_explain_inc_cache_hits(1u);
                    const struct wm_line *lines = (const struct wm_line *)blkcache_data(ent);
                    uint64_t cl0 = chk * WM_CHUNK_LINES;
                    for (size_t k = i; k < chunk_end; k++) {
                        uint64_t p = cur_p[k];
                        uint64_t ln = p / WM_LINE_BITS;
                        unsigned off = (unsigned)(p - ln * WM_LINE_BITS);
                        const struct wm_line *L = &lines[ln - cl0];
                        unsigned bit = (unsigned)((L->w[off >> 6] >> (off & 63u)) & 1u);
                        uint64_t r1 = rank1_in_line(L, off);
                        ranks_done++;
                        if (r1 > p || r1 > ones || p - r1 > wm->zeros[d]) {
                            blkcache_release(ent);
                            blkcache_release(prefetched);
                            wm_set_err(c, WM_E_CORRUPT, 0);
                            rc = -1;
                            goto done;
                        }
                        bits[k] = (unsigned char)bit;
                        c->ranks[k] = r1;
                        size_t orig = perm_cur[k];
                        out[orig] = (uint16_t)(((unsigned)out[orig] << 1u) | bit);
                        if (bit == 0u)
                            zero_cnt++;
                    }
                    blkcache_release(ent);
                    i = chunk_end;
                    continue;
                }

                uint64_t chk_lo = chk;
                uint64_t chk_hi = chk;
                uint64_t batch_hi = (cur_p[chunk_end - 1u] / WM_LINE_BITS) + 1u;
                uint64_t aligned_lo = chk_lo * WM_CHUNK_LINES;
                size_t j = chunk_end;
                while (j < m) {
                    if (cur_p[j] >= wm->n || cur_p[j] <= cur_p[j - 1u]) {
                        blkcache_release(prefetched);
                        wm_set_err(c, WM_E_CORRUPT, 0);
                        rc = -1;
                        goto done;
                    }
                    uint64_t ln = cur_p[j] / WM_LINE_BITS;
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
                        struct blkcache_entry *probe = blkcache_get(wm->cache, wm_cache_key(wm, d, nchk));
                        if (probe != NULL) {
                            blkcache_release(prefetched);
                            prefetched = probe;
                            prefetched_chk = nchk;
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
                size_t bytes = (size_t)(rd_hi - rd_lo) * WM_LINE_BYTES;
                if (bytes > WM_IO_MAX) {
                    blkcache_release(prefetched);
                    wm_set_err_at(c, WM_E_CORRUPT, 0, "chunk read exceeds WM_IO_MAX",
                                  (uint64_t)d * wm->cpl + chk_lo, 1);
                    rc = -1;
                    goto done;
                }
                if (wm_ensure_io(c) != 0) {
                    blkcache_release(prefetched);
                    wm_set_err(c, WM_E_NOMEM, ENOMEM);
                    rc = -1;
                    goto done;
                }
                enum wm_err read_err = WM_OK;
                int read_errno = 0;
                uint64_t rd_off = wm->lvl_off[d] + rd_lo * WM_LINE_BYTES;
                if (wm_read_src(wm, c->io, bytes, rd_off, &read_err, &read_errno) != 0) {
                    blkcache_release(prefetched);
                    wm_set_err_at(c, read_err, read_errno,
                                  read_err == WM_E_IO ? "pread I/O error" : "truncated wavelet-matrix read",
                                  rd_off, 1);
                    rc = -1;
                    goto done;
                }
                c->io_reads++;
                tilefile_explain_inc_chunk_reads(1u);
                if (c->last_level >= 0 && (int)d < c->last_level)
                    c->level_regressions++;
                c->last_level = (int)d;

                uint64_t running = chunk_prefix1(wm, d, chk_lo);
                uint64_t adv_off = 0u, adv_end = 0u;
                size_t k = i;
                for (uint64_t cidx = chk_lo; cidx <= chk_hi; cidx++) {
                    uint64_t cl0 = cidx * WM_CHUNK_LINES;
                    uint64_t cl1 = cl0 + WM_CHUNK_LINES;
                    if (cl1 > wm->lpl)
                        cl1 = wm->lpl;
                    size_t nlines = (size_t)(cl1 - cl0);
                    struct blkcache_entry *ce = blkcache_alloc(nlines * sizeof(struct wm_line));
                    if (ce == NULL) {
                        blkcache_release(prefetched);
                        wm_set_err(c, WM_E_NOMEM, ENOMEM);
                        rc = -1;
                        goto done;
                    }
                    struct wm_line *lines = (struct wm_line *)blkcache_data_mut(ce);
                    const unsigned char *raw_chunk = c->io + (size_t)(cl0 - rd_lo) * WM_LINE_BYTES;
                    if (wm_verify_chunk_into(c, d, cidx, raw_chunk, lines, &running) != 0) {
                        blkcache_release(ce);
                        blkcache_release(prefetched);
                        rc = -1;
                        goto done;
                    }
                    while (k < j && (cur_p[k] / WM_LINE_BITS) < cl1) {
                        uint64_t p = cur_p[k];
                        uint64_t ln = p / WM_LINE_BITS;
                        unsigned off = (unsigned)(p - ln * WM_LINE_BITS);
                        const struct wm_line *L = &lines[ln - cl0];
                        unsigned bit = (unsigned)((L->w[off >> 6] >> (off & 63u)) & 1u);
                        uint64_t r1 = rank1_in_line(L, off);
                        ranks_done++;
                        if (r1 > p || r1 > ones || p - r1 > wm->zeros[d]) {
                            blkcache_release(ce);
                            blkcache_release(prefetched);
                            wm_set_err(c, WM_E_CORRUPT, 0);
                            rc = -1;
                            goto done;
                        }
                        bits[k] = (unsigned char)bit;
                        c->ranks[k] = r1;
                        size_t orig = perm_cur[k];
                        out[orig] = (uint16_t)(((unsigned)out[orig] << 1u) | bit);
                        if (bit == 0u)
                            zero_cnt++;
                        k++;
                    }
                    int admitted = 0;
                    (void)blkcache_put(wm->cache, wm_cache_key(wm, d, cidx), ce, 0, &admitted);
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
                i = j;
            }
            blkcache_release(prefetched);
        } else {
            /* Coalesced sorted read of bit + rank1 for cur_p[0..m). */
            size_t i = 0;
            while (i < m) {
                if (cur_p[i] >= wm->n) {
                    wm_set_err(c, WM_E_CORRUPT, 0);
                    rc = -1;
                    goto done;
                }
                uint64_t batch_lo = cur_p[i] / WM_LINE_BITS;
                uint64_t batch_hi = batch_lo + 1u;
                uint64_t aligned_lo = (batch_lo / WM_CHUNK_LINES) * WM_CHUNK_LINES;
                size_t j = i + 1u;
                while (j < m) {
                    if (cur_p[j] >= wm->n || cur_p[j] <= cur_p[j - 1u]) {
                        wm_set_err(c, WM_E_CORRUPT, 0);
                        rc = -1;
                        goto done;
                    }
                    uint64_t ln = cur_p[j] / WM_LINE_BITS;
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
                if (read_verified_lines(c, d, batch_lo, batch_hi, &buf_lo) != 0) {
                    rc = -1;
                    goto done;
                }
                uint64_t cached_ln = UINT64_MAX;
                struct wm_line line;
                for (size_t k = i; k < j; k++) {
                    uint64_t p = cur_p[k];
                    uint64_t ln = p / WM_LINE_BITS;
                    unsigned off = (unsigned)(p - ln * WM_LINE_BITS);
                    if (ln != cached_ln) {
                        if (decode_and_check_line(wm, d, ln, c->io + (size_t)(ln - buf_lo) * WM_LINE_BYTES, &line) != 0) {
                            wm_set_err(c, WM_E_CORRUPT, 0);
                            rc = -1;
                            goto done;
                        }
                        cached_ln = ln;
                    }
                    unsigned bit = (unsigned)((line.w[off >> 6] >> (off & 63u)) & 1u);
                    uint64_t r1 = rank1_in_line(&line, off);
                    ranks_done++;
                    if (r1 > p || r1 > ones || p - r1 > wm->zeros[d]) {
                        wm_set_err(c, WM_E_CORRUPT, 0);
                        rc = -1;
                        goto done;
                    }
                    bits[k] = (unsigned char)bit;
                    c->ranks[k] = r1;
                    size_t orig = perm_cur[k];
                    out[orig] = (uint16_t)(((unsigned)out[orig] << 1u) | bit);
                    if (bit == 0u)
                        zero_cnt++;
                }
                i = j;
            }
        }

        if (d + 1u < wm->params.wm_bits) {
            size_t z_idx = 0, o_idx = zero_cnt;
            uint64_t z = wm->zeros[d];
            for (size_t k = 0; k < m; k++) {
                if (bits[k] == 0u) {
                    nxt_p[z_idx] = cur_p[k] - c->ranks[k];
                    perm_nxt[z_idx] = perm_cur[k];
                    z_idx++;
                } else {
                    nxt_p[o_idx] = z + c->ranks[k];
                    perm_nxt[o_idx] = perm_cur[k];
                    o_idx++;
                }
            }
            uint64_t *sp = cur_p;
            cur_p = nxt_p;
            nxt_p = sp;
            uint16_t *sm = perm_cur;
            perm_cur = perm_nxt;
            perm_nxt = sm;
        }
    }

    for (size_t i = 0; i < m; i++) {
        if (out[i] > wm->params.max_bucket) {
            wm_set_err(c, WM_E_CORRUPT, 0);
            rc = -1;
            goto done;
        }
    }

done:
    tilefile_explain_inc_ranks(ranks_done);
    if (heap_scratch) {
        free(perm_cur);
        free(perm_nxt);
        free(bits);
    }
    return rc;
}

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
        if (wm->cache != NULL) {
            if (wm_fetch_chunk_cached(c, d, lo, &ent) != 0)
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
    if (c == NULL || fn == NULL || a > b || b > c->wm->n) {
        if (c != NULL)
            wm_set_err(c, WM_E_ARG, 0);
        return -1;
    }
    if (a == b || lo > hi || lo > c->wm->params.max_bucket)
        return 0;

    uint16_t *batch = malloc(WM_EXTRACT_MAX * sizeof *batch);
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
