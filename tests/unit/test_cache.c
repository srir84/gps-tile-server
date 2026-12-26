/* Unit and multi-threaded stress tests for src/cache.c (TESTING.md §9, step 25):
 * 64-byte alignment, strict memory cap, CLOCK eviction + second-chance survival, mixed-pin
 * eviction & pin-skip safety, no-evict-on-refused-insert, ring/hash growth, purge, 8-worker stress. */
#include "suites.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "cache.h"

static void fill_pattern(unsigned char *dst, size_t len, uint64_t seed)
{
    uint64_t x = seed ^ UINT64_C(0xD1B54A32D192ED03);
    for (size_t i = 0; i < len; i++) {
        x = x * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
        dst[i] = (unsigned char)(x >> 56);
    }
}

static int verify_pattern(const unsigned char *src, size_t len, uint64_t seed)
{
    uint64_t x = seed ^ UINT64_C(0xD1B54A32D192ED03);
    for (size_t i = 0; i < len; i++) {
        x = x * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
        if (src[i] != (unsigned char)(x >> 56))
            return 0;
    }
    return 1;
}

/* Black-box helper: discovers `want` distinct keys that hash into the same shard without relying
 * on internal shard hash details. Returns 0 on success, -1 on failure (never leaks `probe`). */
static int find_same_shard_keys(uint64_t ds, struct blkcache_key *out, size_t want)
{
    size_t e1024 = blkcache_entry_bytes(1024u);
    /* Each shard fits at most ONE 1024 B entry (exact cost e1024, e.g. 1152 B). */
    struct blkcache *probe = blkcache_new_bytes(BLKCACHE_SHARDS * (e1024 + 64u));
    if (probe == NULL)
        return -1;

    out[0] = (struct blkcache_key){ds, 1u, BLKCACHE_GPT2_SB, 0u};
    size_t found = 1u;
    uint64_t cand = 2u;
    while (found < want && cand < 100000u) {
        struct blkcache_entry *e0 = blkcache_alloc(1024u);
        if (e0 == NULL) {
            blkcache_free(probe);
            return -1;
        }
        int adm0 = 0;
        (void)blkcache_put(probe, out[0], e0, 0, &adm0);
        if (adm0 != 1) {
            blkcache_free(probe);
            return -1;
        }

        struct blkcache_key kc = {ds, cand, BLKCACHE_GPT2_SB, 0u};
        struct blkcache_entry *ec = blkcache_alloc(1024u);
        if (ec == NULL) {
            blkcache_free(probe);
            return -1;
        }
        int admc = 0;
        (void)blkcache_put(probe, kc, ec, 0, &admc);
        if (admc != 1) {
            blkcache_free(probe);
            return -1;
        }

        struct blkcache_entry *g0 = blkcache_get(probe, out[0]);
        if (g0 == NULL) {
            /* Inserting kc evicted out[0] -> guaranteed same shard! */
            out[found++] = kc;
        } else {
            blkcache_release(g0);
        }
        blkcache_purge(probe, ds);
        cand++;
    }
    blkcache_free(probe);
    return found == want ? 0 : -1;
}

