/* replay.c: standalone C11 corpus replay driver and deterministic seed generator for the
 * libFuzzer targets (DESIGN §12.9, TESTING §9). Compiles with plain cc (no libFuzzer runtime)
 * and runs in `make check`, `make sanitize`, and `make tsan`. With GPSTILES_WASM it is a program of its own, for the target that
 * is built from the browser reader's sources.
 *   fuzz_replay [CORPUS [GOLDEN]]    also gives a target the golden files (docs/FORMAT.md, tests/golden/format) that it can take
 * catches: regressions against fuzz-discovered edge cases or vacuous replay corpora (0 valid opens); a target that calls a right answer about a
 * golden file wrong, which would end hours of fuzzing. */
#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "fuzz_targets.h"
#ifndef GPSTILES_WASM
#include "build.h"
#include "for64.h"
#include "geo.h"
#include "gpt2.h"
#include "import.h"
#include "manifest.h"
#include "wm.h"
#endif

struct target_entry {
    const char *name;
    int (*fn)(const uint8_t *, size_t);
    const char *golden[2]; /* how the names of the golden files end that it takes as they are */
};

static const struct target_entry TARGETS[] = {
#ifdef GPSTILES_WASM
    {"sidecar", fuzz_sidecar_one, {NULL, NULL}},
#else
    {"for64", fuzz_for64_one, {NULL, NULL}},
    {"gpt2", fuzz_gpt2_one, {".gpt2", NULL}},
    {"wm", fuzz_wm_one, {NULL, NULL}},
    {"http", fuzz_http_one, {NULL, NULL}},
    {"import", fuzz_import_one, {NULL, NULL}},
    {"counts", fuzz_counts_one, {".counts", NULL}},
    {"manifest", fuzz_manifest_one, {".gpsm", NULL}},
    {"zones", fuzz_zones_one, {".gpzone", ".gpzt"}},
#endif
};

static int cmp_str(const void *a, const void *b)
{
    const char *const *sa = a;
    const char *const *sb = b;
    return strcmp(*sa, *sb);
}

