/* Unit and random tests for src/for64.c (TESTING.md §9, step 20): exact-sized ASan buffers,
 * bit-width boundaries (0, 1, 7, 8, 31, 32, 33, 63, 64), UINT64_MAX spans, and strict canonical
 * decoding rejections. */
#include "suites.h"

#include <stdlib.h>
#include <string.h>

#include "for64.h"

static void check_roundtrip_exact(const uint64_t *keys, size_t n)
{
    unsigned char tmp[FOR64_MAX_SUPER_BYTES];
    size_t len = 0;
    CHECK(for64_encode_super(keys, n, tmp, sizeof tmp, &len) == 0);
    CHECK(len >= for64_min_bytes(n) && len <= for64_max_bytes(n));

    /* Exact-sized heap buffers so ASan catches any 1-byte over-read or over-write. */
    unsigned char *exact_enc = malloc(len);
    uint64_t *exact_out = malloc(n * sizeof *exact_out);
    CHECK(exact_enc != NULL && exact_out != NULL);
    size_t len2 = 0;
    CHECK(for64_encode_super(keys, n, exact_enc, len, &len2) == 0);
    CHECK_EQ_U64(len, len2);
    CHECK(memcmp(tmp, exact_enc, len) == 0);
    CHECK(for64_decode_super(exact_enc, len, n, exact_out) == 0);
    for (size_t i = 0; i < n; i++)
        CHECK_EQ_U64(keys[i], exact_out[i]);

    /* Truncated exact-sized buffer must fail without reading out of bounds. */
    if (len > 1u) {
        unsigned char *trunc = malloc(len - 1u);
        CHECK(trunc != NULL);
        memcpy(trunc, exact_enc, len - 1u);
        CHECK(for64_decode_super(trunc, len - 1u, n, exact_out) != 0);
        free(trunc);
    }
    /* Extra trailing byte must fail. */
    unsigned char *extra = malloc(len + 1u);
    CHECK(extra != NULL);
    memcpy(extra, exact_enc, len);
    extra[len] = 0;
    CHECK(for64_decode_super(extra, len + 1u, n, exact_out) != 0);
    free(extra);

    free(exact_enc);
    free(exact_out);
}