static void cache_basic_budget_and_purge(void)
{
    CHECK(blkcache_new(0u) == NULL);
    CHECK(blkcache_new(BLKCACHE_MAX_MIB + 1u) == NULL);
    CHECK(blkcache_new_bytes(0u) == NULL);
    CHECK(blkcache_used_bytes(NULL) == 0u);
    CHECK(blkcache_entry_count(NULL) == 0u);
    CHECK(blkcache_capacity_bytes(NULL) == 0u);
    CHECK(blkcache_shard_cap_bytes(NULL) == 0u);
    CHECK(blkcache_entry_bytes(1024u) >= 1024u + 64u);
    CHECK((blkcache_entry_bytes(1024u) & 63u) == 0u);

    uint64_t ds1 = blkcache_next_dataset_id();
    uint64_t ds2 = blkcache_next_dataset_id();
    CHECK(ds1 > 0u && ds2 > ds1);

    struct blkcache *c = blkcache_new_bytes(16u * 4096u); /* 4 KiB per shard */
    CHECK(c != NULL);
    CHECK_EQ_U64(blkcache_capacity_bytes(c), 16u * 4096u);
    CHECK_EQ_U64(blkcache_shard_cap_bytes(c), 4096u);

    /* Put/get/release with 64-byte payload alignment check. */
    struct blkcache_key k1 = {ds1, 10u, BLKCACHE_WM_CHUNK, 3u};
    struct blkcache_entry *e1 = blkcache_alloc(1024u);
    CHECK(e1 != NULL);
    CHECK(((uintptr_t)blkcache_data(e1) & 63u) == 0u);
    fill_pattern((unsigned char *)blkcache_data_mut(e1), 1024u, 101u);
    int adm = 0;
    struct blkcache_entry *p1 = blkcache_put(c, k1, e1, 1, &adm);
    CHECK(p1 != NULL && adm == 1);
    CHECK_EQ_U64(blkcache_payload_bytes(p1), 1024u);
    CHECK(verify_pattern((const unsigned char *)blkcache_data(p1), 1024u, 101u));
    CHECK(blkcache_entry_count(c) == 1u);
    CHECK_EQ_U64(blkcache_used_bytes(c), blkcache_entry_bytes(1024u));

    /* Second dataset entry stays isolated. */
    struct blkcache_key k2 = {ds2, 10u, BLKCACHE_WM_CHUNK, 3u};
    struct blkcache_entry *e2 = blkcache_alloc(512u);
    CHECK(e2 != NULL);
    fill_pattern((unsigned char *)blkcache_data_mut(e2), 512u, 202u);
    adm = 0;
    CHECK(blkcache_put(c, k2, e2, 0, &adm) == NULL);
    CHECK(adm == 1);
    CHECK(blkcache_entry_count(c) == 2u);

    /* Duplicate put returns existing resident entry cleanly when keep_pin=1. */
    struct blkcache_entry *dup = blkcache_alloc(1024u);
    CHECK(dup != NULL);
    fill_pattern((unsigned char *)blkcache_data_mut(dup), 1024u, 999u);
    adm = 0;
    struct blkcache_entry *got = blkcache_put(c, k1, dup, 1, &adm);
    CHECK(got == p1 && adm == 1);
    CHECK(verify_pattern((const unsigned char *)blkcache_data(got), 1024u, 101u));
    blkcache_release(got);

    /* Oversized entry (> 4 KiB shard cap) is rejected without entering cache or evicting existing entries. */
    struct blkcache_key kbig = {ds1, 99u, BLKCACHE_GPT2_PYR, 0u};
    struct blkcache_entry *ebig = blkcache_alloc(8192u);
    CHECK(ebig != NULL);
    fill_pattern((unsigned char *)blkcache_data_mut(ebig), 8192u, 303u);
    adm = 1;
    struct blkcache_entry *pbig = blkcache_put(c, kbig, ebig, 1, &adm);
    CHECK(pbig == ebig && adm == 0);
    CHECK(blkcache_get(c, kbig) == NULL);
    CHECK(blkcache_entry_count(c) == 2u);
    CHECK(verify_pattern((const unsigned char *)blkcache_data(pbig), 8192u, 303u));
    blkcache_release(pbig);

    /* Purge ds1 while p1 is still pinned: k1 disappears from cache, ds2 stays, p1 stays readable. */
    blkcache_purge(c, ds1);
    CHECK(blkcache_get(c, k1) == NULL);
    CHECK(blkcache_entry_count(c) == 1u);
    CHECK(verify_pattern((const unsigned char *)blkcache_data(p1), 1024u, 101u));
    blkcache_release(p1);

    struct blkcache_entry *g2 = blkcache_get(c, k2);
    CHECK(g2 != NULL);
    CHECK(verify_pattern((const unsigned char *)blkcache_data(g2), 512u, 202u));
    blkcache_release(g2);

    blkcache_free(c);
}

