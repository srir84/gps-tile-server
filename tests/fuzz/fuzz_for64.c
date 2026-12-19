/* fuzz_for64.c: libFuzzer target 1 — raw FOR-64 validation/decoding on exact-sized ASan buffers,
 * canonical byte-exact re-encode round-trip, partial subblock/lower_bound parity vs linear scan,
 * and synthesized sorted-key round-trip (DESIGN §12.9, TESTING §9).
 * catches: FOR-64 buffer over-reads, non-canonical encoding acceptance, shift UB, or lower_bound drift. */
#include "fuzz_targets.h"

#include <stdlib.h>
#include <string.h>

#include "for64.h"

static void fuzz_abort(void)
{
    abort();
}

static size_t linear_lower_bound(const uint64_t *keys, size_t lo, size_t hi, uint64_t val)
{
    for (size_t i = lo; i < hi; i++) {
        if (keys[i] >= val)
            return i;
    }
    return hi;
}

static uint64_t load_u64_wrap(const uint8_t *p, size_t len, size_t off)
{
    uint64_t v = 0u;
    if (len == 0u)
        return 0u;
    for (unsigned k = 0u; k < 8u; k++)
        v |= (uint64_t)p[(off + k) % len] << (8u * k);
    return v;
}

static void check_valid_block_queries(const unsigned char *buf, size_t len, const uint64_t *keys, size_t n,
                                      uint64_t probe_seed)
{
    /* 1. Canonical byte-identical round-trip re-encode. */
    unsigned char re[FOR64_MAX_SUPER_BYTES];
    size_t re_len = 0u;
    if (for64_encode_super(keys, n, re, sizeof re, &re_len) != 0 || re_len != len || memcmp(re, buf, len) != 0)
        fuzz_abort();

    /* 2. Partial subblock decode matches full decode for first, middle, and last subblock. */
    size_t nsb = (n + FOR64_BLOCK - 1u) / FOR64_BLOCK;
    size_t check_subs[3] = {0u, nsb / 2u, nsb - 1u};
    for (size_t si = 0u; si < 3u; si++) {
        size_t s = check_subs[si];
        uint64_t sub[FOR64_BLOCK];
        size_t m = 0u;
        if (for64_decode_subblock(buf, len, n, s, sub, &m) != 0)
            fuzz_abort();
        size_t want_m = n - s * FOR64_BLOCK < FOR64_BLOCK ? n - s * FOR64_BLOCK : FOR64_BLOCK;
        if (m != want_m || memcmp(sub, keys + s * FOR64_BLOCK, m * sizeof(uint64_t)) != 0)
            fuzz_abort();
    }

    /* 3. Partial lower_bound matches linear scan on edge values and sub-ranges. */
    uint64_t probes[8];
    probes[0] = 0u;
    probes[1] = keys[0];
    probes[2] = keys[0] > 0u ? keys[0] - 1u : 0u;
    probes[3] = keys[n / 2u];
    probes[4] = keys[n - 1u];
    probes[5] = keys[n - 1u] < UINT64_MAX ? keys[n - 1u] + 1u : UINT64_MAX;
    probes[6] = UINT64_MAX;
    probes[7] = probe_seed;

    size_t lo = (size_t)(probe_seed % n);
    size_t hi = lo + (size_t)((probe_seed >> 16) % (n - lo + 1u));
    for (size_t pi = 0u; pi < 8u; pi++) {
        size_t got = 0u;
        if (for64_lower_bound(buf, len, n, 0u, n, probes[pi], &got, NULL) != 0 ||
            got != linear_lower_bound(keys, 0u, n, probes[pi]))
            fuzz_abort();
        if (for64_lower_bound(buf, len, n, lo, hi, probes[pi], &got, NULL) != 0 ||
            got != linear_lower_bound(keys, lo, hi, probes[pi]))
            fuzz_abort();
    }
}