static void for64_roundtrip_edges(void)
{
    /* Sizes covering sub-block and superblock boundaries. */
    static const size_t sizes[] = {1u, 2u, 3u, 63u, 64u, 65u, 127u, 128u, 4095u, 4096u};
    static const unsigned widths[] = {0u, 1u, 2u, 7u, 8u, 9u, 15u, 16u, 31u, 32u, 33u, 55u, 63u, 64u};
    uint64_t *keys = malloc(FOR64_SUPER * sizeof *keys);
    CHECK(keys != NULL);

    for (size_t si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
        size_t n = sizes[si];
        /* All identical (bw = 0) at 0 and at UINT64_MAX. */
        for (size_t i = 0; i < n; i++)
            keys[i] = 0u;
        check_roundtrip_exact(keys, n);
        for (size_t i = 0; i < n; i++)
            keys[i] = UINT64_MAX;
        check_roundtrip_exact(keys, n);

        /* Sweep every critical bit width including bw = 64 (full 0..UINT64_MAX span). */
        for (size_t wi = 0; wi < sizeof widths / sizeof widths[0]; wi++) {
            unsigned bw = widths[wi];
            uint64_t max_d = bw == 0u ? 0u : (bw == 64u ? UINT64_MAX : ((UINT64_C(1) << bw) - 1u));
            uint64_t base = bw == 64u ? 0u : (UINT64_C(0x123456789ABCDEF0) & (UINT64_MAX - max_d));
            for (size_t i = 0; i < n; i++) {
                uint64_t frac = n <= 1u ? 0u : (max_d / (uint64_t)(n - 1u)) * (uint64_t)i;
                if (i == n - 1u)
                    frac = max_d;
                keys[i] = base + frac;
            }
            check_roundtrip_exact(keys, n);
        }
    }

    /* Mixed bit widths across 64 sub-blocks in one full 4,096-key superblock. */
    uint64_t cur = 100u;
    for (size_t j = 0; j < 64u; j++) {
        unsigned bw = widths[j % (sizeof widths / sizeof widths[0])];
        if (bw == 64u)
            bw = 52u; /* leave room for subsequent sub-blocks */
        uint64_t step = bw == 0u ? 0u : (UINT64_C(1) << (bw - 1u)) / 64u + 1u;
        for (size_t i = 0; i < 64u; i++) {
            keys[j * 64u + i] = cur;
            if (i + 1u < 64u && cur <= UINT64_MAX - step)
                cur += step;
        }
        if (cur < UINT64_MAX)
            cur++;
    }
    check_roundtrip_exact(keys, FOR64_SUPER);
    free(keys);
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void for64_random_superblocks_roundtrip(void)
{
    uint64_t *keys = malloc(FOR64_SUPER * sizeof *keys);
    CHECK(keys != NULL);
    for (unsigned trial = 0; trial < 300u; trial++) {
        size_t n = (size_t)(check_rand() % FOR64_SUPER) + 1u;
        unsigned mode = trial % 4u;
        uint64_t mask = mode == 0u ? UINT64_MAX
                        : mode == 1u ? ((UINT64_C(1) << (check_rand() % 63u + 1u)) - 1u)
                        : mode == 2u ? 0xFFFFu
                                     : 0x3u;
        uint64_t prefix = (check_rand() & ~mask);
        for (size_t i = 0; i < n; i++)
            keys[i] = prefix | (check_rand() & mask);
        qsort(keys, n, sizeof *keys, cmp_u64);
        check_roundtrip_exact(keys, n);
    }
    free(keys);
}

static void for64_rejects_bad_and_noncanonical(void)
{
    uint64_t keys[130];
    uint64_t out[130];
    unsigned char buf[FOR64_MAX_SUPER_BYTES];
    size_t len = 0;

    /* Invalid n and unsorted input rejected. */
    CHECK(for64_min_bytes(0) == 0 && for64_max_bytes(0) == 0);
    CHECK(for64_min_bytes(FOR64_SUPER + 1u) == 0 && for64_max_bytes(FOR64_SUPER + 1u) == 0);
    keys[0] = 10;
    keys[1] = 5;
    CHECK(for64_encode_super(keys, 2, buf, sizeof buf, &len) != 0);
    CHECK(for64_encode_super(keys, 0, buf, sizeof buf, &len) != 0);

    /* Unsorted across sub-block boundary (index 63 -> 64). */
    for (size_t i = 0; i < 65u; i++)
        keys[i] = (uint64_t)i * 10u;
    keys[64] = keys[63] - 1u;
    CHECK(for64_encode_super(keys, 65, buf, sizeof buf, &len) != 0);

    /* Valid 5-key block with bw = 3 (deltas 0, 1, 2, 4, 7 -> 4 * 3 = 12 bits -> 2 bytes, 4 padding bits). */
    uint64_t small[5] = {100u, 101u, 102u, 104u, 107u};
    CHECK(for64_encode_super(small, 5, buf, sizeof buf, &len) == 0);
    CHECK(for64_encode_super(small, 5, buf, len - 1u, &len) != 0); /* insufficient dst_cap */
    CHECK(for64_decode_super(buf, len, 5, out) == 0);

    /* Non-zero trailing padding bit in last byte rejected. */
    unsigned char bad[64];
    memcpy(bad, buf, len);
    bad[len - 1u] |= 0x80u;
    CHECK(for64_decode_super(bad, len, 5, out) != 0);

    /* Bad rel_offs[0] rejected. */
    memcpy(bad, buf, len);
    bad[0] ^= 1u;
    CHECK(for64_decode_super(bad, len, 5, out) != 0);

    /* bw = 65 rejected. */
    memcpy(bad, buf, len);
    bad[2u + 8u] = 65u;
    CHECK(for64_decode_super(bad, len, 5, out) != 0);

    /* Non-canonical over-wide bw (deltas fit in bw=1, claim bw=2) rejected. */
    unsigned char noncanon[2u + 9u + 1u];
    memset(noncanon, 0, sizeof noncanon);
    noncanon[0] = 2u; /* rel_offs[0] = 2 */
    noncanon[2u + 8u] = 2u; /* bw = 2 for 2 keys, delta = 1 (needs bw = 1) */
    noncanon[2u + 9u] = 1u;
    CHECK(for64_decode_super(noncanon, sizeof noncanon, 2, out) != 0);

    /* base + delta overflow (base = UINT64_MAX - 1, delta = 2) rejected. */
    unsigned char wrap[2u + 9u + 1u];
    memset(wrap, 0, sizeof wrap);
    wrap[0] = 2u;
    uint64_t near_max = UINT64_MAX - 1u;
    for (unsigned k = 0; k < 8u; k++)
        wrap[2u + k] = (unsigned char)(near_max >> (8u * k));
    wrap[2u + 8u] = 2u; /* bw = 2 */
    wrap[2u + 9u] = 2u; /* delta = 2 -> wraps past UINT64_MAX */
    CHECK(for64_decode_super(wrap, sizeof wrap, 2, out) != 0);

    /* Non-monotonic deltas inside a sub-block (d1=3, d2=2) rejected. */
    unsigned char nonmono[2u + 9u + 1u];
    memset(nonmono, 0, sizeof nonmono);
    nonmono[0] = 2u;
    nonmono[2u + 8u] = 2u; /* bw = 2, 3 keys -> 2 deltas * 2 bits = 4 bits */
    nonmono[2u + 9u] = (unsigned char)(3u | (2u << 2));
    CHECK(for64_decode_super(nonmono, sizeof nonmono, 3, out) != 0);

    /* Two-subblock superblock (65 keys): corrupt rel_offs[1] and cross-subblock base < prev_key. */
    for (size_t i = 0; i < 65u; i++)
        keys[i] = 1000u + (uint64_t)i * 2u;
    CHECK(for64_encode_super(keys, 65, buf, sizeof buf, &len) == 0);
    unsigned char bad2[FOR64_MAX_SUPER_BYTES];
    memcpy(bad2, buf, len);
    bad2[2u] ^= 1u; /* corrupt rel_offs[1] */
    CHECK(for64_decode_super(bad2, len, 65, out) != 0);

    memcpy(bad2, buf, len);
    size_t sb1_off = (size_t)((uint16_t)bad2[2u] | ((uint16_t)bad2[3u] << 8));
    uint64_t too_small = keys[63] - 1u; /* strictly less than sub-block 0's last key */
    for (unsigned k = 0; k < 8u; k++)
        bad2[sb1_off + k] = (unsigned char)(too_small >> (8u * k));
    CHECK(for64_decode_super(bad2, len, 65, out) != 0);
}

const struct check_case for64_cases[] = {
    {"for64_roundtrip_edges",
     "width 0/64 shift UB, byte-boundary packing bugs, UINT64_MAX span wrap, or ASan OOB read/write on exact-sized buffers",
     for64_roundtrip_edges},
    {"for64_random_superblocks_roundtrip",
     "bit-packing misalignment or sub-block offset corruption across seeded random sorted superblocks",
     for64_random_superblocks_roundtrip},
    {"for64_rejects_bad_and_noncanonical",
     "unsorted input, width > 64, non-canonical width, non-zero padding bits, bad rel_offs, base+delta wrap, or truncation accepted",
     for64_rejects_bad_and_noncanonical},
};
const size_t for64_cases_count = sizeof for64_cases / sizeof for64_cases[0];