static void cache_clock_eviction_and_second_chance(void)
{
    uint64_t ds = blkcache_next_dataset_id();
    struct blkcache_key ks[8];
    CHECK(find_same_shard_keys(ds, ks, 8u) == 0);

    size_t e1024 = blkcache_entry_bytes(1024u);
    /* Each shard holds exactly 3 entries of 1024 B (3 * e1024 <= shard_cap < 4 * e1024). */
    struct blkcache *c = blkcache_new_bytes(BLKCACHE_SHARDS * (3u * e1024 + 64u));
    CHECK(c != NULL);

    /* 1. Fill shard with k0, k1, k2 (all ref=1). Inserting k3 clears k0, k1, k2 and evicts k0;
     *    swap-remove moves k2 into slot 0, leaving ring=[k2(ref=0), k1(ref=0), k3(ref=1)] with
     *    CLOCK hand at slot 0 (pointing directly at k2). */
    for (unsigned i = 0; i < 3u; i++) {
        struct blkcache_entry *e = blkcache_alloc(1024u);
        CHECK(e != NULL);
        fill_pattern((unsigned char *)blkcache_data_mut(e), 1024u, 500u + i);
        int adm = 0;
        (void)blkcache_put(c, ks[i], e, 0, &adm);
        CHECK(adm == 1);
    }
    CHECK_EQ_U64(blkcache_entry_count(c), 3u);

    {
        struct blkcache_entry *e3 = blkcache_alloc(1024u);
        CHECK(e3 != NULL);
        fill_pattern((unsigned char *)blkcache_data_mut(e3), 1024u, 503u);
        int adm = 0;
        (void)blkcache_put(c, ks[3], e3, 0, &adm);
        CHECK(adm == 1);
    }
    CHECK(blkcache_get(c, ks[0]) == NULL);
    struct blkcache_entry *g3 = blkcache_get(c, ks[3]);
    CHECK(g3 != NULL && verify_pattern((const unsigned char *)blkcache_data(g3), 1024u, 503u));
    blkcache_release(g3);
    CHECK_EQ_U64(blkcache_entry_count(c), 3u);

    /* 2. True second-chance proof (Opus R2 M1 / Codex R2 #8 / Fable R2 M1):
     *    CLOCK hand sits on k2 (slot 0, ref=0) with k1 at slot 1 (ref=0). Touch k2 via blkcache_get()
     *    so k2 gets ref=1 while k1 stays ref=0. Inserting k4 MUST spare k2 (giving it a second chance)
     *    and evict k1 instead! Deleting the second-chance branch immediately fails this assertion. */
    struct blkcache_entry *g2 = blkcache_get(c, ks[2]);
    CHECK(g2 != NULL && verify_pattern((const unsigned char *)blkcache_data(g2), 1024u, 502u));
    blkcache_release(g2);

    {
        struct blkcache_entry *e4 = blkcache_alloc(1024u);
        CHECK(e4 != NULL);
        fill_pattern((unsigned char *)blkcache_data_mut(e4), 1024u, 504u);
        int adm = 0;
        (void)blkcache_put(c, ks[4], e4, 0, &adm);
        CHECK(adm == 1);
    }
    g2 = blkcache_get(c, ks[2]);
    CHECK(g2 != NULL && verify_pattern((const unsigned char *)blkcache_data(g2), 1024u, 502u));
    blkcache_release(g2);
    CHECK(blkcache_get(c, ks[1]) == NULL); /* k1 evicted while referenced k2 survived */
    struct blkcache_entry *g4 = blkcache_get(c, ks[4]);
    CHECK(g4 != NULL && verify_pattern((const unsigned char *)blkcache_data(g4), 1024u, 504u));
    blkcache_release(g4);

    /* 3. No innocent-eviction proof: pin k2 and k4 (2 * e1024 pinned), leave k3 unpinned (e1024).
     *    Try inserting a 2048 B entry (e2048 > e1024 + 64): fits in shard cap, but even evicting k3
     *    cannot free enough room while k2 & k4 are pinned -> MUST refuse (admitted=0) WITHOUT evicting k3! */
    struct blkcache_entry *pin2 = blkcache_get(c, ks[2]);
    struct blkcache_entry *pin4 = blkcache_get(c, ks[4]);
    CHECK(pin2 != NULL && pin4 != NULL);
    size_t cnt_before = blkcache_entry_count(c);
    size_t used_before = blkcache_used_bytes(c);
    {
        struct blkcache_entry *e5 = blkcache_alloc(2048u);
        CHECK(e5 != NULL);
        fill_pattern((unsigned char *)blkcache_data_mut(e5), 2048u, 505u);
        int adm = 1;
        struct blkcache_entry *p5 = blkcache_put(c, ks[5], e5, 1, &adm);
        CHECK(p5 == e5 && adm == 0);
        CHECK(verify_pattern((const unsigned char *)blkcache_data(p5), 2048u, 505u));
        blkcache_release(p5);
    }
    CHECK_EQ_U64(blkcache_entry_count(c), cnt_before);
    CHECK_EQ_U64(blkcache_used_bytes(c), used_before);
    g3 = blkcache_get(c, ks[3]);
    CHECK(g3 != NULL && verify_pattern((const unsigned char *)blkcache_data(g3), 1024u, 503u));
    blkcache_release(g3);

    blkcache_release(pin2);
    blkcache_release(pin4);
    blkcache_free(c);
}