int fuzz_for64_one(const uint8_t *data, size_t size)
{
    if (size < 4u)
        return 0;

    uint8_t mode = data[0];
    uint16_t raw_n = (uint16_t)((uint16_t)data[1] | ((uint16_t)data[2] << 8));
    size_t n = (size_t)(raw_n % FOR64_SUPER) + 1u;
    const uint8_t *pay = data + 3u;
    size_t pay_len = size - 3u;

    uint64_t keys[FOR64_SUPER];
    uint64_t probe_seed = load_u64_wrap(pay, pay_len, 0u);

    if ((mode & 1u) == 0u) {
        /* Mode A: raw hostile superblock bytes in an exact-sized heap buffer (catches 1-byte OOB). */
        if (pay_len > FOR64_MAX_SUPER_BYTES + 64u)
            pay_len = FOR64_MAX_SUPER_BYTES + 64u;
        unsigned char *exact = malloc(pay_len > 0u ? pay_len : 1u);
        if (exact == NULL)
            return 0;
        if (pay_len > 0u)
            memcpy(exact, pay, pay_len);

        uint64_t first = 0u, last = 0u;
        int vr = for64_validate_super(exact, pay_len, n, &first, &last);
        int dr = for64_decode_super(exact, pay_len, n, keys);
        if ((vr == 0) != (dr == 0))
            fuzz_abort();
        if (vr == 0) {
            if (first != keys[0] || last != keys[n - 1u])
                fuzz_abort();
            for (size_t i = 1u; i < n; i++) {
                if (keys[i] < keys[i - 1u])
                    fuzz_abort();
            }
            check_valid_block_queries(exact, pay_len, keys, n, probe_seed);
        } else {
            /* Defensive check: partial ops must never crash/OOB even on unvalidated garbage. */
            uint64_t sub[FOR64_BLOCK];
            size_t m = 0u, idx = 0u;
            (void)for64_decode_subblock(exact, pay_len, n, (size_t)(mode >> 1) % 65u, sub, &m);
            (void)for64_lower_bound(exact, pay_len, n, 0u, n, probe_seed, &idx, NULL);
        }
        free(exact);
    } else {
        /* Mode B: synthesize arbitrary nondecreasing sorted keys from input bytes and round-trip. */
        size_t max_k = pay_len < FOR64_SUPER ? pay_len : FOR64_SUPER;
        if (max_k == 0u)
            return 0;
        size_t kn = (n % max_k) + 1u;
        uint64_t cur = load_u64_wrap(pay, pay_len, 0u) >> ((mode >> 1) & 63u);
        size_t pos = 0u;
        for (size_t i = 0u; i < kn; i++) {
            uint8_t tag = pay[pos % pay_len];
            pos++;
            uint64_t delta = 0u;
            if ((tag & 3u) == 0u) {
                delta = 0u; /* duplicate key */
            } else if ((tag & 3u) == 1u) {
                delta = (uint64_t)(tag >> 2);
            } else if ((tag & 3u) == 2u) {
                unsigned sh = (unsigned)((tag >> 2) & 63u);
                delta = (uint64_t)pay[pos % pay_len] << (sh < 56u ? sh : 56u);
                pos++;
            } else {
                delta = load_u64_wrap(pay, pay_len, pos) >> (tag & 63u);
                pos += 2u;
            }
            if (UINT64_MAX - cur < delta)
                cur = UINT64_MAX;
            else
                cur += delta;
            keys[i] = cur;
        }
        unsigned char enc[FOR64_MAX_SUPER_BYTES];
        size_t enc_len = 0u;
        if (for64_encode_super(keys, kn, enc, sizeof enc, &enc_len) != 0)
            fuzz_abort();
        if (enc_len < for64_min_bytes(kn) || enc_len > for64_max_bytes(kn))
            fuzz_abort();
        unsigned char *exact = malloc(enc_len);
        if (exact == NULL)
            return 0;
        memcpy(exact, enc, enc_len);
        uint64_t dec[FOR64_SUPER];
        uint64_t f = 0u, l = 0u;
        if (for64_validate_super(exact, enc_len, kn, &f, &l) != 0 || f != keys[0] || l != keys[kn - 1u])
            fuzz_abort();
        if (for64_decode_super(exact, enc_len, kn, dec) != 0 || memcmp(dec, keys, kn * sizeof(uint64_t)) != 0)
            fuzz_abort();
        check_valid_block_queries(exact, enc_len, keys, kn, probe_seed);
        free(exact);
    }
    return 0;
}

#ifdef GPSTILES_LIBFUZZER
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    return fuzz_for64_one(data, size);
}
#endif