static uint8_t *read_file_all(const char *path, size_t *len_out)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return NULL;
    if (fseeko(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    off_t sz = ftello(f);
    if (sz < 0 || fseeko(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *buf = malloc((size_t)sz + 1u);
    if (buf == NULL) {
        fclose(f);
        return NULL;
    }
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *len_out = (size_t)sz;
    return buf;
}

#ifndef GPSTILES_WASM
static int write_file_all(const char *path, const uint8_t *buf, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (f == NULL)
        return -1;
    int ok = (len == 0u || fwrite(buf, 1, len, f) == len) && fclose(f) == 0;
    return ok ? 0 : -1;
}

static void put64(uint8_t *p, uint64_t v)
{
    for (unsigned k = 0u; k < 8u; k++)
        p[k] = (uint8_t)(v >> (8u * k));
}

static FILE *seed_open_tmp(void *ctx)
{
    (void)ctx;
    return tmpfile();
}

/* slot_bucket > 0: a slot file whose first point is in that bucket of its slot. */
/* `timed`: 1, or 2 for the points also in the order of their times; + SECONDS: with the seconds within their steps. */
enum { SECONDS = 4 };
static int write_gpt2_seed_slot(const char *path, size_t n, int timed, uint64_t pyr_thresh, uint32_t step, uint32_t slot_bucket)
{
    FILE *in = tmpfile();
    FILE *runs = tmpfile();
    FILE *out = tmpfile();
    if (in == NULL || runs == NULL || out == NULL) {
        if (in)
            fclose(in);
        if (runs)
            fclose(runs);
        if (out)
            fclose(out);
        return -1;
    }
    if (timed) {
        unsigned char thdr[IMPORT_TIMED_HEADER_SIZE];
        import_encode_timed_header(thdr, (uint64_t)n);
        if (fwrite(thdr, 1, sizeof thdr, in) != sizeof thdr)
            goto fail;
    }
    for (size_t i = 0u; i < n; i++) {
        uint32_t x, y;
        if (i < (n * 9u) / 10u) {
            x = UINT32_C(0x10000000) + (uint32_t)((i * 7919u) & 0x00FFFFFFu);
            y = UINT32_C(0x10000000) + (uint32_t)((i * 6271u) & 0x00FFFFFFu);
        } else {
            x = UINT32_C(0xC0000000) + (uint32_t)((i * 104729u) & 0x1FFFFFFFu);
            y = UINT32_C(0x90000000) + (uint32_t)((i * 8191u) & 0x1FFFFFFFu);
        }
        uint64_t code = geo_code(x, y);
        uint8_t rec[16];
        put64(rec, code);
        put64(rec + 8, (uint64_t)(INT64_C(1700000000) + (int64_t)((i % 250u) * (size_t)step) + (timed >= SECONDS ? (int64_t)(i * 7u % step) : 0)));
        if (fwrite(rec, 1, timed ? 16u : 8u, in) != (timed ? 16u : 8u))
            goto fail;
    }
    if (fflush(in) != 0 || fseeko(in, 0, SEEK_SET) != 0)
        goto fail;
    struct build *b = build_start(65536u, runs);
    if (b == NULL || build_add_mode(b, in, timed ? 2 : 1) != BUILD_OK) {
        build_free(b);
        goto fail;
    }
    struct build_finish_opts opts = {.format = BUILD_FORMAT_V2,
                                     .pyr_thresh = pyr_thresh,
                                     .time_step = step,
                                     .by_time = timed % SECONDS == 2,
                                     .seconds = timed >= SECONDS,
                                     .min_time_step_out = NULL,
                                     .has_grid = slot_bucket > 0u,
                                     .grid_anchor = INT64_C(1700000000) - (int64_t)slot_bucket * step,
                                     .open_tmp = seed_open_tmp};
    struct build_header hdr;
    size_t runs_used = 0u;
    enum build_status st = build_finish_opts(b, out, &opts, &hdr, &runs_used);
    build_free(b);
    if (st != BUILD_OK || fseeko(out, 0, SEEK_END) != 0)
        goto fail;
    off_t sz = ftello(out);
    if (sz <= 0 || fseeko(out, 0, SEEK_SET) != 0)
        goto fail;
    uint8_t *buf = malloc((size_t)sz + 16u);
    if (buf == NULL)
        goto fail;
    memset(buf, 0, 16u);
    buf[1] = 2u;
    if (timed >= SECONDS) { /* a window from the middle of a step to the middle of another, and two points for its box */
        static const uint8_t window[12] = {17u, 0u, 0u, 0u, 5u, 0u, 3u, 0u, 30u, 0u, 100u, 50u};
        memcpy(buf + 4u, window, sizeof window);
    }
    if (fread(buf + 16u, 1, (size_t)sz, out) != (size_t)sz) {
        free(buf);
        goto fail;
    }
    int rc = write_file_all(path, buf, (size_t)sz + 16u);
    free(buf);
    fclose(in);
    fclose(runs);
    fclose(out);
    return rc;

fail:
    fclose(in);
    fclose(runs);
    fclose(out);
    return -1;
}

static int write_gpt2_seed(const char *path, size_t n, int timed, uint64_t pyr_thresh, uint32_t step)
{
    return write_gpt2_seed_slot(path, n, timed, pyr_thresh, step, 0u);
}

static int write_wm_seed(const char *path, size_t n, uint32_t max_bucket)
{
    FILE *spool = tmpfile();
    FILE *out = tmpfile();
    if (spool == NULL || out == NULL) {
        if (spool)
            fclose(spool);
        if (out)
            fclose(out);
        return -1;
    }
    struct wm_params p;
    if (wm_choose_params(INT64_C(1700000000), INT64_C(1700000000) + (int64_t)max_bucket * 60, 60u, &p, NULL) != 0)
        goto fail;
    for (size_t i = 0u; i < n; i++) {
        uint16_t bkt = (uint16_t)(i == 0u ? 0u : (i == n - 1u ? max_bucket : (i * 37u) % (max_bucket + 1u)));
        uint8_t b2[2] = {(uint8_t)bkt, (uint8_t)(bkt >> 8)};
        if (fwrite(b2, 1, 2u, spool) != 2u)
            goto fail;
    }
    if (fflush(spool) != 0 || fseeko(spool, 0, SEEK_SET) != 0)
        goto fail;
    struct wm_tmp_factory tf = {.open = seed_open_tmp, .ctx = NULL};
    uint64_t wm_bytes = 0u;
    uint32_t wm_crc = 0u;
    if (wm_write_section(out, spool, (uint64_t)n, &p, &tf, 16u * 1024u * 1024u, NULL, &wm_bytes, &wm_crc) != BUILD_OK)
        goto fail;
    if (fseeko(out, 0, SEEK_SET) != 0)
        goto fail;
    uint8_t *buf = malloc((size_t)wm_bytes + 24u);
    if (buf == NULL)
        goto fail;
    memset(buf, 0, 24u);
    buf[4] = (uint8_t)(max_bucket & 0xFFu);
    buf[5] = (uint8_t)(max_bucket >> 8);
    buf[10] = (uint8_t)(n & 0xFFu);
    buf[11] = (uint8_t)((n >> 8) & 0xFFu);
    /* Store valid wm_crc in ctrl[16..19] and t_step=60 in ctrl[20..23] so fuzz_wm_one opens cleanly! */
    buf[16] = (uint8_t)wm_crc;
    buf[17] = (uint8_t)(wm_crc >> 8);
    buf[18] = (uint8_t)(wm_crc >> 16);
    buf[19] = (uint8_t)(wm_crc >> 24);
    buf[20] = 60u;
    if (fread(buf + 24u, 1, (size_t)wm_bytes, out) != (size_t)wm_bytes) {
        free(buf);
        goto fail;
    }
    int rc = write_file_all(path, buf, (size_t)wm_bytes + 24u);
    free(buf);
    fclose(spool);
    fclose(out);
    return rc;

fail:
    fclose(spool);
    fclose(out);
    return -1;
}

static int gen_seeds(const char *root)
{
    char p[512];
    for (size_t i = 0u; i < sizeof TARGETS / sizeof TARGETS[0]; i++) {
        snprintf(p, sizeof p, "%s/%s", root, TARGETS[i].name);
        (void)mkdir(p, 0755);
    }

    /* 1. for64 seeds: valid encoded blocks (bw=0 duplicates, bw=7 small deltas, bw=64 full spread) + synth mode */
    {
        uint64_t keys[130];
        unsigned char enc[3u + FOR64_MAX_SUPER_BYTES];
        size_t elen = 0u;

        for (size_t i = 0u; i < 130u; i++)
            keys[i] = UINT64_C(42);
        if (for64_encode_super(keys, 130u, enc + 3u, FOR64_MAX_SUPER_BYTES, &elen) == 0) {
            enc[0] = 0u;
            enc[1] = 129u;
            enc[2] = 0u;
            snprintf(p, sizeof p, "%s/for64/seed_dup.bin", root);
            if (write_file_all(p, enc, elen + 3u) != 0)
                return 1;
        }
        for (size_t i = 0u; i < 130u; i++)
            keys[i] = UINT64_C(1000) + (uint64_t)i * 73u;
        if (for64_encode_super(keys, 130u, enc + 3u, FOR64_MAX_SUPER_BYTES, &elen) == 0) {
            enc[0] = 0u;
            enc[1] = 129u;
            enc[2] = 0u;
            snprintf(p, sizeof p, "%s/for64/seed_linear.bin", root);
            if (write_file_all(p, enc, elen + 3u) != 0)
                return 1;
        }
        uint8_t synth[32] = {1u, 64u, 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 0xFFu, 0x7Fu, 0x80u, 0x01u, 0x00u};
        snprintf(p, sizeof p, "%s/for64/seed_synth.bin", root);
        if (write_file_all(p, synth, sizeof synth) != 0)
            return 1;
    }

    /* 2. gpt2 seeds: empty, small untimed, small timed, multi-block pyramid+pad timed, two slot files: the time index of
     * the first counts from the slot's start, that of the second from inside it. Three of them also with the points by time */
    snprintf(p, sizeof p, "%s/gpt2/seed_empty.bin", root);
    if (write_gpt2_seed(p, 0u, 0, 4096u, 60u) != 0)
        return 1;
    snprintf(p, sizeof p, "%s/gpt2/seed_small_untimed.bin", root);
    if (write_gpt2_seed(p, 128u, 0, 4096u, 60u) != 0)
        return 1;
    snprintf(p, sizeof p, "%s/gpt2/seed_small_timed.bin", root);
    if (write_gpt2_seed(p, 200u, 1, 4096u, 60u) != 0)
        return 1;
    snprintf(p, sizeof p, "%s/gpt2/seed_pyramid_timed.bin", root);
    if (write_gpt2_seed(p, 4500u, 1, 4096u, 60u) != 0)
        return 1;
    snprintf(p, sizeof p, "%s/gpt2/seed_slot_from_start.bin", root);
    if (write_gpt2_seed_slot(p, 40u, 1, 4096u, 60u, 2u) != 0)
        return 1;
    snprintf(p, sizeof p, "%s/gpt2/seed_slot_from_inside.bin", root);
    if (write_gpt2_seed_slot(p, 40u, 1, 4096u, 60u, 1001u) != 0)
        return 1;

    snprintf(p, sizeof p, "%s/gpt2/seed_by_time_small.bin", root);
    if (write_gpt2_seed(p, 200u, 2, 4096u, 60u) != 0)
        return 1;
    snprintf(p, sizeof p, "%s/gpt2/seed_by_time_pyramid.bin", root);
    if (write_gpt2_seed(p, 4500u, 2, 4096u, 60u) != 0)
        return 1;
    snprintf(p, sizeof p, "%s/gpt2/seed_by_time_slot.bin", root);
    if (write_gpt2_seed_slot(p, 40u, 2, 4096u, 60u, 1001u) != 0)
        return 1;

    /* Files that know their points' seconds: a small one, one with a pyramid and the points by time, a slot file */
    snprintf(p, sizeof p, "%s/gpt2/seed_seconds_small.bin", root);
    if (write_gpt2_seed(p, 200u, 1 + SECONDS, 4096u, 60u) != 0)
        return 1;
    snprintf(p, sizeof p, "%s/gpt2/seed_seconds_by_time.bin", root);
    if (write_gpt2_seed(p, 4500u, 2 + SECONDS, 4096u, 45u) != 0)
        return 1;
    snprintf(p, sizeof p, "%s/gpt2/seed_seconds_slot.bin", root);
    if (write_gpt2_seed_slot(p, 40u, 1 + SECONDS, 4096u, 60u, 1001u) != 0)
        return 1;

    /* 3. wm seeds: 1-bit constant, 8-bit multi-line, 448-multiple sentinel, 16-bit */
    snprintf(p, sizeof p, "%s/wm/seed_1bit.bin", root);
    if (write_wm_seed(p, 64u, 0u) != 0)
        return 1;
    snprintf(p, sizeof p, "%s/wm/seed_8bit.bin", root);
    if (write_wm_seed(p, 600u, 199u) != 0)
        return 1;
    snprintf(p, sizeof p, "%s/wm/seed_sentinel448.bin", root);
    if (write_wm_seed(p, 896u, 15u) != 0)
        return 1;
    snprintf(p, sizeof p, "%s/wm/seed_16bit.bin", root);
    if (write_wm_seed(p, 128u, 65000u) != 0)
        return 1;
    /* 29,000 pts > 64*448 (28,672): exercises multi-chunk (cpl=2) WM coalescing (~4.4 KiB, 1 bit). */
    snprintf(p, sizeof p, "%s/wm/seed_2chunk.bin", root);
    if (write_wm_seed(p, 29000u, 1u) != 0)
        return 1;

    /* 4. http seeds: tile + histogram + count + export + metrics + pipelined + If-None-Match + smuggling */
    const char *http_seeds[] = {
        ("GET /tiles/tdrive/11/1686/776.png?t0=1700000000&t1=1700000900&max=50&v=0123456789abcdef0123456789abcdef "
         "HTTP/1.1\r\nHost: 127.0.0.1:8080\r\nIf-None-Match: \"0123456789abcdef-fedcba9876543210\"\r\n\r\n"),
        "GET /api/datasets/tdrive/histogram?bbox=116.0,39.5,117.0,40.5&bins=128 HTTP/1.1\r\nHost: localhost\r\n\r\n",
        "\r\nHEAD /metrics HTTP/1.1\r\nHost: [::1]:8080\r\nIf-None-Match: *\r\n\r\nGET / HTTP/1.1\r\nHost: localhost\r\n\r\n",
        "GET /api/datasets/v1/export.csv?bbox=-180,-85,180,85&limit=100 HTTP/1.0\r\nConnection: keep-alive\r\n\r\n",
        "POST /api/datasets HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
    };
    for (size_t i = 0u; i < sizeof http_seeds / sizeof http_seeds[0]; i++) {
        snprintf(p, sizeof p, "%s/http/seed_%zu.bin", root, i);
        if (write_file_all(p, (const uint8_t *)http_seeds[i], strlen(http_seeds[i])) != 0)
            return 1;
    }

    /* 5. import seeds: CSV timed, TSV, polyline, GPX, timed header */
    {
        const char *csv = "\x01" "lon,lat,ts\n116.391,39.907,2024-01-01T00:00:00Z\n0,0,1700000000\n999,10,bad\n";
        snprintf(p, sizeof p, "%s/import/seed_csv.bin", root);
        if (write_file_all(p, (const uint8_t *)csv, strlen(csv)) != 0)
            return 1;

        const char *gpx = "\x20" "<gpx><trkpt lat=\"39.907\" lon=\"116.391\"/><trkpt lon='-8.6' lat='41.1'></trkpt></gpx>";
        snprintf(p, sizeof p, "%s/import/seed_gpx.bin", root);
        if (write_file_all(p, (const uint8_t *)gpx, strlen(gpx)) != 0)
            return 1;

        const char *poly = "\x30" "\"[[-8.61,41.14],[-8.62,41.15],[0,0]]\"\n";
        snprintf(p, sizeof p, "%s/import/seed_poly.bin", root);
        if (write_file_all(p, (const uint8_t *)poly, strlen(poly)) != 0)
            return 1;

        uint8_t th[1u + IMPORT_TIMED_HEADER_SIZE];
        th[0] = 0u;
        import_encode_timed_header(th + 1u, 12345u);
        snprintf(p, sizeof p, "%s/import/seed_thdr.bin", root);
        if (write_file_all(p, th, sizeof th) != 0)
            return 1;
    }

    /* 6. zones: bytes that choose corners, the zones that these give, and tables with and without times */
    uint8_t *seed = NULL;
    size_t size = 0u;
    for (unsigned k = 0u; (size = fuzz_zones_seed(k, &seed)) != 0u; k++) {
        snprintf(p, sizeof p, "%s/zones/seed_%02u.%s", root, k, k < 6u ? "bin" : k < 12u ? "gpzone" : "gpzt");
        const int failed = write_file_all(p, seed, size);
        free(seed);
        if (failed)
            return 1;
    }
    return 0;
}

#endif

/* Gives the target every file of the folder whose name ends like this. */
static int replay_dir(const struct target_entry *t, const char *dir_path, const char *ending, size_t *ran_out)
{
    DIR *d = opendir(dir_path);
    if (d == NULL) {
        fprintf(stderr, "fuzz_replay: cannot open %s: %s\n", dir_path, strerror(errno));
        return -1;
    }
    char **names = NULL;
    size_t cnt = 0u, cap = 0u;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const size_t len = strlen(de->d_name), end = strlen(ending);
        if (de->d_name[0] == '.' || len < end || strcmp(de->d_name + len - end, ending) != 0)
            continue;
        if (cnt == cap) {
            size_t ncap = cap == 0u ? 32u : cap * 2u;
            char **nn = realloc(names, ncap * sizeof *nn);
            if (nn == NULL) {
                closedir(d);
                for (size_t i = 0u; i < cnt; i++)
                    free(names[i]);
                free(names);
                return -1;
            }
            names = nn;
            cap = ncap;
        }
        names[cnt] = strdup(de->d_name);
        if (names[cnt] == NULL) {
            closedir(d);
            for (size_t i = 0u; i < cnt; i++)
                free(names[i]);
            free(names);
            return -1;
        }
        cnt++;
    }
    closedir(d);
    if (cnt == 0u) {
        free(names);
        fprintf(stderr, "fuzz_replay: empty corpus directory %s\n", dir_path);
        return -1;
    }
    qsort(names, cnt, sizeof *names, cmp_str);
    for (size_t i = 0u; i < cnt; i++) {
        char path[1024];
        snprintf(path, sizeof path, "%s/%s", dir_path, names[i]);
        size_t len = 0u;
        uint8_t *buf = read_file_all(path, &len);
        if (buf == NULL) {
            fprintf(stderr, "fuzz_replay: failed reading %s\n", path);
            for (size_t j = 0u; j < cnt; j++)
                free(names[j]);
            free(names);
            return -1;
        }
        (void)t->fn(buf, len);
        free(buf);
        (*ran_out)++;
    }
    for (size_t i = 0u; i < cnt; i++)
        free(names[i]);
    free(names);
    return 0;
}

int main(int argc, char **argv)
{
#ifndef GPSTILES_WASM
    if (argc == 3 && strcmp(argv[1], "--gen-seeds") == 0)
        return gen_seeds(argv[2]);
#endif

    const char *root = argc >= 2 ? argv[1] : "tests/fuzz/corpus";
    size_t total = 0u;
    for (size_t i = 0u; i < sizeof TARGETS / sizeof TARGETS[0]; i++) {
        char dir[512];
        snprintf(dir, sizeof dir, "%s/%s", root, TARGETS[i].name);
        size_t ran = 0u;
        if (replay_dir(&TARGETS[i], dir, "", &ran) != 0)
            return 1;
        total += ran;
    }
#ifdef GPSTILES_WASM
    if (fuzz_sidecar_answers() < 28u) {
        fprintf(stderr, "fuzz-replay: vacuous corpus (%" PRIu64 " answers compared)\n", fuzz_sidecar_answers());
        return 1;
    }
    printf("fuzz-replay %zu sidecars passed (%" PRIu64 " answers the same as the files' own)", total, fuzz_sidecar_answers());
#else
    if (fuzz_gpt2_verified_hits() < 3u || fuzz_gpt2_by_time_hits() < 3u || fuzz_gpt2_seconds_hits() < 3u || fuzz_gpt2_values_hits() < 3u || fuzz_gpt2_tracks_hits() < 3u || fuzz_gpt2_said() < 100u || fuzz_wm_open_hits() < 3u || fuzz_http_ok_hits() < 3u ||
        fuzz_counts_ok_hits() < 3u || fuzz_manifest_ok_hits() < 3u || fuzz_zones_counted_hits() < 3u || fuzz_zones_answer_hits() < 3u) {
        fprintf(stderr,
                "fuzz-replay: vacuous corpus (gpt2_verified=%" PRIu64 " wm_open=%" PRIu64 " http_ok=%" PRIu64
                " counts_ok=%" PRIu64 " manifest_ok=%" PRIu64 " zones_counted=%" PRIu64 " zonal_answers=%" PRIu64 ", need >= 3 each)\n",
                fuzz_gpt2_verified_hits(), fuzz_wm_open_hits(), fuzz_http_ok_hits(), fuzz_counts_ok_hits(),
                fuzz_manifest_ok_hits(), fuzz_zones_counted_hits(), fuzz_zones_answer_hits());
        return 1;
    }
    printf("fuzz-replay %zu inputs across 8 targets passed (gpt2_verified=%" PRIu64 " wm_open=%" PRIu64
           " http_ok=%" PRIu64 " counts_ok=%" PRIu64 " manifest_ok=%" PRIu64 " zones_counted=%" PRIu64 " zonal_answers=%" PRIu64 ")",
           total, fuzz_gpt2_verified_hits(), fuzz_wm_open_hits(), fuzz_http_ok_hits(), fuzz_counts_ok_hits(),
           fuzz_manifest_ok_hits(), fuzz_zones_counted_hits(), fuzz_zones_answer_hits());
#endif
    fflush(stdout); /* a target that finds something ends the program */
    size_t golden = 0u;
    for (size_t i = 0u; argc >= 3 && i < 2u * (sizeof TARGETS / sizeof TARGETS[0]); i++) {
        const struct target_entry *t = &TARGETS[i / 2u];
        if (t->golden[i % 2u] != NULL && replay_dir(t, argv[2], t->golden[i % 2u], &golden) != 0)
            return 1;
    }
    if (golden != 0u)
        printf(", and %zu golden files", golden);
    putchar('\n');
    return 0;
}