static void cache_pinned_never_evicted(void)
{
    uint64_t ds = blkcache_next_dataset_id();
    struct blkcache_key ks[10];
    CHECK(find_same_shard_keys(ds, ks, 10u) == 0);

    size_t e1024 = blkcache_entry_bytes(1024u);

    /* Part A: Mixed-pin shard forces CLOCK eviction loop to hit the refcnt > 1 pin-skip directly!
     * Shard holds 2 * e1024. Insert k0 (pinned, at slot 0 == clock_hand) and k1 (unpinned, slot 1).
     * Insert k2 (needs 1 eviction -> passes precheck because k1 is evictable -> CLOCK loop visits
     * k0 first and MUST skip pinned k0 and evict k1!). Deleting the pin-skip fails immediately! */
    {
        struct blkcache *c = blkcache_new_bytes(BLKCACHE_SHARDS * (2u * e1024 + 64u));
        CHECK(c != NULL);
        struct blkcache_entry *e0 = blkcache_alloc(1024u);
        struct blkcache_entry *e1 = blkcache_alloc(1024u);
        struct blkcache_entry *e2 = blkcache_alloc(1024u);
        CHECK(e0 != NULL && e1 != NULL && e2 != NULL);
        fill_pattern((unsigned char *)blkcache_data_mut(e0), 1024u, 1100u);
        fill_pattern((unsigned char *)blkcache_data_mut(e1), 1024u, 1101u);
        fill_pattern((unsigned char *)blkcache_data_mut(e2), 1024u, 1102u);
        int adm = 0;
        struct blkcache_entry *pin0 = blkcache_put(c, ks[0], e0, 1, &adm);
        CHECK(pin0 != NULL && adm == 1);
        adm = 0;
        (void)blkcache_put(c, ks[1], e1, 0, &adm);
        CHECK(adm == 1);
        adm = 0;
        (void)blkcache_put(c, ks[2], e2, 0, &adm);
        CHECK(adm == 1);

        /* Pinned k0 MUST still be resident with exact pointer identity; unpinned k1 evicted; k2 admitted. */
        struct blkcache_entry *g0 = blkcache_get(c, ks[0]);
        CHECK(g0 == pin0);
        CHECK(verify_pattern((const unsigned char *)blkcache_data(g0), 1024u, 1100u));
        blkcache_release(g0);
        CHECK(blkcache_get(c, ks[1]) == NULL);
        struct blkcache_entry *g2 = blkcache_get(c, ks[2]);
        CHECK(g2 != NULL && verify_pattern((const unsigned char *)blkcache_data(g2), 1024u, 1102u));
        blkcache_release(g2);

        /* Part B: Fully pinned shard (k0 and k2 both pinned) refuses further inserts without changing count. */
        struct blkcache_entry *pin2 = blkcache_get(c, ks[2]);
        CHECK(pin2 != NULL);
        size_t cnt_before = blkcache_entry_count(c);
        size_t used_before = blkcache_used_bytes(c);
        for (unsigned i = 3u; i < 6u; i++) {
            struct blkcache_entry *ex = blkcache_alloc(1024u);
            CHECK(ex != NULL);
            fill_pattern((unsigned char *)blkcache_data_mut(ex), 1024u, 1100u + i);
            int ax = 1;
            struct blkcache_entry *px = blkcache_put(c, ks[i], ex, 1, &ax);
            CHECK(px == ex && ax == 0);
            CHECK(blkcache_get(c, ks[i]) == NULL);
            CHECK(verify_pattern((const unsigned char *)blkcache_data(px), 1024u, 1100u + i));
            blkcache_release(px);
        }
        CHECK_EQ_U64(blkcache_entry_count(c), cnt_before);
        CHECK_EQ_U64(blkcache_used_bytes(c), used_before);
        blkcache_release(pin0);
        blkcache_release(pin2);
        blkcache_free(c);
    }

    /* Part C: 5-entry mixed-pin multi-eviction regression test (Codex R2 #13):
     * Shard holds 5 * e1024. Fill with 3 referenced unpinned + 2 pinned tail entries, rotate the
     * clock hand onto the pinned tail, refresh all unpinned ref bits, and insert a 3072 B entry
     * requiring ALL 3 unpinned victims despite swap-with-last moving pinned entries under the hand. */
    {
        struct blkcache *c = blkcache_new_bytes(BLKCACHE_SHARDS * (5u * e1024 + 64u));
        CHECK(c != NULL);
        struct blkcache_entry *pins[2] = {NULL, NULL};
        for (unsigned i = 0; i < 3u; i++) {
            struct blkcache_entry *e = blkcache_alloc(1024u);
            CHECK(e != NULL);
            fill_pattern((unsigned char *)blkcache_data_mut(e), 1024u, 2000u + i);
            int adm = 0;
            (void)blkcache_put(c, ks[i], e, 0, &adm);
            CHECK(adm == 1);
        }
        for (unsigned i = 0; i < 2u; i++) {
            struct blkcache_entry *e = blkcache_alloc(1024u);
            CHECK(e != NULL);
            fill_pattern((unsigned char *)blkcache_data_mut(e), 1024u, 2003u + i);
            int adm = 0;
            pins[i] = blkcache_put(c, ks[3u + i], e, 1, &adm);
            CHECK(pins[i] != NULL && adm == 1);
        }
        /* Advance hand onto the pinned tail by triggering 1 eviction with k5, then refresh all 3 unpinned. */
        {
            struct blkcache_entry *e5 = blkcache_alloc(1024u);
            CHECK(e5 != NULL);
            fill_pattern((unsigned char *)blkcache_data_mut(e5), 1024u, 2005u);
            int adm = 0;
            (void)blkcache_put(c, ks[5], e5, 0, &adm);
            CHECK(adm == 1);
        }
        for (unsigned i = 0; i < 6u; i++) {
            if (i == 3u || i == 4u)
                continue;
            struct blkcache_entry *g = blkcache_get(c, ks[i]);
            if (g != NULL)
                blkcache_release(g);
        }
        /* Insert a 3072 B entry (~3200 B): requires evicting ALL 3 unpinned entries while 2 stay pinned! */
        size_t big_sz = 3u * e1024 - 128u; /* exact 3-slot payload */
        struct blkcache_entry *ebig = blkcache_alloc(big_sz);
        CHECK(ebig != NULL);
        fill_pattern((unsigned char *)blkcache_data_mut(ebig), big_sz, 2099u);
        int adm = 0;
        struct blkcache_entry *pbig = blkcache_put(c, ks[6], ebig, 1, &adm);
        CHECK(pbig != NULL && adm == 1);
        CHECK(verify_pattern((const unsigned char *)blkcache_data(pbig), big_sz, 2099u));
        blkcache_release(pbig);
        /* Verify both pinned entries survived untouched and ks[6] hits in the cache! */
        for (unsigned i = 0; i < 2u; i++) {
            struct blkcache_entry *gp = blkcache_get(c, ks[3u + i]);
            CHECK(gp == pins[i]);
            CHECK(verify_pattern((const unsigned char *)blkcache_data(gp), 1024u, 2003u + i));
            blkcache_release(gp);
            blkcache_release(pins[i]);
        }
        struct blkcache_entry *gb = blkcache_get(c, ks[6]);
        CHECK(gb != NULL && verify_pattern((const unsigned char *)blkcache_data(gb), big_sz, 2099u));
        blkcache_release(gb);
        CHECK(blkcache_used_bytes(c) <= blkcache_capacity_bytes(c));
        blkcache_free(c);
    }
}

