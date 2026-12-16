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

int for64_decode_super(const unsigned char *src, size_t len, size_t n, uint64_t *out)
{
    if (src == NULL || out == NULL || n == 0 || n > FOR64_SUPER)
        return -1;
    size_t nsb = (n + FOR64_BLOCK - 1u) / FOR64_BLOCK;
    size_t expected = 2u * nsb;
    if (len < expected)
        return -1;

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

        out[start] = base;
        uint64_t prev_delta = 0;
        const unsigned char *packed = src + expected + 9u;
        if (bw == 0u) {
            for (size_t i = 1u; i < m; i++)
                out[start + i] = base;
        } else {
            for (size_t i = 1u; i < m; i++) {
                uint64_t d = get_bits(packed, plen, (uint64_t)(i - 1u) * (uint64_t)bw, bw);
                if (d < prev_delta || d > UINT64_MAX - base)
                    return -1;
                out[start + i] = base + d;
                prev_delta = d;
            }
            if (bit_width_u64(prev_delta) != bw)
                return -1; /* non-canonical over-wide bit width */
            unsigned used_bits = (unsigned)(((m - 1u) * (size_t)bw) & 7u);
            if (used_bits != 0u && (packed[plen - 1u] >> used_bits) != 0u)
                return -1; /* non-zero trailing padding bits */
        }
        prev_key = out[start + m - 1u];
        expected += 9u + plen;
    }

    return expected == len ? 0 : -1;
}
