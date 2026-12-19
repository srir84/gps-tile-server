/* bench_kernels.c: standalone profile-gated micro-kernel benchmark for FOR-64 decode/validate/
 * lower_bound and zlib CRC-32 across real T-Drive superblocks and synthetic bit-widths (DESIGN §12.9,
 * step 29). Never linked into production build/gpstiles. */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#include "for64.h"
#include "gpt2.h"
#include "verify.h"

static double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static double safe_dt(double dt)
{
    return dt > 1e-9 ? dt : 1e-9;
}

static uint32_t le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t le64(const unsigned char *p)
{
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

static void bench_one_width(unsigned bw, size_t n_keys, int iters, int lb_iters)
{
    uint64_t keys[FOR64_SUPER];
    uint64_t out[FOR64_SUPER];
    unsigned char buf[FOR64_MAX_SUPER_BYTES];

    uint64_t hi_bit = bw == 0u ? 0u : (UINT64_C(1) << (bw - 1u));
    uint64_t mask = bw == 0u ? 0u : (bw == 64u ? UINT64_MAX : ((UINT64_C(1) << bw) - 1u));
    for (size_t sb = 0u; sb < n_keys; sb += FOR64_BLOCK) {
        uint64_t base = sb == 0u ? 0u : keys[sb - 1u];
        keys[sb] = base;
        for (size_t i = 1u; i < FOR64_BLOCK && sb + i < n_keys; i++) {
            uint64_t d;
            if (bw == 0u) {
                d = 0u;
            } else if (i == FOR64_BLOCK - 1u) {
                d = hi_bit | ((UINT64_C(0x5555555555555555) & mask));
            } else {
                d = ((uint64_t)i * (hi_bit / FOR64_BLOCK));
            }
            if (d < keys[sb + i - 1u] - base)
                d = keys[sb + i - 1u] - base;
            if (UINT64_MAX - base < d)
                d = UINT64_MAX - base;
            keys[sb + i] = base + d;
        }
    }

    size_t clen = 0u;
    if (for64_encode_super(keys, n_keys, buf, sizeof buf, &clen) != 0) {
        fprintf(stderr, "encode failed bw=%u n=%zu\n", bw, n_keys);
        exit(1);
    }

    /* Count how many 64-key subblocks actually encoded at exact requested width bw. */
    size_t n_blocks = (n_keys + FOR64_BLOCK - 1u) / FOR64_BLOCK;
    size_t exact_bw_blocks = 0u;
    size_t off = 2u * n_blocks; /* skip 2-byte rel_off directory */
    for (size_t b = 0u; b < n_blocks; b++) {
        unsigned b_act = buf[off + 8u];
        if (b_act == bw)
            exact_bw_blocks++;
        size_t cnt = n_keys - b * FOR64_BLOCK < FOR64_BLOCK ? n_keys - b * FOR64_BLOCK : FOR64_BLOCK;
        size_t pay = cnt > 1u ? ((cnt - 1u) * (size_t)b_act + 7u) / 8u : 0u;
        off += 9u + pay;
    }
    if (exact_bw_blocks != n_blocks) {
        fprintf(stderr, "bench_kernels: bw=%u only achieved %zu/%zu exact blocks\n", bw, exact_bw_blocks, n_blocks);
        exit(1);
    }

    volatile uint64_t sink = 0u;
    double t0 = now_sec();
    for (int it = 0; it < iters; it++) {
        if (for64_decode_super(buf, clen, n_keys, out) != 0)
            exit(1);
        sink ^= out[(size_t)it % n_keys];
    }
    double dt_dec = safe_dt(now_sec() - t0);

    t0 = now_sec();
    for (int it = 0; it < iters; it++) {
        uint64_t f = 0u, l = 0u;
        if (for64_validate_super(buf, clen, n_keys, &f, &l) != 0)
            exit(1);
        sink ^= f ^ l;
    }
    double dt_val = safe_dt(now_sec() - t0);

    t0 = now_sec();
    for (int it = 0; it < lb_iters; it++) {
        size_t idx = 0u;
        uint64_t q = keys[(size_t)((uint64_t)it * 2654435761u) % n_keys];
        if (for64_lower_bound(buf, clen, n_keys, 0u, n_keys, q, &idx, NULL) != 0)
            exit(1);
        sink ^= (uint64_t)idx;
    }
    double dt_lb = safe_dt(now_sec() - t0);

    t0 = now_sec();
    uint32_t csum = 0u;
    for (int it = 0; it < iters; it++)
        csum ^= (uint32_t)crc32(0u, buf, (uInt)clen);
    double dt_crc = safe_dt(now_sec() - t0);
    sink ^= csum;
    (void)sink;

    double dec_gbs = ((double)clen * (double)iters) / (dt_dec * 1e9);
    double dec_nsk = (dt_dec * 1e9) / ((double)n_keys * (double)iters);
    double val_nsk = (dt_val * 1e9) / ((double)n_keys * (double)iters);
    double lb_nsq = (dt_lb * 1e9) / (double)lb_iters;
    double crc_gbs = ((double)clen * (double)iters) / (dt_crc * 1e9);
    printf("%-4u %5zu %3zu/%-3zu %7zu %10.2f %10.3f %10.3f %10.1f %10.2f\n", bw, n_keys, exact_bw_blocks, n_blocks,
           clen, dec_gbs, dec_nsk, val_nsk, lb_nsq, crc_gbs);
}

static void bench_synthetic_widths(void)
{
    /* bw <= 57 fits all 64 monotonic subblocks inside uint64_t (64/64 exact width);
     * bw = 63, 64 use a true 64-key single-block superblock (1/1 exact width) so no zero-width
     * tail blocks skew the timing! */
    static const unsigned full_widths[] = {0u, 1u, 7u, 8u, 12u, 16u, 20u, 24u, 32u, 40u, 56u, 57u};
    static const unsigned wide_widths[] = {63u, 64u};

    printf("=== Synthetic FOR-64 micro-kernel (exact-width subblocks verified) ===\n");
    printf("%-4s %5s %7s %7s %10s %10s %10s %10s %10s\n", "bw", "keys", "exact_b", "bytes", "dec_GB/s", "dec_ns/k",
           "val_ns/k", "lb_ns/q", "crc_GB/s");
    for (size_t i = 0u; i < sizeof full_widths / sizeof full_widths[0]; i++)
        bench_one_width(full_widths[i], FOR64_SUPER, 15000, 300000);
    for (size_t i = 0u; i < sizeof wide_widths / sizeof wide_widths[0]; i++)
        bench_one_width(wide_widths[i], FOR64_BLOCK, 500000, 300000);
}

static int bench_real_gpt2(const char *path)
{
    int fd;
    do {
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        fprintf(stderr, "bench_kernels: cannot open %s: %s\n", path, strerror(errno));
        return 1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < GPT2_HEADER_SIZE) {
        fprintf(stderr, "bench_kernels: invalid dataset file %s\n", path);
        close(fd);
        return 1;
    }
    size_t fsz = (size_t)st.st_size;
    unsigned char *raw = malloc(fsz);
    if (raw == NULL) {
        fprintf(stderr, "bench_kernels: out of memory reading %s\n", path);
        close(fd);
        return 1;
    }
    size_t done = 0u;
    while (done < fsz) {
        ssize_t g = pread(fd, raw + done, fsz - done, (off_t)done);
        if (g < 0 && errno == EINTR)
            continue;
        if (g <= 0) {
            fprintf(stderr, "bench_kernels: read error on %s\n", path);
            free(raw);
            close(fd);
            return 1;
        }
        done += (size_t)g;
    }
    close(fd);

    /* Validate ENTIRE file before reading any header offset! */
    struct verify_result vr;
    if (tilefile_verify_buf(raw, fsz, &vr) != VERIFY_OK || vr.format != 2 || vr.count == 0u || vr.superblocks == 0u) {
        fprintf(stderr, "bench_kernels: %s failed v2 verify (%s: %s)\n", path, vr.section, vr.message);
        free(raw);
        return 1;
    }

    uint64_t count = vr.count;
    uint64_t B = vr.superblocks;
    uint64_t pyr_off = le64(raw + 304);
    uint64_t dir_off = le64(raw + 312);
    uint64_t pidx_off = le64(raw + 320);
    uint64_t pidx_count = le64(raw + 288);
    uint64_t wm_off = le64(raw + 344);
    uint64_t wm_bytes = le64(raw + 352);
    uint64_t bo_off = dir_off + B * 8u;
    uint64_t sb_bytes = pyr_off - GPT2_HEADER_SIZE;
    uint64_t pyr_bytes = dir_off - pyr_off;
    uint64_t dir_bytes = pidx_off - dir_off;
    uint64_t pidx_bytes = pidx_count * GPT2_PENTRY_WIRE_SIZE;
    uint64_t all_crc_bytes = GPT2_HEADER_SIZE + sb_bytes + pyr_bytes + dir_bytes + 2u * pidx_bytes + wm_bytes;

    uint64_t out[FOR64_SUPER];
    volatile uint64_t sink = 0u;
    const int reps = 5;

    double t0 = now_sec();
    for (int r = 0; r < reps; r++) {
        for (uint64_t b = 0u; b < B; b++) {
            uint64_t o0 = le64(raw + bo_off + b * 8u);
            uint64_t o1 = le64(raw + bo_off + (b + 1u) * 8u);
            size_t bn = (size_t)(count - b * FOR64_SUPER < FOR64_SUPER ? count - b * FOR64_SUPER : FOR64_SUPER);
            if (for64_decode_super(raw + o0, (size_t)(o1 - o0), bn, out) != 0) {
                free(raw);
                return 1;
            }
            sink ^= out[0];
        }
    }
    double dt_dec = safe_dt((now_sec() - t0) / (double)reps);

    /* Time zlib crc32 across EVERY checksummed section verify hashes (header, SBs, pyramid blobs,
     * directory, pidx x2, and full WM chunks + header/tables) so the 10% gate is apples-to-apples! */
    t0 = now_sec();
    for (int r = 0; r < reps; r++) {
        uint32_t acc = (uint32_t)crc32(0u, raw, GPT2_HEADER_SIZE);
        for (uint64_t b = 0u; b < B; b++) {
            uint64_t o0 = le64(raw + bo_off + b * 8u);
            uint64_t o1 = le64(raw + bo_off + (b + 1u) * 8u);
            acc ^= (uint32_t)crc32(0u, raw + o0, (uInt)(o1 - o0));
        }
        if (pyr_bytes > 0u)
            acc ^= (uint32_t)crc32(0u, raw + pyr_off, (uInt)pyr_bytes);
        acc ^= (uint32_t)crc32(0u, raw + dir_off, (uInt)dir_bytes);
        if (pidx_bytes > 0u) {
            acc ^= (uint32_t)crc32(0u, raw + pidx_off, (uInt)pidx_bytes);
            acc ^= (uint32_t)crc32(0u, raw + pidx_off, (uInt)pidx_bytes);
        }
        if (wm_bytes > 0u)
            acc ^= (uint32_t)crc32(0u, raw + wm_off, (uInt)wm_bytes);
        sink ^= acc;
    }
    double dt_crc = safe_dt((now_sec() - t0) / (double)reps);

    t0 = now_sec();
    for (int r = 0; r < 3; r++) {
        if (tilefile_verify_buf(raw, fsz, &vr) != VERIFY_OK) {
            free(raw);
            return 1;
        }
    }
    double dt_ver = safe_dt((now_sec() - t0) / 3.0);

    double for64_pct = 100.0 * dt_dec / dt_ver;
    double crc_pct = 100.0 * dt_crc / dt_ver;
    const char *decision = (for64_pct <= 10.0 && crc_pct <= 10.0) ? "keep_clean_c11" : "optimize_candidate";

    printf("\n=== Real dataset: %s (%" PRIu64 " pts, %" PRIu64 " superblocks, %.2f MiB SB, %.2f MiB total CRC'd) ===\n",
           path, count, B, (double)sb_bytes / (1024.0 * 1024.0), (double)all_crc_bytes / (1024.0 * 1024.0));
    printf("for64_decode_super: %.2f ms (%.2f GB/s comp, %.2f ns/key, %.1f%% of verify)\n", dt_dec * 1e3,
           (double)sb_bytes / (dt_dec * 1e9), (dt_dec * 1e9) / (double)count, for64_pct);
    printf("zlib crc32 (all):   %.2f ms (%.2f GB/s, %.1f%% of verify)\n", dt_crc * 1e3,
           (double)all_crc_bytes / (dt_crc * 1e9), crc_pct);
    printf("full verify_buf:    %.2f ms (includes 25-zoom stats + lockstep pyramid + WM)\n", dt_ver * 1e3);
    printf("PROFILE_GATE: for64_pct=%.2f crc_pct=%.2f threshold_pct=10.00 decision=%s\n", for64_pct, crc_pct,
           decision);
    (void)sink;
    free(raw);
    return 0;
}

int main(int argc, char **argv)
{
    bench_synthetic_widths();
    if (argc >= 2)
        return bench_real_gpt2(argv[1]);
    return 0;
}