/* A shard that is full to its last byte keeps all it has, and one entry more takes the place of one. */
static void cache_full_to_the_last_byte(void)
{
    struct blkcache_key ks[5];
    CHECK(find_same_shard_keys(blkcache_next_dataset_id(), ks, 5u) == 0);
    const size_t each = blkcache_entry_bytes(1024u);
    struct blkcache *const c = blkcache_new_bytes(BLKCACHE_SHARDS * 3u * each);
    CHECK(c != NULL);
    for (unsigned i = 0u; i < 5u; i++) {
        struct blkcache_entry *const e = blkcache_alloc(1024u);
        CHECK(e != NULL);
        fill_pattern((unsigned char *)blkcache_data_mut(e), 1024u, 700u + i);
        int adm = 0;
        CHECK(blkcache_put(c, ks[i], e, 0, &adm) == NULL && adm == 1);
        CHECK_EQ_U64(i < 3u ? i + 1u : 3u, blkcache_entry_count(c));
        CHECK_EQ_U64((i < 3u ? i + 1u : 3u) * each, blkcache_used_bytes(c));
        struct blkcache_entry *const g = blkcache_get(c, ks[i]);
        CHECK(g != NULL && verify_pattern((const unsigned char *)blkcache_data(g), 1024u, 700u + i));
        blkcache_release(g);
    }
    /* An entry that is larger than the shard never gets in, and nothing goes for it. */
    struct blkcache_entry *const large = blkcache_alloc(3u * 1024u + 512u);
    CHECK(large != NULL && blkcache_entry_bytes(3u * 1024u + 512u) > 3u * each);
    int adm = 1;
    CHECK(blkcache_put(c, ks[0], large, 0, &adm) == NULL && adm == 0);
    CHECK_EQ_U64(3u, blkcache_entry_count(c));
    blkcache_free(c);
}

