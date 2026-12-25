/* for64.c: superblocked Frame-of-Reference 64-key codec declared in for64.h (DESIGN §9.3). */
#include "for64.h"

#include <string.h>

static uint16_t load_le16(const unsigned char *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void store_le16(unsigned char *p, uint16_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
}

static uint32_t load_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t load_le64(const unsigned char *p)
{
    return (uint64_t)load_le32(p) | ((uint64_t)load_le32(p + 4) << 32);
}

static void store_le64(unsigned char *p, uint64_t v)
{
    for (unsigned i = 0; i < 8u; i++)
        p[i] = (unsigned char)(v >> (8u * i));
}

/* Portable C11 bit width of v: 0 for v == 0, else 1..64. */
static unsigned bit_width_u64(uint64_t v)
{
    if (v == 0)
        return 0u;
    unsigned w = 1u;
    if (v >> 32) {
        w += 32u;
        v >>= 32;
    }
    if (v >> 16) {
        w += 16u;
        v >>= 16;
    }
    if (v >> 8) {
        w += 8u;
        v >>= 8;
    }
    if (v >> 4) {
        w += 4u;
        v >>= 4;
    }
    if (v >> 2) {
        w += 2u;
        v >>= 2;
    }
    if (v >> 1)
        w += 1u;
    return w;
}

/* Exact-bounds bit read: reads bw bits (1..64) starting at bitpos inside p[0..plen).
 * Callers ensure bitpos + bw <= 8 * plen, so every touched byte lies in [0, plen). */
static uint64_t get_bits(const unsigned char *p, size_t plen, uint64_t bitpos, unsigned bw)
{
    size_t i = (size_t)(bitpos >> 3);
    unsigned sh = (unsigned)(bitpos & 7u);
    unsigned nb = (sh + bw + 7u) / 8u; /* 1..9 */
    uint64_t v = 0;
    if (i + 8u <= plen) {
        v = load_le64(p + i);
    } else {
        for (unsigned k = 0; k < nb; k++)
            v |= (uint64_t)p[i + k] << (8u * k); /* nb <= plen - i <= 7 here */
    }
    v >>= sh;
    if (nb == 9u)
        v |= (uint64_t)p[i + 8u] << (64u - sh); /* nb == 9 => sh >= 1, so 64 - sh <= 63 */
    return bw == 64u ? v : (v & ((UINT64_C(1) << bw) - 1u));
}

/* Exact-bounds bit write: ORs bw bits (1..64) of val into zero-initialized p[0..plen) at bitpos.
 * Callers ensure bitpos + bw <= 8 * plen and val fits in bw bits. */
static void put_bits(unsigned char *p, size_t plen, uint64_t bitpos, unsigned bw, uint64_t val)
{
    size_t i = (size_t)(bitpos >> 3);
    unsigned sh = (unsigned)(bitpos & 7u);
    unsigned nb = (sh + bw + 7u) / 8u; /* 1..9 */
    (void)plen;
    uint64_t lo = val << sh;
    unsigned lo_bytes = nb < 8u ? nb : 8u;
    for (unsigned k = 0; k < lo_bytes; k++)
        p[i + k] |= (unsigned char)(lo >> (8u * k));
    if (nb == 9u)
        p[i + 8u] |= (unsigned char)(val >> (64u - sh));
}

size_t for64_min_bytes(size_t n)
{
    if (n == 0 || n > FOR64_SUPER)
        return 0;
    size_t nsb = (n + FOR64_BLOCK - 1u) / FOR64_BLOCK;
    return 11u * nsb; /* 2B rel_off + 8B base + 1B bw per sub-block */
}

size_t for64_max_bytes(size_t n)
{
    if (n == 0 || n > FOR64_SUPER)
        return 0;
    size_t nsb = (n + FOR64_BLOCK - 1u) / FOR64_BLOCK;
    return 8u * n + 3u * nsb; /* 2*nsb + 9*nsb + 8*(n - nsb) */
}

int for64_encode_super(const uint64_t *keys, size_t n, unsigned char *dst, size_t dst_cap, size_t *out_len)
{
    if (keys == NULL || dst == NULL || out_len == NULL || n == 0 || n > FOR64_SUPER)
        return -1;
    size_t nsb = (n + FOR64_BLOCK - 1u) / FOR64_BLOCK;
    size_t pos = 2u * nsb;
    if (pos > dst_cap)
        return -1;

    for (size_t j = 0; j < nsb; j++) {
        size_t start = j * FOR64_BLOCK;
        size_t m = n - start < FOR64_BLOCK ? n - start : FOR64_BLOCK;
        if (j > 0 && keys[start] < keys[start - 1u])
            return -1;
        for (size_t i = 1u; i < m; i++) {
            if (keys[start + i] < keys[start + i - 1u])
                return -1;
        }
        uint64_t base = keys[start];
        uint64_t span = keys[start + m - 1u] - base;
        unsigned bw = bit_width_u64(span);
        size_t plen = ((m - 1u) * (size_t)bw + 7u) / 8u;
        if (pos > UINT16_MAX || dst_cap - pos < 9u + plen)
            return -1;

        store_le16(dst + 2u * j, (uint16_t)pos);
        store_le64(dst + pos, base);
        dst[pos + 8u] = (unsigned char)bw;
        unsigned char *packed = dst + pos + 9u;
        if (plen > 0)
            memset(packed, 0, plen);
        if (bw > 0) {
            for (size_t i = 1u; i < m; i++)
                put_bits(packed, plen, (uint64_t)(i - 1u) * (uint64_t)bw, bw, keys[start + i] - base);
        }
        pos += 9u + plen;
    }

    *out_len = pos;
    return 0;
}

static int for64_parse_super(const unsigned char *src, size_t len, size_t n, uint64_t *out,
                             uint64_t *first_out, uint64_t *last_out)
{
    if (src == NULL || n == 0 || n > FOR64_SUPER)
        return -1;
    size_t nsb = (n + FOR64_BLOCK - 1u) / FOR64_BLOCK;
    size_t expected = 2u * nsb;
    if (len < expected)
        return -1;

    uint64_t first_key = 0;
    uint64_t prev_key = 0;
    for (size_t j = 0; j < nsb; j++) {
        size_t start = j * FOR64_BLOCK;
        size_t m = n - start < FOR64_BLOCK ? n - start : FOR64_BLOCK;
        if ((size_t)load_le16(src + 2u * j) != expected)
            return -1;
        if (len - expected < 9u)
            return -1;
        uint64_t base = load_le64(src + expected);
        unsigned bw = src[expected + 8u];
        if (bw > 64u || (m == 1u && bw != 0u))
            return -1;
        size_t plen = ((m - 1u) * (size_t)bw + 7u) / 8u;
        if (len - expected - 9u < plen)
            return -1;
        if (j > 0 && base < prev_key)
            return -1;
        if (j == 0)
            first_key = base;

        if (out != NULL)
            out[start] = base;
        uint64_t prev_delta = 0;
        const unsigned char *packed = src + expected + 9u;
        if (bw == 0u) {
            if (out != NULL) {
                for (size_t i = 1u; i < m; i++)
                    out[start + i] = base;
            }
            prev_key = base;
        } else {
            for (size_t i = 1u; i < m; i++) {
                uint64_t d = get_bits(packed, plen, (uint64_t)(i - 1u) * (uint64_t)bw, bw);
                if (d < prev_delta || d > UINT64_MAX - base)
                    return -1;
                if (out != NULL)
                    out[start + i] = base + d;
                prev_delta = d;
            }
            if (bit_width_u64(prev_delta) != bw)
                return -1; /* non-canonical over-wide bit width */
            unsigned used_bits = (unsigned)(((m - 1u) * (size_t)bw) & 7u);
            if (used_bits != 0u && (packed[plen - 1u] >> used_bits) != 0u)
                return -1; /* non-zero trailing padding bits */
            prev_key = base + prev_delta;
        }
        expected += 9u + plen;
    }

    if (expected != len)
        return -1;
    if (first_out != NULL)
        *first_out = first_key;
    if (last_out != NULL)
        *last_out = prev_key;
    return 0;
}

int for64_decode_super(const unsigned char *src, size_t len, size_t n, uint64_t *out)
{
    if (out == NULL)
        return -1;
    return for64_parse_super(src, len, n, out, NULL, NULL);
}

int for64_validate_super(const unsigned char *src, size_t len, size_t n, uint64_t *first_out, uint64_t *last_out)
{
    return for64_parse_super(src, len, n, NULL, first_out, last_out);
}

int for64_decode_subblock(const unsigned char *src, size_t len, size_t n, size_t sub_idx,
                          uint64_t out[FOR64_BLOCK], size_t *m_out)
{
    if (src == NULL || out == NULL || n == 0 || n > FOR64_SUPER)
        return -1;
    size_t nsb = (n + FOR64_BLOCK - 1u) / FOR64_BLOCK;
    if (sub_idx >= nsb || len < 2u * nsb)
        return -1;
    size_t start = sub_idx * FOR64_BLOCK;
    size_t m = n - start < FOR64_BLOCK ? n - start : FOR64_BLOCK;
    size_t off = (size_t)load_le16(src + 2u * sub_idx);
    if ((sub_idx == 0u && off != 2u * nsb) || off < 2u * nsb || off > len || len - off < 9u)
        return -1;
    uint64_t base = load_le64(src + off);
    unsigned bw = src[off + 8u];
    if (bw > 64u || (m == 1u && bw != 0u))
        return -1;
    size_t plen = ((m - 1u) * (size_t)bw + 7u) / 8u;
    if (len - off - 9u < plen)
        return -1;
    size_t sb_end = off + 9u + plen;
    size_t want_end = (sub_idx + 1u == nsb) ? len : (size_t)load_le16(src + 2u * (sub_idx + 1u));
    if (sb_end != want_end)
        return -1;

    out[0] = base;
    const unsigned char *packed = src + off + 9u;
    if (bw == 0u) {
        for (size_t i = 1u; i < m; i++)
            out[i] = base;
    } else {
        for (size_t i = 1u; i < m; i++) {
            uint64_t d = get_bits(packed, plen, (uint64_t)(i - 1u) * (uint64_t)bw, bw);
            if (d > UINT64_MAX - base)
                return -1;
            out[i] = base + d;
        }
    }
    if (m_out != NULL)
        *m_out = m;
    return 0;
}

uint64_t for64_subblock_base(const unsigned char *src, size_t sub_idx)
{
    return load_le64(src + load_le16(src + 2u * sub_idx));
}

int for64_lower_bound(const unsigned char *src, size_t len, size_t n, size_t lo, size_t hi,
                      uint64_t value, size_t *idx_out, uint64_t *probes_out)
{
    if (src == NULL || idx_out == NULL || n == 0 || n > FOR64_SUPER)
        return -1;
    if (hi > n)
        hi = n;
    if (lo >= hi) {
        *idx_out = hi;
        return 0;
    }
    size_t nsb = (n + FOR64_BLOCK - 1u) / FOR64_BLOCK;
    if (len < 2u * nsb)
        return -1;

    size_t sb_lo = lo / FOR64_BLOCK;
    size_t sb_hi = (hi - 1u) / FOR64_BLOCK;
    uint64_t probes = 0u;

    /* Find first sub-block sl in [sb_lo, sb_hi] whose base >= value (safe for duplicate runs). */
    size_t sl = sb_lo, sr = sb_hi + 1u;
    while (sl < sr) {
        size_t mid = sl + (sr - sl) / 2u;
        size_t off = (size_t)load_le16(src + 2u * mid);
        if ((mid == 0u && off != 2u * nsb) || off < 2u * nsb || off > len || len - off < 9u)
            return -1;
        uint64_t base = load_le64(src + off);
        probes++;
        if (base < value)
            sl = mid + 1u;
        else
            sr = mid;
    }
    if (sl == sb_lo) {
        /* Validate sb_lo header/length so malformed or truncated sub-blocks are never accepted. */
        size_t m0 = n - sb_lo * FOR64_BLOCK < FOR64_BLOCK ? n - sb_lo * FOR64_BLOCK : FOR64_BLOCK;
        size_t off0 = (size_t)load_le16(src + 2u * sb_lo);
        if ((sb_lo == 0u && off0 != 2u * nsb) || off0 < 2u * nsb || off0 > len || len - off0 < 9u)
            return -1;
        unsigned bw0 = src[off0 + 8u];
        if (bw0 > 64u || (m0 == 1u && bw0 != 0u))
            return -1;
        size_t plen0 = ((m0 - 1u) * (size_t)bw0 + 7u) / 8u;
        if (len - off0 - 9u < plen0)
            return -1;
        size_t want_end0 = (sb_lo + 1u == nsb) ? len : (size_t)load_le16(src + 2u * (sb_lo + 1u));
        if (off0 + 9u + plen0 != want_end0)
            return -1;
        /* Every key in [lo, hi) is >= base[sb_lo] >= value: 0 sub-blocks decoded! */
        if (probes_out != NULL)
            *probes_out += probes;
        *idx_out = lo;
        return 0;
    }

    /* Candidate lies in sub-block j = sl - 1 (handles duplicate runs crossing j -> j + 1).
     * Binary-search the packed bw-bit deltas in-place (<= 6 get_bits calls, 0 64-key unpack). */
    size_t j = sl - 1u;
    size_t j_start = j * FOR64_BLOCK;
    size_t m = n - j_start < FOR64_BLOCK ? n - j_start : FOR64_BLOCK;
    size_t j_end = j_start + m;
    size_t off = (size_t)load_le16(src + 2u * j);
    if ((j == 0u && off != 2u * nsb) || off < 2u * nsb || off > len || len - off < 9u)
        return -1;
    uint64_t base = load_le64(src + off);
    unsigned bw = src[off + 8u];
    if (bw > 64u || (m == 1u && bw != 0u))
        return -1;
    size_t plen = ((m - 1u) * (size_t)bw + 7u) / 8u;
    if (len - off - 9u < plen)
        return -1;
    size_t want_end = (j + 1u == nsb) ? len : (size_t)load_le16(src + 2u * (j + 1u));
    if (off + 9u + plen != want_end)
        return -1;

    size_t l = lo > j_start ? lo - j_start : 0u;
    size_t r = hi < j_end ? hi - j_start : m;
    if (bw == 0u) {
        probes++;
        if (base < value)
            l = r;
    } else {
        const unsigned char *packed = src + off + 9u;
        while (l < r) {
            size_t mid = l + (r - l) / 2u;
            uint64_t k = base;
            if (mid > 0u) {
                uint64_t d = get_bits(packed, plen, (uint64_t)(mid - 1u) * (uint64_t)bw, bw);
                if (d > UINT64_MAX - base)
                    return -1;
                k = base + d;
            }
            probes++;
            if (k < value)
                l = mid + 1u;
            else
                r = mid;
        }
    }
    if (probes_out != NULL)
        *probes_out += probes;
    if (j_start + l < j_end)
        *idx_out = j_start + l;
    else
        *idx_out = sl <= sb_hi ? sl * FOR64_BLOCK : hi;
    return 0;
}
