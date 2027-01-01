/* fuzz_wm.c: libFuzzer target 3 — fuzzes Wavelet Matrix open + its query APIs (range_count, many, total,
 * partition, histogram_window, access, select, extract, spans of time, range_positions) with a
 * CRC-repairing LLVMFuzzerCustomMutator AND a naive bit-by-bit reference oracle (DESIGN §12.9).
 * catches: WM header/table/chunk parser OOB/UB, CRC-mismatch bypasses, rank/select/range/histogram
 * divergence from naive bit-by-bit semantics, or corrupt chunks escaping wm_extract. */
#define _POSIX_C_SOURCE 200809L

#include "fuzz_targets.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "import.h"
#include "tilefile.h"
#include "wm.h"

#define FUZZ_WM_CTRL_LEN 24u
#define FUZZ_WM_ORACLE_MAX_N 4096u

static uint64_t g_wm_open_hits;

uint64_t fuzz_wm_open_hits(void)
{
    return g_wm_open_hits;
}

static void fuzz_abort(void)
{
    abort();
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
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
        x = 0x9e3779b9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void repair_wm_section(uint8_t *buf, size_t size, uint8_t *ctrl_out, int fix_struct)
{
    if (size < WM_HEADER_SIZE || memcmp(buf, WM_MAGIC, 8) != 0)
        return;
    uint64_t n = le64(buf + 16);
    uint32_t max_b = le32(buf + 48);
    if (n == 0u || max_b > 65535u)
        return;
    uint32_t wm_bits = bit_width_u32(max_b);
    uint64_t lpl = n / WM_LINE_BITS + 1u;
    if (wm_section_bytes(n, wm_bits) != (uint64_t)size)
        return;
    if (le64(buf + 24) != lpl) {
        if (!fix_struct)
            return;
        put64(buf + 24, lpl);
    }
    uint64_t cpl = (lpl + WM_CHUNK_LINES - 1u) / WM_CHUNK_LINES;
    uint64_t lvl_bytes = lpl * WM_LINE_BYTES;
    uint64_t tot_chks = (uint64_t)wm_bits * cpl;
    uint64_t crc_off = WM_HEADER_SIZE + (uint64_t)wm_bits * lvl_bytes;
    uint64_t ones_off = crc_off + tot_chks * 4u;
    if (crc_off > (uint64_t)size || ones_off > (uint64_t)size || ones_off + tot_chks * 2u != (uint64_t)size)
        return;

    if (fix_struct) {
        for (uint32_t d = 0u; d < wm_bits; d++) {
            uint64_t loff = WM_HEADER_SIZE + (uint64_t)d * lvl_bytes;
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
            put64(buf + 64u + 8u * d, n >= running ? n - running : 0u);
        }
    }
    for (uint32_t d = 0u; d < wm_bits; d++) {
        uint64_t loff = WM_HEADER_SIZE + (uint64_t)d * lvl_bytes;
        for (uint64_t chk = 0u; chk < cpl; chk++) {
            uint64_t fl = chk * WM_CHUNK_LINES;
            uint64_t nl = lpl - fl < WM_CHUNK_LINES ? lpl - fl : WM_CHUNK_LINES;
            uint32_t cc = (uint32_t)crc32(0u, buf + loff + fl * WM_LINE_BYTES, (uInt)(nl * WM_LINE_BYTES));
            put32(buf + crc_off + ((uint64_t)d * cpl + chk) * 4u, cc);
        }
    }
    if (ctrl_out != NULL) {
        uint32_t wmc = (uint32_t)crc32(0u, buf, WM_HEADER_SIZE);
        wmc = (uint32_t)crc32(wmc, buf + crc_off, (uInt)(size - (size_t)crc_off));
        put32(ctrl_out + 16, wmc);
    }
}

extern size_t LLVMFuzzerMutate(uint8_t *Data, size_t Size, size_t MaxSize);

size_t LLVMFuzzerCustomMutator(uint8_t *Data, size_t Size, size_t MaxSize, unsigned int Seed)
{
    uint32_t rng = (uint32_t)Seed ^ 0x243f6a88u;
    uint32_t roll = prng_next(&rng) % 100u;
    int has_ctrl = Size >= FUZZ_WM_CTRL_LEN + WM_HEADER_SIZE && memcmp(Data + FUZZ_WM_CTRL_LEN, WM_MAGIC, 8) == 0;
    int is_raw = !has_ctrl && Size >= WM_HEADER_SIZE && memcmp(Data, WM_MAGIC, 8) == 0;

    /* Promote raw seeds into ctrl-prefixed inputs so wm_crc/t_step/query bytes are mutated too. */
    if (is_raw && Size + FUZZ_WM_CTRL_LEN <= MaxSize && roll < 30u) {
        memmove(Data + FUZZ_WM_CTRL_LEN, Data, Size);
        memset(Data, 0, FUZZ_WM_CTRL_LEN);
        Size += FUZZ_WM_CTRL_LEN;
        has_ctrl = 1;
        is_raw = 0;
        repair_wm_section(Data + FUZZ_WM_CTRL_LEN, Size - FUZZ_WM_CTRL_LEN, Data, 0);
    }

    if ((has_ctrl || is_raw) && roll < 70u) {
        size_t base = has_ctrl ? FUZZ_WM_CTRL_LEN : 0u;
        size_t plen = Size - base;
        if (has_ctrl && (prng_next(&rng) & 1u) != 0u) {
            size_t ci = prng_next(&rng) % FUZZ_WM_CTRL_LEN;
            Data[ci] ^= (uint8_t)(1u << (prng_next(&rng) & 7u));
        }
        unsigned flips = 1u + (prng_next(&rng) % 4u);
        for (unsigned f = 0u; f < flips; f++) {
            size_t pos = base + (prng_next(&rng) % plen);
            Data[pos] ^= (uint8_t)(1u << (prng_next(&rng) & 7u));
        }
        if (roll < 56u)
            repair_wm_section(Data + base, plen, has_ctrl ? Data : NULL, (prng_next(&rng) & 1u) != 0u);
        return Size;
    }
    size_t nsz = LLVMFuzzerMutate(Data, Size, MaxSize);
    if (roll < 82u) {
        if (nsz >= FUZZ_WM_CTRL_LEN + WM_HEADER_SIZE && memcmp(Data + FUZZ_WM_CTRL_LEN, WM_MAGIC, 8) == 0)
            repair_wm_section(Data + FUZZ_WM_CTRL_LEN, nsz - FUZZ_WM_CTRL_LEN, Data, (roll & 1u) != 0u);
        else if (nsz >= WM_HEADER_SIZE && memcmp(Data, WM_MAGIC, 8) == 0)
            repair_wm_section(Data, nsz, NULL, (roll & 1u) != 0u);
    }
    return nsz;
}
#endif /* GPSTILES_LIBFUZZER */

/* Naive independent bit-by-bit WM validator & decoder for n <= FUZZ_WM_ORACLE_MAX_N.
 * Returns 1 and fills buckets[0..n) iff EVERY chunk CRC, line prefix1, unused tail bit, and
 * chunk_ones across all levels is 100% valid; returns 0 if any interior chunk is corrupt. */
static int naive_decode_wm(const uint8_t *buf, size_t size, uint64_t n, uint32_t wm_bits, uint16_t *buckets_out)
{
    if (n == 0u || n > FUZZ_WM_ORACLE_MAX_N || wm_bits == 0u || wm_bits > WM_MAX_BITS)
        return 0;
    uint64_t lpl = n / WM_LINE_BITS + 1u;
    uint64_t cpl = (lpl + WM_CHUNK_LINES - 1u) / WM_CHUNK_LINES;
    uint64_t lvl_bytes = lpl * WM_LINE_BYTES;
    uint64_t tot_chks = (uint64_t)wm_bits * cpl;
    uint64_t crc_off = WM_HEADER_SIZE + (uint64_t)wm_bits * lvl_bytes;
    uint64_t ones_off = crc_off + tot_chks * 4u;
    if (ones_off + tot_chks * 2u != (uint64_t)size)
        return 0;

    uint64_t zeros[WM_MAX_BITS];
    for (uint32_t d = 0u; d < wm_bits; d++)
        zeros[d] = le64(buf + 64u + 8u * d);

    /* Validate every chunk & line first. */
    for (uint32_t d = 0u; d < wm_bits; d++) {
        uint64_t loff = WM_HEADER_SIZE + (uint64_t)d * lvl_bytes;
        uint64_t running = 0u;
        for (uint64_t chk = 0u; chk < cpl; chk++) {
            uint64_t fl = chk * WM_CHUNK_LINES;
            uint64_t nl = lpl - fl < WM_CHUNK_LINES ? lpl - fl : WM_CHUNK_LINES;
            uint32_t want_crc = le32(buf + crc_off + ((uint64_t)d * cpl + chk) * 4u);
            uint16_t want_ones = le16(buf + ones_off + ((uint64_t)d * cpl + chk) * 2u);
            if ((uint32_t)crc32(0u, buf + loff + fl * WM_LINE_BYTES, (uInt)(nl * WM_LINE_BYTES)) != want_crc)
                return 0;
            uint64_t cpc = 0u;
            for (uint64_t li = 0u; li < nl; li++) {
                uint64_t abs_l = fl + li;
                const uint8_t *lp = buf + loff + abs_l * WM_LINE_BYTES;
                if (le64(lp) != running)
                    return 0;
                uint64_t base = abs_l * WM_LINE_BITS;
                uint64_t nb = base < n ? (n - base < WM_LINE_BITS ? n - base : WM_LINE_BITS) : 0u;
                for (unsigned k = 0u; k < 7u; k++) {
                    uint64_t w = le64(lp + 8u + 8u * k);
                    uint64_t ws = (uint64_t)k * 64u;
                    if (ws >= nb) {
                        if (w != 0u)
                            return 0;
                    } else if (nb - ws < 64u) {
                        if ((w & ~((UINT64_C(1) << (unsigned)(nb - ws)) - 1u)) != 0u)
                            return 0;
                    }
                    uint64_t pc = (uint64_t)wm_popcount64(w);
                    running += pc;
                    cpc += pc;
                }
            }
            if (cpc != want_ones)
                return 0;
        }
        if (running != n - zeros[d])
            return 0;
    }

    /* Decode each position pos in [0, n) bit-by-bit through all wm_bits levels. */
    for (uint64_t pos0 = 0u; pos0 < n; pos0++) {
        uint64_t p = pos0;
        uint32_t val = 0u;
        for (uint32_t d = 0u; d < wm_bits; d++) {
            uint64_t loff = WM_HEADER_SIZE + (uint64_t)d * lvl_bytes;
            uint64_t ln = p / WM_LINE_BITS;
            unsigned off = (unsigned)(p % WM_LINE_BITS);
            const uint8_t *lp = buf + loff + ln * WM_LINE_BYTES;
            uint64_t r1 = le64(lp);
            unsigned wi = off >> 6;
            unsigned bi = off & 63u;
            for (unsigned k = 0u; k < wi; k++)
                r1 += (uint64_t)wm_popcount64(le64(lp + 8u + 8u * k));
            uint64_t w = le64(lp + 8u + 8u * wi);
            if (bi > 0u)
                r1 += (uint64_t)wm_popcount64(w & ((UINT64_C(1) << bi) - 1u));
            unsigned bit = (unsigned)((w >> bi) & 1u);
            val = (val << 1) | bit;
            p = bit ? (zeros[d] + r1) : (p - r1);
        }
        buckets_out[pos0] = (uint16_t)val;
    }
    return 1;
}

struct range_pos_ctx {
    const uint16_t *oracle;
    uint64_t lo_pos;
    uint64_t hi_pos;
    uint32_t lo_b;
    uint32_t hi_b;
    uint64_t seen;
    uint64_t prev_pos;
    int have_prev;
};

static int range_pos_cb(uint64_t pos, uint16_t bucket, void *vctx)
{
    struct range_pos_ctx *c = vctx;
    if (pos < c->lo_pos || pos >= c->hi_pos || bucket < c->lo_b || bucket > c->hi_b)
        fuzz_abort();
    if (c->have_prev && pos <= c->prev_pos)
        fuzz_abort();
    if (c->oracle != NULL && c->oracle[pos] != bucket)
        fuzz_abort();
    c->prev_pos = pos;
    c->have_prev = 1;
    c->seen++;
    return c->seen >= 64u ? 1 : 0; /* test early stop cleanly */
}

static void exercise_wm_queries(const struct wm_index *wm, const uint8_t ctrl[FUZZ_WM_CTRL_LEN],
                                const uint16_t *oracle, uint64_t n)
{
    struct wm_cursor *c = wm_cursor_new(wm);
    if (c == NULL)
        return;
    const struct wm_params *p = wm_get_params(wm);
    uint32_t dom = (UINT32_C(1) << p->wm_bits) - 1u;
    uint32_t lo = le16(ctrl + 2) & dom;
    uint32_t hi = le16(ctrl + 4) & dom;
    if (lo > hi) {
        uint32_t t = lo;
        lo = hi;
        hi = t;
    }
    uint64_t a = le32(ctrl + 6) % (n + 1u);
    uint64_t b = le32(ctrl + 10) % (n + 1u);
    if (a > b) {
        uint64_t t = a;
        a = b;
        b = t;
    }

    /* 1. wm_range_count */
    uint64_t cnt = 0u;
    int rc = wm_range_count(c, a, b, lo, hi, &cnt);
    if (oracle != NULL) {
        uint64_t want = 0u;
        for (uint64_t i = a; i < b; i++)
            want += (oracle[i] >= lo && oracle[i] <= hi);
        if (rc != 0 || cnt != want)
            fuzz_abort();
    }

    /* 2. wm_range_count_many + wm_range_count_total + wm_range_count_partition */
    uint64_t pts[5];
    pts[0] = a;
    pts[4] = b;
    for (int i = 1; i < 4; i++)
        pts[i] = a + ((b - a) * (uint64_t)i) / 4u;
    struct wm_interval ivs[4];
    for (int i = 0; i < 4; i++)
        ivs[i] = (struct wm_interval){pts[i], pts[i + 1]};
    uint64_t many[4] = {0}, part[4] = {0}, tot = 0u, psum = 0u;
    int r_m = wm_range_count_many(c, ivs, 4u, lo, hi, many);
    int r_t = wm_range_count_total(c, ivs, 4u, lo, hi, &tot);
    int r_p = wm_range_count_partition(c, pts, 4u, lo, hi, part, &psum);
    if (oracle != NULL) {
        if (r_m != 0 || r_t != 0 || r_p != 0 || tot != cnt || psum != cnt)
            fuzz_abort();
        uint64_t s = 0u;
        for (int i = 0; i < 4; i++) {
            if (many[i] != part[i])
                fuzz_abort();
            s += many[i];
        }
        if (s != cnt)
            fuzz_abort();
    }

    /* 3. wm_histogram_window, all prefixes */
    uint32_t max_d = p->wm_bits < 8u ? p->wm_bits : 8u;
    uint32_t depth = (ctrl[14] % max_d) + 1u;
    uint64_t hcnts[256] = {0};
    int r_h = wm_histogram_window(c, ivs, 4u, depth, 0u, depth <= 8u ? UINT32_C(1) << depth : 0u, hcnts);
    if (oracle != NULL) {
        if (r_h != 0)
            fuzz_abort();
        uint64_t want_h[256] = {0};
        uint32_t sh = p->wm_bits - depth;
        for (uint64_t i = a; i < b; i++)
            want_h[oracle[i] >> sh]++;
        if (memcmp(hcnts, want_h, (size_t)(UINT32_C(1) << depth) * sizeof(uint64_t)) != 0)
            fuzz_abort();
    }

    /* 3b. The same for a window of prefixes at any depth. A point outside it must be reported, not dropped. */
    {
        uint32_t wdepth = (ctrl[15] % p->wm_bits) + 1u, wsh = p->wm_bits - wdepth;
        uint32_t first = lo >> wsh, wn = (hi >> wsh) - first + 1u;
        if (wn > 256u)
            wn = 256u;
        uint64_t win[256] = {0}, want_w[256] = {0};
        int r_w = wm_histogram_window(c, ivs, 4u, wdepth, first, wn, win), outside = 0;
        if (oracle != NULL) {
            for (uint64_t i = a; i < b; i++) {
                uint32_t bin = ((uint32_t)oracle[i] >> wsh) - first;
                if (bin < wn)
                    want_w[bin]++;
                else
                    outside = 1;
            }
            if ((r_w != 0) != outside || (r_w == 0 && memcmp(win, want_w, wn * sizeof win[0]) != 0))
                fuzz_abort();
        }
    }

    /* 4. wm_access + wm_select */
    if (n > 0u) {
        uint64_t pos = le32(ctrl + 16) % n;
        uint16_t bkt = 0u;
        int r_a = wm_access(c, pos, &bkt);
        if (oracle != NULL && (r_a != 0 || bkt != oracle[pos]))
            fuzz_abort();
        uint16_t sb = (uint16_t)(le16(ctrl + 20) & dom);
        int found = 0;
        uint64_t spos = 0u;
        uint64_t kth = ctrl[22] % 4u;
        int r_s = wm_select(c, sb, kth, &found, &spos);
        if (oracle != NULL) {
            uint64_t seen = 0u;
            int w_found = 0;
            uint64_t w_pos = 0u;
            for (uint64_t i = 0u; i < n; i++) {
                if (oracle[i] == sb) {
                    if (seen == kth) {
                        w_found = 1;
                        w_pos = i;
                        break;
                    }
                    seen++;
                }
            }
            if (r_s != 0 || found != w_found || (found && spos != w_pos))
                fuzz_abort();
        }
    }

    /* 5. wm_extract (bounded to <= 256) + wm_range_positions */
    uint64_t eb = b - a > 256u ? a + 256u : b;
    uint16_t ex[256];
    int r_e = wm_extract(c, a, eb, ex);
    if (oracle != NULL) {
        if (r_e != 0)
            fuzz_abort();
        if (eb > a && memcmp(ex, oracle + a, (size_t)(eb - a) * sizeof(uint16_t)) != 0)
            fuzz_abort();
    }

    /* 6. wm_extract_many: the same points in three parts, one of them left out, and only those in the window lo..hi */
    const uint64_t third = (eb - a) / 3u;
    const struct wm_interval piece[3] = {{a, a + third}, {a + third, a + 2u * third}, {a + 2u * third + (third > 0u), eb}};
    for (int exact = 0; exact < 2; exact++) {
        const int r_x = wm_extract_many(c, piece, 3u, lo, hi, exact, ex);
        if (oracle == NULL)
            continue;
        if (r_x != 0)
            fuzz_abort();
        size_t at = 0u;
        for (unsigned i = 0u; i < 3u; i++) {
            for (uint64_t at_pos = piece[i].a; at_pos < piece[i].b; at_pos++, at++) {
                const int inside = oracle[at_pos] >= lo && oracle[at_pos] <= hi;
                if (inside != (ex[at] >= lo && ex[at] <= hi) || (inside && exact && ex[at] != oracle[at_pos]))
                    fuzz_abort();
            }
        }
    }

    /* 7. Spans of `every` seconds: each of those points gets a bucket in its own span, and so many of them lie in the first four spans. Here a point's time is its bucket's start. */
    struct wm_time_filter in;
    const int64_t epoch = p->t_epoch, step = p->t_step, begin = epoch + ((int64_t)ctrl[14] - 64) * step / 16, every = 1 + (int64_t)le16(ctrl) * step / 256;
    if (n > 0u && wm_make_filter(p, epoch + lo * step, epoch + hi * step, &in) == 0 && !in.empty) {
        int64_t edges[5];
        uint64_t spans[4] = {0}, want_spans[4] = {0};
        for (int i = 0; i < 5; i++)
            edges[i] = begin + i * every;
        const int r_x = wm_extract_spans(c, piece, 3u, &in, begin, (uint64_t)every, ex, NULL);
        const int r_c = wm_count_spans(c, piece, 3u, &in, edges, 5u, spans);
        if (oracle != NULL && (r_x != 0 || r_c != 0))
            fuzz_abort();
        for (unsigned i = 0u, at = 0u; oracle != NULL && i < 3u; i++) {
            for (uint64_t at_pos = piece[i].a; at_pos < piece[i].b; at_pos++, at++) {
                const int64_t from = epoch + oracle[at_pos] * step - begin, got = epoch + ex[at] * step - begin; /* before `begin` the numbers of the spans are negative */
                const int inside = oracle[at_pos] >= lo && oracle[at_pos] <= hi;
                if (wm_inside(&in, ex[at], 0u) != inside || (inside && (from < 0 ? -1 - (-1 - from) / every : from / every) != (got < 0 ? -1 - (-1 - got) / every : got / every)))
                    fuzz_abort();
                if (inside && from >= 0 && from / every < 4)
                    want_spans[from / every]++;
            }
        }
        if (oracle != NULL && memcmp(spans, want_spans, sizeof spans) != 0)
            fuzz_abort();
    }

    struct range_pos_ctx rp = {
        .oracle = oracle, .lo_pos = a, .hi_pos = b, .lo_b = lo, .hi_b = hi, .seen = 0u, .prev_pos = 0u, .have_prev = 0};
    int r_rp = wm_range_positions(c, a, b, lo, hi, range_pos_cb, &rp);
    if (oracle != NULL) {
        uint64_t want_seen = cnt < 64u ? cnt : 64u;
        if ((r_rp != 0 && r_rp != 1) || rp.seen != want_seen)
            fuzz_abort();
    }

    wm_cursor_free(c);
}

int fuzz_wm_one(const uint8_t *data, size_t size)
{
    tilefile_clear_error();
    tilefile_explain_reset();
    if (size < 8u)
        return 0;

    uint8_t ctrl[FUZZ_WM_CTRL_LEN];
    const uint8_t *pay = data;
    size_t pay_len = size;
    int has_ctrl = 0;
    if (size >= FUZZ_WM_CTRL_LEN + 8u && memcmp(data, WM_MAGIC, 8) != 0) {
        memcpy(ctrl, data, FUZZ_WM_CTRL_LEN);
        pay = data + FUZZ_WM_CTRL_LEN;
        pay_len = size - FUZZ_WM_CTRL_LEN;
        has_ctrl = 1;
    } else {
        memset(ctrl, 0, sizeof ctrl);
    }

    if (pay_len < WM_HEADER_SIZE || pay_len > 131072u)
        return 0;
    unsigned char *exact = malloc(pay_len);
    if (exact == NULL)
        return 0;
    memcpy(exact, pay, pay_len);

    uint64_t n = le64(exact + 16);
    int64_t t_min = (int64_t)le64(exact + 32);
    int64_t t_max = (int64_t)le64(exact + 40);
    uint32_t max_b = le32(exact + 48);
    uint32_t wm_bits = max_b <= 65535u ? bit_width_u32(max_b) : 1u;
    uint32_t t_step = 1u;
    if (t_max >= t_min && max_b > 0u) {
        uint64_t span = (uint64_t)t_max - (uint64_t)t_min;
        uint64_t est = span / (uint64_t)max_b;
        if (est >= 1u && est <= UINT32_MAX)
            t_step = (uint32_t)est;
        /* Allow non-minimal valid t_step from ctrl[20..23] when consistent with span / t_step == max_b. */
        uint32_t cand_step = has_ctrl ? le32(ctrl + 20) : 0u;
        if (cand_step >= 1u && span / (uint64_t)cand_step == (uint64_t)max_b)
            t_step = cand_step;
    } else if (has_ctrl) {
        uint32_t cand_step = le32(ctrl + 20);
        if (cand_step >= 1u)
            t_step = cand_step;
    }
    /* When ctrl prefix is present, take wm_crc from ctrl[16..19] (repaired by mutator on valid paths,
     * left mutated on raw paths so wm_open()'s CRC-mismatch rejection is actively fuzzed!). */
    uint32_t wm_crc = 0u;
    if (has_ctrl) {
        wm_crc = le32(ctrl + 16);
    } else {
        uint64_t lpl = n > 0u ? (n / WM_LINE_BITS + 1u) : 0u;
        uint64_t crc_off = WM_HEADER_SIZE + (uint64_t)wm_bits * lpl * WM_LINE_BYTES;
        if (wm_bits <= WM_MAX_BITS && lpl <= pay_len / WM_LINE_BYTES && crc_off <= pay_len) {
            wm_crc = (uint32_t)crc32(0u, exact, WM_HEADER_SIZE);
            wm_crc = (uint32_t)crc32(wm_crc, exact + crc_off, (uInt)(pay_len - crc_off));
        }
    }

    struct wm_index *wm = NULL;
    enum tilefile_status st =
        wm_open(-1, exact, (uint64_t)pay_len, n, 0u, (uint64_t)pay_len, t_min, t_step, wm_bits, wm_crc, &wm);
    if (st == TILEFILE_OK) {
        g_wm_open_hits++;
        uint16_t *oracle = NULL;
        if (n <= FUZZ_WM_ORACLE_MAX_N) {
            uint16_t *tmp = malloc((size_t)n * sizeof *tmp);
            if (tmp != NULL) {
                if (naive_decode_wm(exact, pay_len, n, wm_bits, tmp))
                    oracle = tmp;
                else
                    free(tmp);
            }
        }
        exercise_wm_queries(wm, ctrl, oracle, n);
        free(oracle);
        wm_close(wm);
    }

    free(exact);
    return 0;
}

#ifdef GPSTILES_LIBFUZZER
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    return fuzz_wm_one(data, size);
}
#endif