static void cache_ring_growth_and_rehash_stress(void)
{
    /* 4 MiB cache (256 KiB/shard) holds > 5,000 64-byte entries (blkcache_entry_bytes(64) == 192 B,
     * ~312 entries/shard -> ~60 KiB/shard), forcing ring growth (64->128->256->512) and hash rehash. */
    struct blkcache *c = blkcache_new(4u);
    CHECK(c != NULL);
    uint64_t ds1 = blkcache_next_dataset_id();
    uint64_t ds2 = blkcache_next_dataset_id();

    for (uint64_t i = 0; i < 5000u; i++) {
        uint64_t ds = (i & 1u) == 0u ? ds1 : ds2;
        struct blkcache_key k = {ds, i, BLKCACHE_WM_CHUNK, (uint16_t)(i & 15u)};
        struct blkcache_entry *e = blkcache_alloc(64u);
        CHECK(e != NULL);
        fill_pattern((unsigned char *)blkcache_data_mut(e), 64u, 70000u + i);
        int adm = 0;
        (void)blkcache_put(c, k, e, 0, &adm);
        CHECK(adm == 1);
    }
    CHECK_EQ_U64(blkcache_entry_count(c), 5000u);
    CHECK(blkcache_used_bytes(c) <= blkcache_capacity_bytes(c));

    /* Every single entry must hit with exact bytes after multiple ring growths and rehashes. */
    for (uint64_t i = 0; i < 5000u; i++) {
        uint64_t ds = (i & 1u) == 0u ? ds1 : ds2;
        struct blkcache_key k = {ds, i, BLKCACHE_WM_CHUNK, (uint16_t)(i & 15u)};
        struct blkcache_entry *g = blkcache_get(c, k);
        CHECK(g != NULL);
        CHECK(verify_pattern((const unsigned char *)blkcache_data(g), 64u, 70000u + i));
        blkcache_release(g);
    }

    /* Purge ds1 (2,500 entries) and verify ds2 (2,500 entries) remain intact across hash chains. */
    blkcache_purge(c, ds1);
    CHECK_EQ_U64(blkcache_entry_count(c), 2500u);
    for (uint64_t i = 0; i < 5000u; i++) {
        uint64_t ds = (i & 1u) == 0u ? ds1 : ds2;
        struct blkcache_key k = {ds, i, BLKCACHE_WM_CHUNK, (uint16_t)(i & 15u)};
        struct blkcache_entry *g = blkcache_get(c, k);
        if ((i & 1u) == 0u) {
            CHECK(g == NULL);
        } else {
            CHECK(g != NULL);
            CHECK(verify_pattern((const unsigned char *)blkcache_data(g), 64u, 70000u + i));
            blkcache_release(g);
        }
    }
    blkcache_free(c);
}

struct cache_stress_arg {
    struct blkcache *cache;
    uint64_t ds_ids[3];
    unsigned tid;
    unsigned iters;
    unsigned max_chunks;
    int small_mode;
    _Atomic int *failed;
};

static void *cache_stress_worker(void *arg)
{
    struct cache_stress_arg *a = (struct cache_stress_arg *)arg;
    uint64_t rng = UINT64_C(0x9E3779B97F4A7C15) ^ ((uint64_t)(a->tid + 1u) * UINT64_C(0xBF58476D1CE4E5B9));

    for (unsigned step = 0; step < a->iters; step++) {
        if (atomic_load_explicit(a->failed, memory_order_relaxed) != 0)
            return NULL;
        rng = rng * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
        unsigned ds_idx = (unsigned)((rng >> 32) % 3u);
        uint64_t chunk_id = (rng >> 40) % a->max_chunks;
        uint16_t sec = (uint16_t)(1u + ((rng >> 24) % 3u));
        uint16_t lvl = sec == BLKCACHE_WM_CHUNK ? (uint16_t)((rng >> 20) & 7u) : 0u;
        size_t payload = a->small_mode ? 64u
                         : sec == BLKCACHE_WM_CHUNK  ? 4096u
                         : sec == BLKCACHE_GPT2_SB ? (1024u + (size_t)((chunk_id % 8u) * 1024u))
                                                   : (2048u + (size_t)((chunk_id % 6u) * 2048u));
        uint64_t seed = a->ds_ids[ds_idx] * UINT64_C(1315423911) ^ (chunk_id << 8) ^ ((uint64_t)sec << 4) ^ lvl;
        struct blkcache_key key = {a->ds_ids[ds_idx], chunk_id, sec, lvl};

        struct blkcache_entry *ent = blkcache_get(a->cache, key);
        if (ent == NULL) {
            ent = blkcache_alloc(payload);
            if (ent == NULL) {
                atomic_store_explicit(a->failed, 1, memory_order_relaxed);
                return NULL;
            }
            fill_pattern((unsigned char *)blkcache_data_mut(ent), payload, seed);
            int adm = 0;
            ent = blkcache_put(a->cache, key, ent, 1, &adm);
            if (ent == NULL) {
                atomic_store_explicit(a->failed, 1, memory_order_relaxed);
                return NULL;
            }
        }
        /* Read entire payload TWICE while holding pin so premature eviction / UAF trips ASan immediately. */
        if (blkcache_payload_bytes(ent) != payload ||
            !verify_pattern((const unsigned char *)blkcache_data(ent), payload, seed)) {
            atomic_store_explicit(a->failed, 1, memory_order_relaxed);
            blkcache_release(ent);
            return NULL;
        }
        /* Keep pin live across a second cache operation to exercise concurrent eviction skipping pinned slots. */
        if ((step & 7u) == 0u) {
            struct blkcache_key k2 = {a->ds_ids[ds_idx], (chunk_id + 17u) % a->max_chunks, BLKCACHE_WM_CHUNK, lvl};
            struct blkcache_entry *e2 = blkcache_get(a->cache, k2);
            if (e2 != NULL)
                blkcache_release(e2);
            if (!verify_pattern((const unsigned char *)blkcache_data(ent), payload, seed)) {
                atomic_store_explicit(a->failed, 1, memory_order_relaxed);
                blkcache_release(ent);
                return NULL;
            }
        }
        blkcache_release(ent);

        if (a->tid == 0u && step > 0u && (step % 250u) == 0u)
            blkcache_purge(a->cache, a->ds_ids[2]);
    }
    return NULL;
}

static void run_8worker_cache_stress(unsigned mib, unsigned iters, unsigned max_chunks, int small_mode)
{
    struct blkcache *c = blkcache_new(mib);
    CHECK(c != NULL);
    uint64_t ds_ids[3] = {blkcache_next_dataset_id(), blkcache_next_dataset_id(), blkcache_next_dataset_id()};
    _Atomic int failed = 0;

    pthread_t tids[8];
    struct cache_stress_arg args[8];
    unsigned started = 0u;
    for (unsigned t = 0; t < 8u; t++) {
        args[t] = (struct cache_stress_arg){
            .cache = c,
            .ds_ids = {ds_ids[0], ds_ids[1], ds_ids[2]},
            .tid = t,
            .iters = iters,
            .max_chunks = max_chunks,
            .small_mode = small_mode,
            .failed = &failed,
        };
        if (pthread_create(&tids[t], NULL, cache_stress_worker, &args[t]) != 0) {
            atomic_store_explicit(&failed, 1, memory_order_release);
            break;
        }
        started++;
    }
    for (unsigned t = 0; t < started; t++)
        CHECK(pthread_join(tids[t], NULL) == 0);

    CHECK_EQ_U64(started, 8u);
    CHECK(atomic_load_explicit(&failed, memory_order_acquire) == 0);
    CHECK(blkcache_used_bytes(c) <= blkcache_capacity_bytes(c));
    blkcache_free(c);
}

static void cache_8worker_1mib_stress(void)
{
    /* 8 workers hammering a 1 MiB cache (64 KiB/shard) with a > 6 MiB working set. */
    run_8worker_cache_stress(1u, 1200u, 240u, 0);
    /* Also run 8 workers on a 1 MiB cache with 64 B entries (forcing concurrent ring growth + rehash + eviction). */
    run_8worker_cache_stress(1u, 1500u, 2000u, 1);
}

/* Eight threads in one shard with room for two entries, so that nearly every one that comes in is thrown out by the next at once: whoever put it there
 * and holds it must still find its bytes. */
struct crowd {
    struct blkcache *cache;
    const struct blkcache_key *keys;
    unsigned who;
    _Atomic int *wrong;
};

enum { CROWD = 8, CROWD_KEYS = 24 };

static void *crowd_member(void *arg)
{
    const struct crowd *const a = arg;
    for (unsigned i = 0u; i < 20000u; i++) {
        const unsigned k = (i * 7u + a->who * 3u) % CROWD_KEYS;
        struct blkcache_entry *e = blkcache_alloc(1024u);
        if (e == NULL)
            break;
        fill_pattern((unsigned char *)blkcache_data_mut(e), 1024u, 900u + k);
        e = blkcache_put(a->cache, a->keys[k], e, 1, NULL);
        if (!verify_pattern((const unsigned char *)blkcache_data(e), 1024u, 900u + k))
            atomic_store(a->wrong, 1);
        blkcache_release(e);
    }
    return NULL;
}

static void cache_what_comes_in_is_held(void)
{
    struct blkcache_key keys[CROWD_KEYS];
    CHECK(find_same_shard_keys(blkcache_next_dataset_id(), keys, CROWD_KEYS) == 0);
    struct blkcache *const c = blkcache_new_bytes(BLKCACHE_SHARDS * 2u * blkcache_entry_bytes(1024u));
    CHECK(c != NULL);
    _Atomic int wrong = 0;
    pthread_t thread[CROWD];
    struct crowd member[CROWD];
    unsigned n = 0u;
    for (; n < CROWD; n++) {
        member[n] = (struct crowd){c, keys, n, &wrong};
        if (pthread_create(&thread[n], NULL, crowd_member, &member[n]) != 0)
            break;
    }
    for (unsigned i = 0u; i < n; i++)
        (void)pthread_join(thread[i], NULL);
    CHECK(n == CROWD && atomic_load(&wrong) == 0);
    CHECK(blkcache_used_bytes(c) <= blkcache_capacity_bytes(c));
    blkcache_free(c);
}

static void cache_lockfree_stats_snapshot_tracks_hits_misses_and_usage(void)
{
    struct blkcache_stats st;
    blkcache_stats_snapshot(NULL, &st);
    CHECK_EQ_U64(st.used_bytes, 0u);
    CHECK_EQ_U64(st.capacity_bytes, 0u);
    CHECK_EQ_U64(st.entries, 0u);
    CHECK_EQ_U64(st.hits, 0u);
    CHECK_EQ_U64(st.misses, 0u);

    struct blkcache *c = blkcache_new_bytes(16u * 4096u);
    CHECK(c != NULL);
    uint64_t ds = blkcache_next_dataset_id();
    struct blkcache_key k1 = {ds, 1u, BLKCACHE_GPT2_SB, 0u};
    struct blkcache_key k2 = {ds, 2u, BLKCACHE_WM_CHUNK, 1u};

    /* 2 misses before insert. */
    CHECK(blkcache_get(c, k1) == NULL);
    CHECK(blkcache_get(c, k2) == NULL);
    blkcache_stats_snapshot(c, &st);
    CHECK_EQ_U64(st.capacity_bytes, 16u * 4096u);
    CHECK_EQ_U64(st.used_bytes, 0u);
    CHECK_EQ_U64(st.entries, 0u);
    CHECK_EQ_U64(st.hits, 0u);
    CHECK_EQ_U64(st.misses, 2u);

    /* Insert k1 and hit it twice; k2 still misses. */
    struct blkcache_entry *e1 = blkcache_alloc(512u);
    CHECK(e1 != NULL);
    int adm = 0;
    (void)blkcache_put(c, k1, e1, 0, &adm);
    CHECK(adm == 1);
    for (int i = 0; i < 2; i++) {
        struct blkcache_entry *g = blkcache_get(c, k1);
        CHECK(g != NULL);
        blkcache_release(g);
    }
    CHECK(blkcache_get(c, k2) == NULL);
    blkcache_stats_snapshot(c, &st);
    CHECK_EQ_U64(st.used_bytes, blkcache_used_bytes(c));
    CHECK_EQ_U64(st.entries, blkcache_entry_count(c));
    CHECK_EQ_U64(st.entries, 1u);
    CHECK_EQ_U64(st.hits, 2u);
    CHECK_EQ_U64(st.misses, 3u);

    /* Purge drops used_bytes/entries back to 0 while hits/misses remain monotonic. */
    blkcache_purge(c, ds);
    blkcache_stats_snapshot(c, &st);
    CHECK_EQ_U64(st.used_bytes, 0u);
    CHECK_EQ_U64(st.entries, 0u);
    CHECK_EQ_U64(st.hits, 2u);
    CHECK_EQ_U64(st.misses, 3u);
    blkcache_free(c);
}

const struct check_case cache_cases[] = {
    {"cache_basic_budget_and_purge",
     "cache key collisions across datasets/sections, unaligned payloads, oversized admission blowing budget, or purge UAF on pinned entries",
     cache_basic_budget_and_purge},
    {"cache_clock_eviction_and_second_chance",
     "full shard refusing all new entries instead of evicting, CLOCK ignoring referenced second-chance bit, or failed admission evicting innocent unpinned entries",
     cache_clock_eviction_and_second_chance},
    {"cache_pinned_never_evicted",
     "CLOCK evictor unlinking a pinned entry (refcnt > 1) or stopping early on mixed-pin multi-evictions",
     cache_pinned_never_evicted},
    {"cache_full_to_the_last_byte", "an entry refused, or two thrown out, though the one that comes in just fits", cache_full_to_the_last_byte},
    {"cache_ring_growth_and_rehash_stress",
     "ring buffer growth or hash table rehash losing/corrupting entries past 64/96 entries per shard",
     cache_ring_growth_and_rehash_stress},
    {"cache_8worker_1mib_stress",
     "data races on refcnt/CLOCK/rehash state, premature eviction of pinned entries, or budget overflow under 8-worker 1 MiB cache thrashing",
     cache_8worker_1mib_stress},
    {"cache_what_comes_in_is_held", "an entry counted as held only after the shard's lock is given back: another thread throws it out before", cache_what_comes_in_is_held},
    {"cache_lockfree_stats_snapshot_tracks_hits_misses_and_usage",
     "lock-free /metrics cache telemetry drifting from actual shard bytes/entries or failing to increment hits/misses monotonically (step 27)",
     cache_lockfree_stats_snapshot_tracks_hits_misses_and_usage},
};
const size_t cache_cases_count = sizeof cache_cases / sizeof cache_cases[0];
