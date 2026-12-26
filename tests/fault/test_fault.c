/* test_fault.c: SQLite-style Nth malloc/pread/write/fsync/pthread fault injection sweep
 * (DESIGN §12.9, TESTING §9, step 29).
 * catches: memory leaks, null derefs, half-initialized TLS/cache corruption, wrong error-code
 * mapping (e.g. DATA_ERROR/WRITE_ERROR on OOM or EIO), silent 1-element short-write success,
 * thread-spawn failure crashes, and missed mid-verify ctime/rename/truncation mutations. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../../include/gpstiles.h"
#include "../zone_bytes.h"
#include "ahead.h"
#include "area.h"
#include "arrow_abi.h"
#include "build.h"
#include "cache.h"
#include "countswire.h"
#include "fault_inject.h"
#include "geo.h"
#include "gpt2.h"
#include "import.h"
#include "manifest.h"
#include "radix.h"
#include "render.h"
#include "sys.h"
#include "threadctx.h"
#include "tilefile.h"
#include "unpack.h"
#include "verify.h"
#include "wm.h"
#include "www.h"
#include "zones.h"
#include "ztable.h"

static uint64_t g_total_sweeps;
static uint64_t g_total_faults_injected;

static void failf(const char *what, uint64_t n, int sticky, const char *detail)
{
    fi_disarm();
    fprintf(stderr, "FAIL test_fault [%s N=%" PRIu64 " sticky=%d]: %s\n", what, n, sticky, detail);
    exit(1);
}

static void put64(unsigned char *p, uint64_t v)
{
    for (unsigned k = 0u; k < 8u; k++)
        p[k] = (unsigned char)(v >> (8u * k));
}

struct tmp_counter {
    uint64_t opened;
};

static FILE *counted_open_tmp(void *ctx)
{
    struct tmp_counter *tc = ctx;
    FILE *f = sys_tmpfile();
    if (f != NULL && tc != NULL)
        tc->opened++;
    return f;
}

static unsigned char *read_stream_all(FILE *f, size_t *len_out)
{
    if (fseeko(f, 0, SEEK_END) != 0)
        return NULL;
    off_t sz = ftello(f);
    if (sz < 0 || fseeko(f, 0, SEEK_SET) != 0)
        return NULL;
    unsigned char *buf = malloc((size_t)sz + 1u);
    if (buf == NULL)
        return NULL;
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        return NULL;
    }
    *len_out = (size_t)sz;
    return buf;
}

static int write_temp_fd(const unsigned char *buf, size_t len)
{
    char tmpl[] = "/tmp/gpstiles_fi_XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0)
        return -1;
    unlink(tmpl);
    size_t done = 0u;
    while (done < len) {
        ssize_t w = write(fd, buf + done, len - done);
        if (w <= 0) {
            close(fd);
            return -1;
        }
        done += (size_t)w;
    }
    return fd;
}

/* Added to `timed`: the file knows each point's second. */
enum { SECONDS = 4 };

/* Builds a clean reference .pts + .gpt/.gpt2 buffer with fault injection disarmed. `timed`: 2 for the points also in the order of
 * their times, 3 for that with most points at one time. */
static unsigned char *build_ref(size_t n, int timed, enum build_format fmt, uint64_t pyr_thresh, size_t *len_out,
                                unsigned char **pts_out, size_t *pts_len_out)
{
    fi_disarm();
    FILE *in = tmpfile();
    FILE *runs = tmpfile();
    FILE *out = tmpfile();
    if (in == NULL || runs == NULL || out == NULL)
        exit(2);
    if (timed) {
        unsigned char thdr[IMPORT_TIMED_HEADER_SIZE];
        import_encode_timed_header(thdr, (uint64_t)n);
        if (fwrite(thdr, 1, sizeof thdr, in) != sizeof thdr)
            exit(2);
    }
    const size_t once = n > 75000u ? n / 32u : 0u; /* a large file comes back to its places, but not to these: they lie before the others */
    for (size_t i = 0u; i < n; i++) {
        const size_t place = i < once ? i : i % 75000u;
        const uint32_t corner = i < once ? UINT32_C(0x08000000) : UINT32_C(0x10000000);
        uint32_t x = corner + (uint32_t)((place * 7919u) & 0x00FFFFFFu);
        uint32_t y = corner + (uint32_t)((place * 6271u) & 0x00FFFFFFu);
        unsigned char rec[16];
        put64(rec, geo_code(x, y));
        put64(rec + 8, (uint64_t)(INT64_C(1700000000) + (int64_t)(((timed & 3) == 3 && i % 8u != 0u ? 30u : i % 64u) * 60u) +
                                  (timed & SECONDS ? (int64_t)(i * 7u % 60u) : 0)));
        if (fwrite(rec, 1, timed ? 16u : 8u, in) != (timed ? 16u : 8u))
            exit(2);
    }
    if (fflush(in) != 0)
        exit(2);
    if (pts_out != NULL)
        *pts_out = read_stream_all(in, pts_len_out);
    if (fseeko(in, 0, SEEK_SET) != 0)
        exit(2);
    struct build *b = build_start(65536u, runs);
    if (b == NULL || build_add_mode(b, in, timed ? 2 : 1) != BUILD_OK)
        exit(2);
    struct build_finish_opts opts = {.format = fmt,
                                     .pyr_thresh = pyr_thresh,
                                     .time_step = 60u,
                                     .by_time = (timed & 3) >= 2,
                                     .seconds = (timed & SECONDS) != 0,
                                     .min_time_step_out = NULL,
                                     .open_tmp = NULL};
    struct build_header hdr;
    size_t runs_used = 0u;
    if (build_finish_opts(b, out, &opts, &hdr, &runs_used) != BUILD_OK)
        exit(2);
    build_free(b);
    unsigned char *buf = read_stream_all(out, len_out);
    fclose(in);
    fclose(runs);
    fclose(out);
    return buf;
}

/* ---- 1. gpt2_open_fd & tilefile_verify_fd sweeps (alloc + pread EIO/EINTR/SHORT/EOF) ---- */

static void sweep_open_and_verify(const unsigned char *v2_buf, size_t v2_len, const unsigned char *v1_buf,
                                  size_t v1_len)
{
    int v2_fd = write_temp_fd(v2_buf, v2_len);
    int v1_fd = write_temp_fd(v1_buf, v1_len);
    if (v2_fd < 0 || v1_fd < 0)
        failf("setup", 0, 0, "write_temp_fd failed");

    struct verify_result ref_vr2, ref_vr1;
    if (tilefile_verify_fd(v2_fd, (uint64_t)v2_len, &ref_vr2) != VERIFY_OK ||
        tilefile_verify_fd(v1_fd, (uint64_t)v1_len, &ref_vr1) != VERIFY_OK)
        failf("setup", 0, 0, "baseline verify failed");
    if (ref_vr2.pyramid_tiles == 0u)
        failf("setup", 0, 0, "v2 fixture expected non-zero pyramid_tiles");

    /* 1a. gpt2_open_fd under FI_ALLOC (one-shot & sticky) */
    for (int sticky = 0; sticky <= 1; sticky++) {
        uint64_t total_inj = 0u;
        for (uint64_t n = 1u;; n++) {
            int dup_fd = dup(v2_fd);
            if (dup_fd < 0)
                failf("gpt2_open_fd_alloc", n, sticky, "dup failed");
            fi_reset_all();
            fi_arm(FI_ALLOC, n, sticky, FI_ACT_ENOMEM);
            struct gpt2_file *g = NULL;
            struct build_header hdr;
            memset(&hdr, 0, sizeof hdr);
            enum tilefile_status st = gpt2_open_fd(dup_fd, (uint64_t)v2_len, &g, &hdr);
            uint64_t inj = fi_injected(FI_ALLOC);
            fi_disarm();
            g_total_sweeps++;
            g_total_faults_injected += inj;
            total_inj += inj;
            if (inj == 0u) {
                if (st != TILEFILE_OK || g == NULL || hdr.count != ref_vr2.count)
                    failf("gpt2_open_fd_alloc", n, sticky, "unfaulted open failed");
                gpt2_close(g);
                break;
            }
            if (st == TILEFILE_OK) {
                /* Verify handle is completely usable if an internal optional alloc failed safely. */
                struct tilefile tf_chk;
                memset(&tf_chk, 0, sizeof tf_chk);
                tf_chk.header = hdr;
                tf_chk.format = TILEFILE_FORMAT_V2;
                tf_chk.size = (uint64_t)v2_len;
                tf_chk.v2 = g;
                struct area_box full = {.x0 = 0u, .y0 = 0u, .x1 = UINT32_MAX, .y1 = UINT32_MAX};
                uint64_t cnt_chk = 0u;
                if (g == NULL || hdr.count != ref_vr2.count || !tilefile_has_time(&tf_chk) ||
                    area_count_checked(&tf_chk, &full, &cnt_chk, NULL) != AREA_OK || cnt_chk != ref_vr2.count)
                    failf("gpt2_open_fd_alloc", n, sticky, "TILEFILE_OK on fault returned broken handle");
                gpt2_close(g);
            } else {
                close(dup_fd); /* contract: caller still owns fd on error */
                if (st != TILEFILE_NO_MEMORY)
                    failf("gpt2_open_fd_alloc", n, sticky, "alloc fault did not return TILEFILE_NO_MEMORY");
            }
        }
        if (total_inj == 0u)
            failf("gpt2_open_fd_alloc", 0, sticky, "vacuous: zero alloc faults injected");
    }

    /* 1b. gpt2_open_fd under FI_PREAD (EIO -> OPEN_ERROR, EOF -> CORRUPT, EINTR/SHORT -> OK) */
    const enum fi_action pread_acts[4] = {FI_ACT_EIO, FI_ACT_EOF, FI_ACT_EINTR, FI_ACT_SHORT};
    for (size_t ai = 0u; ai < 4u; ai++) {
        enum fi_action act = pread_acts[ai];
        uint64_t total_inj = 0u;
        for (uint64_t n = 1u;; n++) {
            int dup_fd = dup(v2_fd);
            if (dup_fd < 0)
                failf("gpt2_open_fd_pread", n, 0, "dup failed");
            fi_reset_all();
            fi_arm(FI_PREAD, n, 0, act);
            struct gpt2_file *g = NULL;
            struct build_header hdr;
            memset(&hdr, 0, sizeof hdr);
            enum tilefile_status st = gpt2_open_fd(dup_fd, (uint64_t)v2_len, &g, &hdr);
            uint64_t inj = fi_injected(FI_PREAD);
            fi_disarm();
            g_total_sweeps++;
            g_total_faults_injected += inj;
            total_inj += inj;
            if (inj == 0u) {
                if (st != TILEFILE_OK || g == NULL)
                    failf("gpt2_open_fd_pread", n, 0, "unfaulted open failed");
                gpt2_close(g);
                break;
            }
            if (act == FI_ACT_EINTR || act == FI_ACT_SHORT) {
                if (st != TILEFILE_OK || g == NULL || hdr.count != ref_vr2.count)
                    failf("gpt2_open_fd_pread", n, 0, "EINTR/SHORT retry failed on gpt2_open_fd");
                gpt2_close(g);
            } else if (act == FI_ACT_EIO) {
                if (st == TILEFILE_OK) {
                    gpt2_close(g);
                    failf("gpt2_open_fd_pread", n, 0, "EIO unexpectedly succeeded");
                }
                close(dup_fd);
                if (st != TILEFILE_OPEN_ERROR)
                    failf("gpt2_open_fd_pread", n, 0, "pread EIO did not return TILEFILE_OPEN_ERROR");
            } else { /* EOF */
                if (st == TILEFILE_OK) {
                    gpt2_close(g);
                    failf("gpt2_open_fd_pread", n, 0, "EOF unexpectedly succeeded");
                }
                close(dup_fd);
                if (st != TILEFILE_CORRUPT)
                    failf("gpt2_open_fd_pread", n, 0, "pread EOF did not return TILEFILE_CORRUPT");
            }
        }
        if (total_inj == 0u)
            failf("gpt2_open_fd_pread", 0, (int)ai, "vacuous: zero pread faults injected");
    }

    /* 1c. tilefile_verify_fd (v2 & v1) under FI_ALLOC and FI_PREAD */
    for (int fmt = 1; fmt <= 2; fmt++) {
        int fd = fmt == 2 ? v2_fd : v1_fd;
        uint64_t sz = (uint64_t)(fmt == 2 ? v2_len : v1_len);
        const struct verify_result *ref = fmt == 2 ? &ref_vr2 : &ref_vr1;
        for (int sticky = 0; sticky <= 1; sticky++) {
            uint64_t total_inj = 0u;
            for (uint64_t n = 1u;; n++) {
                fi_reset_all();
                fi_arm(FI_ALLOC, n, sticky, FI_ACT_ENOMEM);
                struct verify_result r;
                enum verify_status st = tilefile_verify_fd(fd, sz, &r);
                uint64_t inj = fi_injected(FI_ALLOC);
                fi_disarm();
                g_total_sweeps++;
                g_total_faults_injected += inj;
                total_inj += inj;
                if (inj == 0u) {
                    if (st != VERIFY_OK || r.fp1 != ref->fp1 || r.fp2 != ref->fp2)
                        failf("verify_alloc", n, sticky, "unfaulted verify failed");
                    break;
                }
                if (st != VERIFY_NO_MEMORY)
                    failf("verify_alloc", n, sticky, "alloc fault did not return VERIFY_NO_MEMORY");
            }
            if (total_inj == 0u)
                failf("verify_alloc", 0, sticky, "vacuous: zero alloc faults injected");
        }
        for (size_t ai = 0u; ai < 4u; ai++) {
            enum fi_action act = pread_acts[ai];
            uint64_t total_inj = 0u;
            for (uint64_t n = 1u;; n++) {
                fi_reset_all();
                fi_arm(FI_PREAD, n, 0, act);
                struct verify_result r;
                enum verify_status st = tilefile_verify_fd(fd, sz, &r);
                uint64_t inj = fi_injected(FI_PREAD);
                fi_disarm();
                g_total_sweeps++;
                g_total_faults_injected += inj;
                total_inj += inj;
                if (inj == 0u) {
                    if (st != VERIFY_OK)
                        failf("verify_pread", n, 0, "unfaulted verify failed");
                    break;
                }
                if (act == FI_ACT_EINTR || act == FI_ACT_SHORT) {
                    if (st != VERIFY_OK || r.count != ref->count || r.fp1 != ref->fp1)
                        failf("verify_pread", n, 0, "EINTR/SHORT retry failed in verify");
                } else if (act == FI_ACT_EIO) {
                    if (st != VERIFY_IO_ERROR)
                        failf("verify_pread", n, 0, "pread EIO did not return VERIFY_IO_ERROR");
                } else {
                    if (st != VERIFY_CORRUPT)
                        failf("verify_pread", n, 0, "pread EOF did not return VERIFY_CORRUPT");
                }
            }
            if (total_inj == 0u)
                failf("verify_pread", 0, (int)ai, "vacuous: zero pread faults injected");
        }
    }

    close(v2_fd);
    close(v1_fd);
}

/* ---- 2. Queries + Fresh-Thread Render & Area TLS + Cache sweeps with post-fault recovery ---- */

struct emit_seq {
    uint64_t count;
    uint64_t hash; /* FNV-1a over exact emitted (x, y) sequence in file order */
};

static int seq_emit_cb(uint32_t x, uint32_t y, int64_t time, void *ctx)
{
    struct emit_seq *s = ctx;
    uint64_t v = ((uint64_t)x << 32) | (uint64_t)y;
    s->hash ^= v ^ (uint64_t)time;
    s->hash *= UINT64_C(1099511628211);
    s->count++;
    return 0;
}

struct fresh_area_job {
    const struct tilefile *tf;
    const struct area_box *box;
    int op; /* 0: area_count_checked_time, 1: area_histogram_checked */
    int64_t t0, t1;
    uint64_t n;
    int sticky;
    uint64_t want_cnt;
    const struct area_histogram *want_hist;
    uint64_t inj;
    int ok;
    int bad_status;
    int retry_failed;
};

static void *fresh_area_worker(void *arg)
{
    struct fresh_area_job *j = arg;
    fi_reset_all();
    fi_arm(FI_ALLOC, j->n, j->sticky, FI_ACT_ENOMEM);
    if (j->op == 0) {
        uint64_t got = 0u;
        int rc = area_count_checked_time(j->tf, j->box, j->t0, j->t1, &got, NULL);
        j->inj = fi_injected(FI_ALLOC);
        fi_disarm();
        if (rc == AREA_OK) {
            if (got != j->want_cnt)
                j->bad_status = 1;
            else
                j->ok = 1;
        } else if (rc != AREA_NO_MEMORY) {
            j->bad_status = 1;
        }
        uint64_t r2 = 0u;
        if (area_count_checked_time(j->tf, j->box, j->t0, j->t1, &r2, NULL) != AREA_OK || r2 != j->want_cnt)
            j->retry_failed = 1;
    } else {
        struct area_histogram h;
        int rc = area_histogram_checked(j->tf, j->box, 64u, &h, NULL);
        j->inj = fi_injected(FI_ALLOC);
        fi_disarm();
        if (rc == AREA_OK) {
            if (h.total != j->want_hist->total ||
                memcmp(h.counts, j->want_hist->counts, 64u * sizeof(uint64_t)) != 0)
                j->bad_status = 1;
            else
                j->ok = 1;
        } else if (rc != AREA_NO_MEMORY) {
            j->bad_status = 1;
        }
        struct area_histogram h2;
        if (area_histogram_checked(j->tf, j->box, 64u, &h2, NULL) != AREA_OK || h2.total != j->want_hist->total ||
            memcmp(h2.counts, j->want_hist->counts, 64u * sizeof(uint64_t)) != 0)
            j->retry_failed = 1;
    }
    return NULL;
}

struct fresh_render_job {
    const struct tilefile *tf;
    int timed;
    int64_t t0, t1;
    uint64_t n;
    int sticky;
    const unsigned char *want_png;
    size_t want_len;
    uint64_t want_pts;
    uint64_t inj;
    int ok;
    int bad_status;
    int retry_failed;
};

static void *fresh_render_worker(void *arg)
{
    struct fresh_render_job *j = arg;
    fi_reset_all();
    fi_arm(FI_ALLOC, j->n, j->sticky, FI_ACT_ENOMEM);
    unsigned char *png = NULL;
    size_t plen = 0u;
    uint64_t pts = 0u;
    int rc = j->timed ? render_tile_time(j->tf, 0u, 0u, 0u, j->t0, j->t1, &png, &plen, &pts)
                      : render_tile(j->tf, 0u, 0u, 0u, &png, &plen, &pts);
    j->inj = fi_injected(FI_ALLOC);
    fi_disarm();
    if (rc == RENDER_OK) {
        if (pts != j->want_pts || plen != j->want_len || memcmp(png, j->want_png, plen) != 0)
            j->bad_status = 1;
        else
            j->ok = 1;
    } else if (rc != RENDER_NO_MEMORY) {
        j->bad_status = 1;
    }
    free(png);

    /* Immediately retry render on this SAME worker thread to prove half-init TLS didn't stick! */
    png = NULL;
    plen = 0u;
    pts = 0u;
    int r2 = j->timed ? render_tile_time(j->tf, 0u, 0u, 0u, j->t0, j->t1, &png, &plen, &pts)
                      : render_tile(j->tf, 0u, 0u, 0u, &png, &plen, &pts);
    if (r2 != RENDER_OK || pts != j->want_pts || plen != j->want_len || memcmp(png, j->want_png, plen) != 0)
        j->retry_failed = 1;
    free(png);
    return NULL;
}

/* A shard's list has room for 64 entries. If there is no memory for a longer one, no more is taken in; but nothing goes for it, and whoever has
 * read it can use it all the same. If there is none for a larger table to find them in, that is no reason to refuse one: without memory each shard
 * says no only with 64 and with 128 entries, when its list is full, and not with 96, when its table gets too small. */
static void test_shards_that_cannot_grow(void)
{
    enum { ENTRIES = 3000 }; /* far more than 64 for each of the 16 shards, and far less than 4 MiB */
    unsigned char in[ENTRIES] = {0};
    struct blkcache *const c = blkcache_new(4u);
    if (c == NULL)
        failf("shards", 0, 0, "blkcache_new failed");
    for (int round = 0; round < 2; round++) { /* 0: without memory. 1: those that aren't in, without it, and if that is no use, with it */
        unsigned refused = 0u;
        for (unsigned i = 0u; i < ENTRIES; i++) {
            for (int memory = 0; memory <= round && !in[i]; memory++) {
                struct blkcache_entry *const e = blkcache_alloc(64u);
                int taken = -1;
                if (e == NULL)
                    failf("shards", i, round, "blkcache_alloc failed");
                memset(blkcache_data_mut(e), (int)(i % 251u), 64u);
                if (!memory)
                    fi_arm(FI_ALLOC, 1u, 1, FI_ACT_ENOMEM);
                struct blkcache_entry *const held = blkcache_put(c, (struct blkcache_key){77u, i, BLKCACHE_WM_CHUNK, 0u}, e, 1, &taken);
                const uint64_t failed = fi_injected(FI_ALLOC);
                fi_disarm();
                g_total_sweeps++;
                g_total_faults_injected += failed;
                if (held != e || (taken != 1 && (taken != 0 || memory || failed == 0u)) || *(const unsigned char *)blkcache_data(held) != i % 251u)
                    failf("shards", i, round, "an entry is refused for no reason, or can't be used");
                blkcache_release(held);
                in[i] = taken == 1;
                refused += taken != 1 ? 1u : 0u;
            }
        }
        if (refused != (round == 0 ? ENTRIES - 16u * 64u : 16u * 2u))
            failf("shards", refused, round, "so many entries were refused");
        if (blkcache_entry_count(c) != (round == 0 ? 16u * 64u : ENTRIES))
            failf("shards", blkcache_entry_count(c), round, "so many entries are in");
        for (unsigned i = 0u; i < ENTRIES; i++) {
            struct blkcache_entry *const e = blkcache_get(c, (struct blkcache_key){77u, i, BLKCACHE_WM_CHUNK, 0u});
            if ((e != NULL) != in[i] || (e != NULL && *(const unsigned char *)blkcache_data(e) != i % 251u))
                failf("shards", i, round, "an entry is gone, or another one's bytes are there");
            blkcache_release(e);
        }
    }
    blkcache_free(c);
}

static void sweep_queries_render_cache(const unsigned char *v2_buf, size_t v2_len)
{
    int v2_fd = write_temp_fd(v2_buf, v2_len);
    if (v2_fd < 0)
        failf("query_setup", 0, 0, "write_temp_fd failed");

    struct gpt2_file *g = NULL;
    struct build_header hdr;
    memset(&hdr, 0, sizeof hdr);
    int dup_fd = dup(v2_fd);
    if (dup_fd < 0 || gpt2_open_fd(dup_fd, (uint64_t)v2_len, &g, &hdr) != TILEFILE_OK)
        failf("query_setup", 0, 0, "gpt2_open_fd failed");

    struct tilefile tf;
    memset(&tf, 0, sizeof tf);
    tf.header = hdr;
    tf.format = TILEFILE_FORMAT_V2;
    tf.size = (uint64_t)v2_len;
    tf.v2 = g;

    struct area_box box = {.x0 = UINT32_C(0x10000000),
                           .y0 = UINT32_C(0x10000000),
                           .x1 = UINT32_C(0x10800000),
                           .y1 = UINT32_C(0x10800000)};
    int64_t tmin = 0, tmax = 0;
    uint32_t tstep = 0u, tbits = 0u;
    if (tilefile_time_info(&tf, &tmin, &tmax, &tstep, &tbits) != 0)
        failf("query_setup", 0, 0, "tilefile_time_info failed");
    if (wm_get_params(tilefile_wm(&tf))->seconds)
        tmin += tstep / 3u; /* a window that begins and ends in the middle of a step */
    int64_t tmid = tmin + (int64_t)(20u * tstep);

    /* Capture clean oracle answers before fault sweeps. */
    uint64_t want_cnt = 0u, want_tcnt = 0u;
    struct emit_seq want_seq = {0u, UINT64_C(14695981039346656037)};
    struct area_histogram want_hist;
    unsigned char *want_png = NULL, *want_tpng = NULL;
    size_t want_png_len = 0u, want_tpng_len = 0u;
    uint64_t want_tpts = 0u, want_ttpts = 0u;
    if (area_count_checked(&tf, &box, &want_cnt, NULL) != AREA_OK ||
        area_count_checked_time(&tf, &box, tmin, tmid, &want_tcnt, NULL) != AREA_OK ||
        area_histogram_checked(&tf, &box, 64u, &want_hist, NULL) != AREA_OK ||
        area_points_checked_time(&tf, &box, 1, tmin, tmid, 1, 100000u, seq_emit_cb, &want_seq, NULL) != AREA_POINTS_OK ||
        want_seq.count != want_tcnt || render_tile(&tf, 0u, 0u, 0u, &want_png, &want_png_len, &want_tpts) != RENDER_OK ||
        render_tile_time(&tf, 0u, 0u, 0u, tmin, tmid, &want_tpng, &want_tpng_len, &want_ttpts) != RENDER_OK)
        failf("query_setup", 0, 0, "oracle queries failed");

    /* 2a. blkcache_new() under FI_ALLOC */
    {
        uint64_t total_inj = 0u;
        for (uint64_t n = 1u;; n++) {
            fi_reset_all();
            fi_arm(FI_ALLOC, n, 1, FI_ACT_ENOMEM);
            struct blkcache *c = blkcache_new(1u);
            uint64_t inj = fi_injected(FI_ALLOC);
            fi_disarm();
            g_total_sweeps++;
            g_total_faults_injected += inj;
            total_inj += inj;
            if (inj == 0u) {
                if (c == NULL)
                    failf("blkcache_new", n, 1, "unfaulted blkcache_new failed");
                blkcache_free(c);
                break;
            }
            if (c != NULL)
                blkcache_free(c);
        }
        if (total_inj == 0u)
            failf("blkcache_new", 0, 1, "vacuous: zero alloc faults injected");
    }

    struct blkcache *cache = blkcache_new(1u);
    if (cache == NULL)
        failf("query_setup", 0, 0, "blkcache_new failed");
    tilefile_set_cache(&tf, cache);

    /* 2b. Fresh-thread first-render TLS + zlib allocation failure sweep (render_tile & render_tile_time) */
    for (int timed = 0; timed <= 1; timed++) {
        for (int sticky = 0; sticky <= 1; sticky++) {
            uint64_t total_inj = 0u;
            for (uint64_t n = 1u;; n++) {
                tilefile_purge_cache(&tf);
                struct fresh_render_job job = {.tf = &tf,
                                               .timed = timed,
                                               .t0 = tmin,
                                               .t1 = tmid,
                                               .n = n,
                                               .sticky = sticky,
                                               .want_png = timed ? want_tpng : want_png,
                                               .want_len = timed ? want_tpng_len : want_png_len,
                                               .want_pts = timed ? want_ttpts : want_tpts};
                pthread_t th;
                if (pthread_create(&th, NULL, fresh_render_worker, &job) != 0)
                    failf("fresh_render", n, sticky, "pthread_create failed");
                pthread_join(th, NULL);
                g_total_sweeps++;
                g_total_faults_injected += job.inj;
                total_inj += job.inj;
                if (job.bad_status)
                    failf("fresh_render", n, sticky, "wrong PNG or non-NO_MEMORY status on alloc fault");
                if (job.retry_failed)
                    failf("fresh_render", n, sticky, "post-fault render retry on same worker failed");
                if (job.inj == 0u) {
                    if (!job.ok)
                        failf("fresh_render", n, sticky, "unfaulted fresh-thread render failed");
                    break;
                }
            }
            if (total_inj == 0u)
                failf("fresh_render", 0, sticky, "vacuous: zero alloc faults injected on fresh render thread");
        }
    }

    /* 2b2. Fresh-thread first-use timed area interval-pool TLS allocation failure sweep (area.c:355) */
    for (int aop = 0; aop <= 1; aop++) {
        for (int sticky = 0; sticky <= 1; sticky++) {
            uint64_t total_inj = 0u;
            for (uint64_t n = 1u;; n++) {
                tilefile_purge_cache(&tf);
                struct fresh_area_job job = {.tf = &tf,
                                             .box = &box,
                                             .op = aop,
                                             .t0 = tmin,
                                             .t1 = tmid,
                                             .n = n,
                                             .sticky = sticky,
                                             .want_cnt = want_tcnt,
                                             .want_hist = &want_hist};
                pthread_t th;
                if (pthread_create(&th, NULL, fresh_area_worker, &job) != 0)
                    failf("fresh_area", n, sticky, "pthread_create failed");
                pthread_join(th, NULL);
                g_total_sweeps++;
                g_total_faults_injected += job.inj;
                total_inj += job.inj;
                if (job.bad_status)
                    failf("fresh_area", n, sticky, "wrong result or non-NO_MEMORY status on fresh area thread");
                if (job.retry_failed)
                    failf("fresh_area", n, sticky, "post-fault area retry on same worker failed");
                if (job.inj == 0u) {
                    if (!job.ok)
                        failf("fresh_area", n, sticky, "unfaulted fresh-thread area query failed");
                    break;
                }
            }
            if (total_inj == 0u)
                failf("fresh_area", 0, sticky, "vacuous: zero alloc faults injected on fresh area thread");
        }
    }

    /* 2c. Sweep FI_ALLOC (one-shot & sticky) and FI_PREAD (EIO one-shot/sticky, EOF, EINTR, SHORT) across
     * all 6 query + render operations, checking exact status class + full post-fault recovery! */
    struct q_fault_cfg {
        enum fi_class cls;
        enum fi_action act;
        int sticky;
    } cfgs[] = {
        {FI_ALLOC, FI_ACT_ENOMEM, 0}, {FI_ALLOC, FI_ACT_ENOMEM, 1}, {FI_PREAD, FI_ACT_EIO, 0},
        {FI_PREAD, FI_ACT_EIO, 1},    {FI_PREAD, FI_ACT_EOF, 0},    {FI_PREAD, FI_ACT_EINTR, 0},
        {FI_PREAD, FI_ACT_SHORT, 0},
    };
    for (size_t ci = 0u; ci < sizeof cfgs / sizeof cfgs[0]; ci++) {
        enum fi_class cls = cfgs[ci].cls;
        enum fi_action act = cfgs[ci].act;
        int sticky = cfgs[ci].sticky;
        /* Op 0: area_count, 1: area_count_time, 2: area_histogram, 3: area_points_time,
         * 4: render_tile, 5: render_tile_time */
        for (int op = 0; op < 6; op++) {
            uint64_t total_inj = 0u;
            for (uint64_t n = 1u;; n++) {
                tilefile_purge_cache(&tf);
                fi_reset_all();
                fi_arm(cls, n, sticky, act);
                int ok = 0;
                int bad_err = 0;
                if (op == 0) {
                    uint64_t got = 0u;
                    int ast = area_count_checked(&tf, &box, &got, NULL);
                    if (ast == AREA_OK) {
                        if (got != want_cnt)
                            failf("area_count", n, sticky, "returned wrong count on fault");
                        ok = 1;
                    } else if (cls == FI_ALLOC && ast != AREA_NO_MEMORY) {
                        bad_err = 1;
                    } else if (cls == FI_PREAD && act == FI_ACT_EIO && ast != AREA_IO_ERROR) {
                        bad_err = 1;
                    } else if (cls == FI_PREAD && act == FI_ACT_EOF && ast != AREA_DATA_ERROR) {
                        bad_err = 1;
                    }
                } else if (op == 1) {
                    uint64_t got = 0u;
                    int ast = area_count_checked_time(&tf, &box, tmin, tmid, &got, NULL);
                    if (ast == AREA_OK) {
                        if (got != want_tcnt)
                            failf("area_count_time", n, sticky, "returned wrong timed count on fault");
                        ok = 1;
                    } else if (cls == FI_ALLOC && ast != AREA_NO_MEMORY) {
                        bad_err = 1;
                    } else if (cls == FI_PREAD && act == FI_ACT_EIO && ast != AREA_IO_ERROR) {
                        bad_err = 1;
                    } else if (cls == FI_PREAD && act == FI_ACT_EOF && ast != AREA_DATA_ERROR) {
                        bad_err = 1;
                    }
                } else if (op == 2) {
                    struct area_histogram h;
                    int ast = area_histogram_checked(&tf, &box, 64u, &h, NULL);
                    if (ast == AREA_OK) {
                        if (h.total != want_hist.total ||
                            memcmp(h.counts, want_hist.counts, 64u * sizeof(uint64_t)) != 0)
                            failf("area_histogram", n, sticky, "returned wrong histogram on fault");
                        ok = 1;
                    } else if (cls == FI_ALLOC && ast != AREA_NO_MEMORY) {
                        bad_err = 1;
                    } else if (cls == FI_PREAD && act == FI_ACT_EIO && ast != AREA_IO_ERROR) {
                        bad_err = 1;
                    } else if (cls == FI_PREAD && act == FI_ACT_EOF && ast != AREA_DATA_ERROR) {
                        bad_err = 1;
                    }
                } else if (op == 3) {
                    struct emit_seq got_s = {0u, UINT64_C(14695981039346656037)};
                    enum area_points_status pst =
                        area_points_checked_time(&tf, &box, 1, tmin, tmid, 1, 100000u, seq_emit_cb, &got_s, NULL);
                    if (pst == AREA_POINTS_OK) {
                        if (got_s.count != want_seq.count || got_s.hash != want_seq.hash)
                            failf("area_points_time", n, sticky, "returned wrong emitted coordinates on fault");
                        ok = 1;
                    } else if (cls == FI_ALLOC && pst != AREA_POINTS_NO_MEMORY) {
                        bad_err = 1;
                    } else if (cls == FI_PREAD && act == FI_ACT_EIO && pst != AREA_POINTS_IO_ERROR) {
                        bad_err = 1;
                    } else if (cls == FI_PREAD && act == FI_ACT_EOF && pst != AREA_POINTS_DATA_ERROR) {
                        bad_err = 1;
                    }
                } else if (op == 4) {
                    unsigned char *png = NULL;
                    size_t plen = 0u;
                    uint64_t pts = 0u;
                    int rrc = render_tile(&tf, 0u, 0u, 0u, &png, &plen, &pts);
                    if (rrc == RENDER_OK) {
                        if (pts != want_tpts || plen != want_png_len || memcmp(png, want_png, plen) != 0) {
                            free(png);
                            failf("render_tile", n, sticky, "returned wrong PNG on fault");
                        }
                        ok = 1;
                    } else if (cls == FI_ALLOC && rrc != RENDER_NO_MEMORY) {
                        bad_err = 1;
                    } else if (cls == FI_PREAD && act == FI_ACT_EIO && rrc != RENDER_IO_ERROR) {
                        bad_err = 1;
                    } else if (cls == FI_PREAD && act == FI_ACT_EOF && rrc != RENDER_DATA_ERROR) {
                        bad_err = 1;
                    }
                    free(png);
                } else {
                    unsigned char *png = NULL;
                    size_t plen = 0u;
                    uint64_t pts = 0u;
                    int rrc = render_tile_time(&tf, 0u, 0u, 0u, tmin, tmid, &png, &plen, &pts);
                    if (rrc == RENDER_OK) {
                        if (pts != want_ttpts || plen != want_tpng_len || memcmp(png, want_tpng, plen) != 0) {
                            free(png);
                            failf("render_tile_time", n, sticky, "returned wrong timed PNG on fault");
                        }
                        ok = 1;
                    } else if (cls == FI_ALLOC && rrc != RENDER_NO_MEMORY) {
                        bad_err = 1;
                    } else if (cls == FI_PREAD && act == FI_ACT_EIO && rrc != RENDER_IO_ERROR) {
                        bad_err = 1;
                    } else if (cls == FI_PREAD && act == FI_ACT_EOF && rrc != RENDER_DATA_ERROR) {
                        bad_err = 1;
                    }
                    free(png);
                }
                uint64_t inj = fi_injected(cls);
                fi_disarm();
                g_total_sweeps++;
                g_total_faults_injected += inj;
                total_inj += inj;

                if (bad_err)
                    failf("query_err_class", n, (int)ci * 10 + op, "wrong error status (e.g. DATA_ERROR on OOM/EIO)");
                if (inj > 0u && cls == FI_PREAD && (act == FI_ACT_EINTR || act == FI_ACT_SHORT) && !ok)
                    failf("query_eintr_short", n, op, "EINTR/SHORT retry failed during query/render");

                /* Post-fault retry invariant: SAME handle + cache MUST now return exact oracle
                 * (incl. every histogram bin, exact exported (x,y) sequence, and both PNG renders)! */
                uint64_t rc_cnt = 0u, rc_tcnt = 0u;
                struct area_histogram rc_h;
                struct emit_seq rc_seq = {0u, UINT64_C(14695981039346656037)};
                unsigned char *rp1 = NULL, *rp2 = NULL;
                size_t rpl1 = 0u, rpl2 = 0u;
                uint64_t rpt1 = 0u, rpt2 = 0u;
                if (area_count_checked(&tf, &box, &rc_cnt, NULL) != AREA_OK || rc_cnt != want_cnt ||
                    area_count_checked_time(&tf, &box, tmin, tmid, &rc_tcnt, NULL) != AREA_OK || rc_tcnt != want_tcnt ||
                    area_histogram_checked(&tf, &box, 64u, &rc_h, NULL) != AREA_OK || rc_h.total != want_hist.total ||
                    memcmp(rc_h.counts, want_hist.counts, 64u * sizeof(uint64_t)) != 0 ||
                    area_points_checked_time(&tf, &box, 1, tmin, tmid, 1, 100000u, seq_emit_cb, &rc_seq, NULL) !=
                        AREA_POINTS_OK ||
                    rc_seq.count != want_seq.count || rc_seq.hash != want_seq.hash ||
                    render_tile(&tf, 0u, 0u, 0u, &rp1, &rpl1, &rpt1) != RENDER_OK || rpt1 != want_tpts ||
                    rpl1 != want_png_len || memcmp(rp1, want_png, rpl1) != 0 ||
                    render_tile_time(&tf, 0u, 0u, 0u, tmin, tmid, &rp2, &rpl2, &rpt2) != RENDER_OK ||
                    rpt2 != want_ttpts || rpl2 != want_tpng_len || memcmp(rp2, want_tpng, rpl2) != 0) {
                    free(rp1);
                    free(rp2);
                    failf("post_fault_retry", n, (int)ci * 10 + op, "handle/cache/render corrupted after fault");
                }
                free(rp1);
                free(rp2);

                if (inj == 0u) {
                    if (!ok)
                        failf("query_unfaulted", n, (int)ci * 10 + op, "unfaulted query failed");
                    break;
                }
            }
            /* Note: cached/TLS-warmed ops may do 0 allocs on main thread, so anti-vacuity checks pread > 0. */
            if (cls == FI_PREAD && total_inj == 0u)
                failf("query_pread_vacuity", 0, (int)ci * 10 + op, "vacuous: zero pread faults injected");
        }
    }

    tilefile_set_cache(&tf, NULL);
    blkcache_free(cache);
    tilefile_close(&tf);
    close(v2_fd);
    free(want_png);
    free(want_tpng);
}

/* ---- 3. Build sweeps: v1, untimed v2 multi-run, timed v2 in-RAM WM, streaming WM, pyramid ---- */

static void sweep_build_case(const char *label, const unsigned char *pts, size_t pts_len, int timed,
                             enum build_format fmt, size_t chunk_codes, uint64_t pyr_thresh,
                             const unsigned char *ref_out, size_t ref_len, int expect_streaming_wm,
                             int expect_pyramid)
{
    const unsigned spools = timed & SECONDS ? 2u : 1u;
    /* Prove unfaulted baseline matches byte-for-byte AND exercises the intended WM + pyramid build paths! */
    {
        fi_reset_all();
        fi_set_force_single_thread(1);
        FILE *in = fmemopen((void *)(uintptr_t)pts, pts_len, "rb");
        FILE *runs = tmpfile();
        FILE *out = tmpfile();
        struct tmp_counter tc = {0u};
        struct build *b = build_start(chunk_codes, runs);
        struct build_header hdr;
        size_t runs_used = 0u;
        struct build_finish_opts opts = {.format = fmt,
                                         .pyr_thresh = pyr_thresh,
                                         .time_step = 60u,
                                         .by_time = (timed & 3) >= 2,
                                         .seconds = (timed & SECONDS) != 0,
                                         .min_time_step_out = NULL,
                                         .open_tmp = counted_open_tmp,
                                         .tmp_ctx = &tc};
        enum build_status st = BUILD_NO_MEMORY;
        if (in != NULL && runs != NULL && out != NULL && b != NULL) {
            st = build_add_mode(b, in, timed ? 2 : 1);
            if (st == BUILD_OK)
                st = build_finish_opts(b, out, &opts, &hdr, &runs_used);
        }
        build_free(b);
        size_t got_len = 0u;
        unsigned char *got = st == BUILD_OK ? read_stream_all(out, &got_len) : NULL;
        if (in)
            fclose(in);
        if (runs)
            fclose(runs);
        if (out)
            fclose(out);
        fi_disarm();
        if (st != BUILD_OK || got == NULL || got_len != ref_len || memcmp(got, ref_out, ref_len) != 0)
            failf(label, 0, 0, "baseline build did not match reference bytes");
        if (expect_pyramid) {
            struct verify_result vr;
            if (tilefile_verify_buf(got, got_len, &vr) != VERIFY_OK || vr.pyramid_tiles == 0u)
                failf(label, 0, 0, "pyramid build fixture produced pyramid_tiles == 0!");
        }
        free(got);
        /* Anti-vacuity: verify in-RAM WM opens 1 spool tmp, while streaming WM opens >= 3 tmps! The seconds have one of their own. */
        if (timed && expect_streaming_wm && tc.opened < spools + 2u)
            failf(label, 0, 0, "streaming WM path was NOT actually exercised (tc.opened < 3)");
        if (timed && !expect_streaming_wm && tc.opened != spools)
            failf(label, 0, 0, "in-RAM WM path unexpectedly spilled to streaming");
    }

    const enum fi_class classes[5] = {FI_ALLOC, FI_WRITE, FI_WRITE, FI_TMPFILE, FI_PREAD};
    const enum fi_action acts[5] = {FI_ACT_ENOMEM, FI_ACT_ENOSPC, FI_ACT_ONCE, FI_ACT_ENOSPC, FI_ACT_EIO};
    for (size_t ci = 0u; ci < 5u; ci++) {
        for (int sticky = 0; sticky <= 1; sticky++) {
            if (ci != 0u && sticky == 1)
                continue;
            uint64_t class_inj = 0u;
            for (uint64_t n = 1u;; n++) {
                FILE *in = fmemopen((void *)(uintptr_t)pts, pts_len, "rb");
                FILE *runs = tmpfile();
                FILE *out = tmpfile();
                if (in == NULL || runs == NULL || out == NULL)
                    failf(label, n, sticky, "host tmpfile/fmemopen failed");
                fi_reset_all();
                fi_set_force_single_thread(1);
                fi_arm(classes[ci], n, sticky, acts[ci]);

                struct build *b = build_start(chunk_codes, runs);
                struct build_header hdr;
                size_t runs_used = 0u;
                enum build_status st = b == NULL ? BUILD_NO_MEMORY : build_add_mode(b, in, timed ? 2 : 1);
                if (st == BUILD_OK) {
                    /* .open_tmp = NULL routes directly through production default_open_tmp() -> sys_tmpfile()! */
                    struct build_finish_opts opts = {.format = fmt,
                                                     .pyr_thresh = pyr_thresh,
                                                     .time_step = 60u,
                                                     .by_time = (timed & 3) >= 2,
                                                     .seconds = (timed & SECONDS) != 0,
                                                     .min_time_step_out = NULL,
                                                     .open_tmp = NULL};
                    st = build_finish_opts(b, out, &opts, &hdr, &runs_used);
                }
                build_free(b);
                uint64_t inj = fi_injected(classes[ci]);
                fi_disarm();
                g_total_sweeps++;
                g_total_faults_injected += inj;
                class_inj += inj;

                if (st == BUILD_OK) {
                    /* Either unfaulted, OR graceful fallback (e.g. in-RAM WM alloc -> streaming WM):
                     * output MUST still be 100% byte-identical to golden reference! */
                    size_t got_len = 0u;
                    unsigned char *got = read_stream_all(out, &got_len);
                    if (got == NULL || got_len != ref_len || memcmp(got, ref_out, ref_len) != 0) {
                        free(got);
                        failf(label, n, sticky, "BUILD_OK after fault produced non-identical output!");
                    }
                    free(got);
                } else {
                    /* Verify clean error class! */
                    if (classes[ci] == FI_ALLOC && st != BUILD_NO_MEMORY && st != BUILD_TEMP_ERROR)
                        failf(label, n, sticky, "alloc fault produced unexpected build_status");
                    if (classes[ci] == FI_WRITE && st != BUILD_WRITE_ERROR && st != BUILD_TEMP_ERROR)
                        failf(label, n, sticky, "write fault produced unexpected build_status");
                    if (classes[ci] == FI_TMPFILE && st != BUILD_TEMP_ERROR)
                        failf(label, n, sticky, "tmpfile fault did not return BUILD_TEMP_ERROR");
                    if (classes[ci] == FI_PREAD && st != BUILD_READ_ERROR && st != BUILD_TEMP_ERROR &&
                        st != BUILD_WRITE_ERROR)
                        failf(label, n, sticky, "pread/fread fault produced unexpected build_status");
                }
                sys_fclose(in);
                sys_fclose(runs);
                sys_fclose(out);
                if (inj == 0u) {
                    if (st != BUILD_OK)
                        failf(label, n, sticky, "unfaulted build failed");
                    break;
                }
            }
            /* Anti-vacuity: every applicable fault class MUST actually fire! */
            if (classes[ci] == FI_ALLOC || classes[ci] == FI_WRITE || classes[ci] == FI_PREAD) {
                if (class_inj == 0u)
                    failf(label, 0, (int)ci, "vacuous: zero faults injected for build class");
            } else if (classes[ci] == FI_TMPFILE && timed) {
                uint64_t want_min = expect_streaming_wm ? spools + 2u : spools;
                if (class_inj < want_min)
                    failf(label, class_inj, sticky, "vacuous: FI_TMPFILE fired fewer times than expected");
            }
        }
    }
}

/* ---- 4. One-record short-write regression (nmemb == 1 MUST fail cleanly, never succeed) ---- */

static void test_one_record_short_write(void)
{
    size_t pts1_len = 0u, ref1_len = 0u;
    unsigned char *pts1 = NULL;
    unsigned char *ref1 = build_ref(1u, 0, BUILD_FORMAT_V2, 4096u, &ref1_len, &pts1, &pts1_len);
    uint64_t total_inj = 0u;
    for (uint64_t n = 1u;; n++) {
        FILE *in = fmemopen(pts1, pts1_len, "rb");
        FILE *runs = tmpfile();
        FILE *out = tmpfile();
        if (in == NULL || runs == NULL || out == NULL)
            failf("one_rec_short", n, 0, "tmpfile failed");
        fi_reset_all();
        fi_set_force_single_thread(1);
        fi_arm(FI_WRITE, n, 0, FI_ACT_SHORT);
        struct build *b = build_start(1u, runs); /* 1-element chunk forces nmemb == 1 flush_run fwrite! */
        struct build_header hdr;
        size_t runs_used = 0u;
        enum build_status st = b == NULL ? BUILD_NO_MEMORY : build_add_mode(b, in, 1);
        if (st == BUILD_OK)
            st = build_finish_format(b, out, BUILD_FORMAT_V2, 4096u, &hdr, &runs_used);
        build_free(b);
        uint64_t inj = fi_injected(FI_WRITE);
        fi_disarm();
        g_total_sweeps++;
        g_total_faults_injected += inj;
        total_inj += inj;
        sys_fclose(in);
        sys_fclose(runs);
        sys_fclose(out);
        if (inj == 0u) {
            if (st != BUILD_OK)
                failf("one_rec_short", n, 0, "unfaulted 1-rec build failed");
            break;
        }
        if (st == BUILD_OK)
            failf("one_rec_short", n, 0, "1-element short write silently succeeded!");
        if (st != BUILD_WRITE_ERROR && st != BUILD_TEMP_ERROR)
            failf("one_rec_short", n, 0, "1-element short write returned unexpected status");
    }
    if (total_inj == 0u)
        failf("one_rec_short", 0, 0, "vacuous: zero short-write faults injected");
    free(pts1);
    free(ref1);
}

/* ---- 5. Multi-threaded radix sort pthread_create failure fallback (>= 65,536 threshold!) ---- */

static void test_pthread_create_fallback(void)
{
    /* 100% CPU-count-independent: request explicit 4 threads (3 workers) on 70,000 keys/pairs
     * so both fail_at=1 (sticky) and fail_at=2 (partial worker spawn failure) ALWAYS fire even
     * on 1- or 2-CPU CI runners! */
    const size_t n = 70000u;
    uint64_t *u_ref = malloc(n * sizeof *u_ref);
    uint64_t *u_buf = malloc(n * sizeof *u_buf);
    struct radix_pair *p_ref = malloc(n * sizeof *p_ref);
    struct radix_pair *p_buf = malloc(n * sizeof *p_buf);
    if (u_ref == NULL || u_buf == NULL || p_ref == NULL || p_buf == NULL)
        failf("pthread_create_fallback", 0, 0, "malloc failed");
    for (size_t i = 0u; i < n; i++) {
        uint64_t k = (uint64_t)((i * 2654435761u) ^ (i >> 3)) * UINT64_C(0x9E3779B97F4A7C15);
        u_ref[i] = k;
        p_ref[i].code = k;
        p_ref[i].tkey = (uint64_t)(INT64_C(1700000000) + (int64_t)(i % 3600u)) ^ (UINT64_C(1) << 63);
    }
    radix_sort_u64(u_ref, n, 1u);
    radix_sort_pairs(p_ref, n, 1u);

    const struct {
        uint64_t fail_at;
        int sticky;
    } cases[2] = {{1u, 1}, {2u, 0}};
    for (size_t ci = 0u; ci < 2u; ci++) {
        for (size_t i = 0u; i < n; i++)
            u_buf[i] = (uint64_t)((i * 2654435761u) ^ (i >> 3)) * UINT64_C(0x9E3779B97F4A7C15);
        fi_reset_all();
        fi_arm(FI_THREAD, cases[ci].fail_at, cases[ci].sticky, FI_ACT_ENOMEM);
        radix_sort_u64(u_buf, n, 4u);
        uint64_t inj = fi_injected(FI_THREAD);
        fi_disarm();
        g_total_sweeps++;
        g_total_faults_injected += inj;
        if (inj == 0u || memcmp(u_buf, u_ref, n * sizeof *u_ref) != 0)
            failf("pthread_create_fallback_u64", cases[ci].fail_at, cases[ci].sticky,
                  "radix_sort_u64 thread-fallback mismatch or zero injections");

        for (size_t i = 0u; i < n; i++) {
            p_buf[i].code = (uint64_t)((i * 2654435761u) ^ (i >> 3)) * UINT64_C(0x9E3779B97F4A7C15);
            p_buf[i].tkey = (uint64_t)(INT64_C(1700000000) + (int64_t)(i % 3600u)) ^ (UINT64_C(1) << 63);
        }
        fi_reset_all();
        fi_arm(FI_THREAD, cases[ci].fail_at, cases[ci].sticky, FI_ACT_ENOMEM);
        radix_sort_pairs(p_buf, n, 4u);
        inj = fi_injected(FI_THREAD);
        fi_disarm();
        g_total_sweeps++;
        g_total_faults_injected += inj;
        if (inj == 0u || memcmp(p_buf, p_ref, n * sizeof *p_ref) != 0)
            failf("pthread_create_fallback_pairs", cases[ci].fail_at, cases[ci].sticky,
                  "radix_sort_pairs thread-fallback mismatch or zero injections");
    }
    free(u_ref);
    free(u_buf);
    free(p_ref);
    free(p_buf);
}

/* ---- 6. Deterministic mid-verify concurrent mutation guard (ctime-only, rename-swap, truncate) ---- */

struct verify_mut_ctx {
    const char *path;
    const char *alt_path;
    int kind; /* 0: chmod ctime-only (preserves mtime), 1: rename path swap, 2: truncate mid-verify */
    int fired;
    int mut_err;
};

static void verify_mut_hook(uint64_t call_n, void *vctx)
{
    struct verify_mut_ctx *c = vctx;
    if (c->fired || call_n != 2u)
        return;
    c->fired = 1;
    if (c->kind == 0) {
        /* Advance past Linux's ~4ms coarse filesystem timestamp tick before chmod so ctime
         * genuinely changes while mtime & file contents remain strictly untouched! */
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 20000000L};
        (void)nanosleep(&ts, NULL);
        if (chmod(c->path, 0640) != 0)
            c->mut_err = 1;
    } else if (c->kind == 1) {
        if (rename(c->alt_path, c->path) != 0)
            c->mut_err = 1;
    } else {
        if (truncate(c->path, 600) != 0)
            c->mut_err = 1;
    }
}

static void test_verify_concurrent_mutation(const unsigned char *v2_buf, size_t v2_len)
{
    for (int kind = 0; kind < 3; kind++) {
        char p1[] = "/tmp/gpstiles_vmut1_XXXXXX";
        char p2[] = "/tmp/gpstiles_vmut2_XXXXXX";
        int fd1 = mkstemp(p1);
        int fd2 = mkstemp(p2);
        if (fd1 < 0 || fd2 < 0)
            failf("verify_concurrent", (uint64_t)kind, 0, "mkstemp failed");
        size_t w1 = 0u, w2 = 0u;
        while (w1 < v2_len) {
            ssize_t r = write(fd1, v2_buf + w1, v2_len - w1);
            if (r <= 0)
                failf("verify_concurrent", (uint64_t)kind, 0, "write p1 failed");
            w1 += (size_t)r;
        }
        while (w2 < v2_len) {
            ssize_t r = write(fd2, v2_buf + w2, v2_len - w2);
            if (r <= 0)
                failf("verify_concurrent", (uint64_t)kind, 0, "write p2 failed");
            w2 += (size_t)r;
        }
        close(fd1);
        close(fd2);
        (void)chmod(p1, 0600);

        fi_reset_all();
        struct verify_mut_ctx ctx = {.path = p1, .alt_path = p2, .kind = kind, .fired = 0};
        fi_set_pread_hook(verify_mut_hook, &ctx);
        struct verify_result vr;
        enum verify_status st = tilefile_verify_path(p1, &vr);
        fi_disarm();
        g_total_sweeps++;
        g_total_faults_injected += (uint64_t)ctx.fired;

        unlink(p1);
        unlink(p2);
        if (!ctx.fired || ctx.mut_err)
            failf("verify_concurrent", (uint64_t)kind, 0, "vacuous or failed pread mutation hook");
        if (st != VERIFY_IO_ERROR)
            failf("verify_concurrent", (uint64_t)kind, 0,
                  "concurrent ctime/rename/truncate mutation did not return VERIFY_IO_ERROR");
    }
}

/* catches: a verify that takes much memory for its batches of points: 16 MB from step 43 on, where 7 had been enough. The
 * second batch of this file is a little larger than the first one. */
static void test_verify_memory(void)
{
    for (int kind = 0; kind < 4; kind++) {
        const int by_time = kind & 1, seconds = kind & 2;
        const size_t mib = by_time ? 7u : 5u; /* with the points in the order of times, too, it compares two orders */
        size_t len = 0u;
        unsigned char *file = build_ref(540000u, 1 + by_time + (seconds ? SECONDS : 0), BUILD_FORMAT_V2, 131072u, &len, NULL, NULL);
        int fd = write_temp_fd(file, len);
        free(file);
        if (fd < 0)
            failf("verify_memory", 0u, kind, "no temporary file");
        fi_reset_all();
        fi_watch_memory();
        struct verify_result r;
        enum verify_status st = tilefile_verify_fd(fd, (uint64_t)len, &r);
        const size_t most = fi_most_held();
        fi_reset_all();
        close(fd);
        if (st != VERIFY_OK || r.count != 540000u || (r.time_blocks != 0u) != by_time || !r.has_seconds != !seconds)
            failf("verify_memory", r.count, kind, "a right file isn't right");
        if (most < 1048576u || most > mib * 1048576u)
            failf("verify_memory", most, kind, "verify holds more than 5 MiB (7 with the points by time), or nothing was measured");
        g_total_sweeps++;
    }
}

/* ---- 7. Raw binary import (--raw 16/24) fault sweeps (alloc OOM, short/EIO/EINTR fread, ENOSPC fwrite) ---- */

static void sweep_raw_import_width(unsigned raw_bytes)
{
    const size_t nrec = raw_bytes == 24u ? 4200u : 8300u; /* > RAW_OUT_BUF/out_rec so full-batch + tail flushes sweep */
    const size_t raw_len = nrec * raw_bytes + 5u;
    unsigned char *raw = malloc(raw_len);
    if (raw == NULL)
        failf("raw_import", 0, (int)raw_bytes, "host malloc failed");
    for (size_t i = 0u; i < nrec; i++) {
        double lon = -74.0 + 0.0001 * (double)(i % 500u);
        double lat = 40.7 + 0.0001 * (double)(i / 500u);
        int64_t ts = INT64_C(1700000000) + (int64_t)i;
        uint64_t blon = 0u, blat = 0u, bts = 0u;
        memcpy(&blon, &lon, sizeof blon);
        memcpy(&blat, &lat, sizeof blat);
        memcpy(&bts, &ts, sizeof bts);
        for (unsigned k = 0u; k < 8u; k++) {
            raw[i * raw_bytes + k] = (unsigned char)(blon >> (8u * k));
            raw[i * raw_bytes + 8u + k] = (unsigned char)(blat >> (8u * k));
            if (raw_bytes == 24u)
                raw[i * raw_bytes + 16u + k] = (unsigned char)(bts >> (8u * k));
        }
    }
    memset(raw + nrec * raw_bytes, 0xCC, 5u);

    /* Unfaulted reference bytes & counts. */
    struct import_options opt = {0, 0, ',', 0, 0, 0, 0, raw_bytes};
    size_t out_rec = raw_bytes == 24u ? IMPORT_TIMED_RECORD_SIZE : 8u;
    size_t ref_len = 0u;
    unsigned char *ref = NULL;
    {
        fi_reset_all();
        FILE *in = fmemopen(raw, raw_len, "rb");
        FILE *out = tmpfile();
        struct import_counts c;
        memset(&c, 0, sizeof c);
        if (in == NULL || out == NULL || import_stream(in, out, &opt, &c) != 0 || c.imported != nrec ||
            c.skipped_malformed != 1u || c.rows != nrec + 1u)
            failf("raw_import_ref", 0, (int)raw_bytes, "unfaulted raw_stream failed");
        ref = read_stream_all(out, &ref_len);
        fclose(in);
        fclose(out);
        if (ref == NULL || ref_len != nrec * out_rec)
            failf("raw_import_ref", 0, (int)raw_bytes, "unexpected ref length");
    }

    const enum fi_class classes[5] = {FI_ALLOC, FI_WRITE, FI_PREAD, FI_PREAD, FI_PREAD};
    const enum fi_action acts[5] = {FI_ACT_ENOMEM, FI_ACT_ENOSPC, FI_ACT_EIO, FI_ACT_SHORT, FI_ACT_EINTR};
    for (size_t ci = 0u; ci < 5u; ci++) {
        uint64_t class_inj = 0u;
        for (uint64_t n = 1u;; n++) {
            FILE *in = fmemopen(raw, raw_len, "rb");
            FILE *out = tmpfile();
            if (in == NULL || out == NULL)
                failf("raw_import", n, (int)ci, "host fmemopen/tmpfile failed");
            fi_reset_all();
            fi_arm(classes[ci], n, 0, acts[ci]);
            struct import_counts c;
            memset(&c, 0, sizeof c);
            int rc = import_stream(in, out, &opt, &c);
            uint64_t inj = fi_injected(classes[ci]);
            fi_disarm();
            g_total_sweeps++;
            g_total_faults_injected += inj;
            class_inj += inj;
            if (rc == 0) {
                if (c.rows != nrec + 1u || c.imported != nrec || c.skipped_zero != 0u || c.skipped_out_of_range != 0u ||
                    c.skipped_malformed != 1u)
                    failf("raw_import", n, (int)ci, "rc==0 produced mismatched counts after fault");
                size_t got_len = 0u;
                unsigned char *got = read_stream_all(out, &got_len);
                if (got == NULL || got_len != ref_len || memcmp(got, ref, ref_len) != 0)
                    failf("raw_import", n, (int)ci, "rc==0 produced mismatched bytes after fault");
                free(got);
            }
            sys_fclose(in);
            sys_fclose(out);
            if (inj == 0u) {
                if (rc != 0)
                    failf("raw_import", n, (int)ci, "unfaulted raw_stream failed");
                break;
            }
        }
        if (class_inj == 0u)
            failf("raw_import_vacuity", 0, (int)ci, "zero faults injected for raw_import class");
    }
    free(ref);
    free(raw);
}

static void sweep_raw_import(void)
{
    sweep_raw_import_width(16u);
    sweep_raw_import_width(24u);
}

/* ---- 8. GPSCNT1 counts wire encoder/decoder OOM sweeps (codec=0 raw & codec=1 zlib) ---- */

static void sweep_counts_wire(void)
{
    uint64_t *grid = calloc(COUNTSWIRE_PIXELS, sizeof *grid);
    uint64_t *dec = calloc(COUNTSWIRE_PIXELS, sizeof *dec);
    if (grid == NULL || dec == NULL)
        failf("counts_wire", 0, 0, "host calloc failed");

    for (int mode = 0; mode < 2; mode++) {
        memset(grid, 0, COUNTSWIRE_PIXELS * sizeof *grid);
        if (mode == 0) {
            grid[0] = 5u;
            grid[255u * 256u + 255u] = 9u; /* raw_len <= 64 -> codec=0 */
        } else {
            for (size_t i = 0u; i < 400u; i++)
                grid[i * 17u] = (uint64_t)(i + 1u); /* raw_len > 64 -> codec=1 zlib */
        }
        unsigned char *ref = NULL;
        size_t ref_len = 0u;
        fi_reset_all();
        if (counts_wire_encode(grid, 6u, 10u, 20u, mode, mode ? 1700000000 : 0, mode ? 1700003600 : 0, &ref,
                               &ref_len) != 0)
            failf("counts_wire_ref", 0, mode, "unfaulted counts_wire_encode failed");

        uint64_t inj_sum = 0u;
        for (uint64_t n = 1u;; n++) {
            unsigned char *got = NULL;
            size_t got_len = 0u;
            fi_reset_all();
            fi_arm(FI_ALLOC, n, 0, FI_ACT_ENOMEM);
            int rc = counts_wire_encode(grid, 6u, 10u, 20u, mode, mode ? 1700000000 : 0, mode ? 1700003600 : 0, &got,
                                        &got_len);
            uint64_t inj = fi_injected(FI_ALLOC);
            fi_disarm();
            g_total_sweeps++;
            g_total_faults_injected += inj;
            inj_sum += inj;
            if (rc == 0) {
                if (got == NULL || got_len != ref_len || memcmp(got, ref, ref_len) != 0)
                    failf("counts_wire_enc", n, mode, "rc==0 mismatched wire bytes after OOM");
                free(got);
            } else if (got != NULL) {
                failf("counts_wire_enc", n, mode, "non-NULL out_buf on error");
            }
            if (inj == 0u) {
                if (rc != 0)
                    failf("counts_wire_enc", n, mode, "unfaulted encode failed");
                break;
            }
        }
        if (inj_sum == 0u)
            failf("counts_wire_vacuity", 0, mode, "zero OOM faults injected in counts_wire_encode");

        if (mode == 1) {
            uint64_t dec_inj = 0u;
            for (uint64_t n = 1u;; n++) {
                struct countswire_header hdr;
                fi_reset_all();
                fi_arm(FI_ALLOC, n, 0, FI_ACT_ENOMEM);
                int rc = counts_wire_decode(ref, ref_len, &hdr, dec);
                uint64_t inj = fi_injected(FI_ALLOC);
                fi_disarm();
                g_total_sweeps++;
                g_total_faults_injected += inj;
                dec_inj += inj;
                if (rc == 0 && memcmp(grid, dec, COUNTSWIRE_PIXELS * sizeof *grid) != 0)
                    failf("counts_wire_dec", n, mode, "rc==0 mismatched decoded grid after OOM");
                if (inj == 0u) {
                    if (rc != 0)
                        failf("counts_wire_dec", n, mode, "unfaulted decode failed");
                    break;
                }
            }
            if (dec_inj == 0u)
                failf("counts_wire_dec_vacuity", 0, mode, "zero OOM faults injected in counts_wire_decode");
        }
        free(ref);
    }

    free(grid);
    free(dec);
}

/* ---- 9. Multi-span WM ReadBatch Nth-fault sweep (cache ON & OFF + immediate same-cursor retry) ---- */

struct wm_rb_bypass_ctx {
    struct wm_index *wm;
    struct blkcache *cache;
    uint64_t ds_id;
    int fired;
};

static void wm_rb_bypass_hook(uint64_t call_n, void *vctx)
{
    struct wm_rb_bypass_ctx *b = vctx;
    if (!b->fired && call_n == 1u) {
        b->fired = 1;
        wm_set_bypass_cache(b->wm, 1);
        blkcache_purge(b->cache, b->ds_id);
    }
}

static void sweep_wm_read_batch(void)
{
    /* 320,000 points with wm_bits=2 -> 12 chunks/level; 6 separated intervals on chunks {0,2,4,6,8,10}
     * guarantee multi_span_batches >= 1 inside level_rank1_sorted() even in the FI binary! */
    const uint64_t n = 320000u;
    const uint64_t chk_span = (uint64_t)WM_CHUNK_LINES * WM_LINE_BITS;
    FILE *spool = tmpfile();
    FILE *wmf = tmpfile();
    if (spool == NULL || wmf == NULL)
        failf("wm_rb_setup", 0, 0, "tmpfile failed");
    unsigned char blk[4096];
    uint64_t written = 0u;
    while (written < n) {
        size_t take = (n - written) > 2048u ? 2048u : (size_t)(n - written);
        for (size_t i = 0u; i < take; i++) {
            uint16_t v = (uint16_t)(((written + i) * 5u + ((written + i) >> 6)) & 3u);
            blk[2u * i] = (unsigned char)v;
            blk[2u * i + 1u] = 0u;
        }
        if (fwrite(blk, 1, take * 2u, spool) != take * 2u)
            failf("wm_rb_setup", 0, 0, "spool fwrite failed");
        written += take;
    }
    if (fflush(spool) != 0 || fseeko(spool, 0, SEEK_SET) != 0)
        failf("wm_rb_setup", 0, 0, "spool rewind failed");
    struct wm_params params = {.t_min = 1700000000,
                               .t_max = 1700000000 + 3 * 60,
                               .t_epoch = 1700000000,
                               .t_step = 60u,
                               .wm_bits = 2u,
                               .max_bucket = 3u};
    uint64_t wm_bytes = 0u;
    uint32_t wm_crc = 0u;
    fi_reset_all();
    if (wm_write_section(wmf, spool, n, &params, NULL, 64u << 20, NULL, &wm_bytes, &wm_crc) != BUILD_OK)
        failf("wm_rb_setup", 0, 0, "wm_write_section failed");
    fclose(spool);
    if (fflush(wmf) != 0)
        failf("wm_rb_setup", 0, 0, "wmf flush failed");

    struct wm_index *wm = NULL;
    if (wm_open(fileno(wmf), NULL, wm_bytes, n, 0u, wm_bytes, params.t_epoch, params.t_step, params.wm_bits, wm_crc,
                &wm) != TILEFILE_OK)
        failf("wm_rb_setup", 0, 0, "wm_open failed");
    struct blkcache *cache = blkcache_new(16u);
    if (cache == NULL)
        failf("wm_rb_setup", 0, 0, "blkcache_new failed");

    struct wm_interval ivs[6];
    for (size_t k = 0u; k < 6u; k++)
        ivs[k] = (struct wm_interval){(uint64_t)(k * 2u) * chk_span + 64u, (uint64_t)(k * 2u) * chk_span + 320u};

    uint64_t want[6] = {0};
    struct wm_cursor *ref_c = wm_cursor_new(wm);
    if (ref_c == NULL)
        failf("wm_rb_setup", 0, 0, "wm_cursor_new failed");
    wm_set_cache(wm, cache, 701u);
    wm_cursor_reset_stats(ref_c);
    if (wm_range_count_many(ref_c, ivs, 6u, 1u, 2u, want) != 0)
        failf("wm_rb_setup", 0, 0, "unfaulted cached ReadBatch query failed");
    if (wm_cursor_multi_span_batches(ref_c) == 0u)
        failf("wm_rb_setup", 0, 0, "vacuous: multi-span ReadBatch did not execute in FI binary");
    wm_cursor_free(ref_c);

    struct {
        enum fi_class cls;
        enum fi_action act;
        int sticky;
    } cfgs[] = {
        {FI_ALLOC, FI_ACT_ENOMEM, 0}, {FI_ALLOC, FI_ACT_ENOMEM, 1}, {FI_PREAD, FI_ACT_EIO, 0},
        {FI_PREAD, FI_ACT_EIO, 1},    {FI_PREAD, FI_ACT_EOF, 0},    {FI_PREAD, FI_ACT_EINTR, 0},
        {FI_PREAD, FI_ACT_SHORT, 0},
    };

    /* Modes: 0=uncached (fresh cursor sweeps lazy allocs!), 1=cached all-miss, 2=cached pre-warmed hit-fence */
    for (int mode = 0; mode <= 2; mode++) {
        int use_cache = mode > 0;
        wm_set_cache(wm, use_cache ? cache : NULL, 701u);
        for (size_t ci = 0u; ci < sizeof cfgs / sizeof cfgs[0]; ci++) {
            uint64_t inj_sum = 0u;
            for (uint64_t fn = 1u;; fn++) {
                if (use_cache)
                    blkcache_purge(cache, 701u);
                if (mode == 2) {
                    /* Pre-warm chunk 4 (ivs[2]) so ReadBatch splits on a hit fence under faults! */
                    struct wm_cursor *wc = wm_cursor_new(wm);
                    uint64_t tmp_cnt = 0u;
                    if (wc == NULL || wm_range_count(wc, ivs[2].a, ivs[2].b, 1u, 2u, &tmp_cnt) != 0 ||
                        tmp_cnt != want[2])
                        failf("wm_rb_warm", fn, mode, "hit-fence pre-warm failed");
                    wm_cursor_free(wc);
                }
                /* Fresh cursor per sweep so lazy iv_a/orig_a/u_pos allocations are fault-injected too! */
                struct wm_cursor *c = wm_cursor_new(wm);
                if (c == NULL)
                    failf("wm_rb_cursor", fn, mode, "unfaulted wm_cursor_new failed");
                uint64_t got[6] = {0};
                fi_reset_all();
                fi_arm(cfgs[ci].cls, fn, cfgs[ci].sticky, cfgs[ci].act);
                int rc = wm_range_count_many(c, ivs, 6u, 1u, 2u, got);
                uint64_t inj = fi_injected(cfgs[ci].cls);
                fi_disarm();
                g_total_sweeps++;
                g_total_faults_injected += inj;
                inj_sum += inj;
                if (rc == 0) {
                    if (memcmp(got, want, sizeof want) != 0)
                        failf("wm_rb_fault", fn, mode, "rc==0 mismatched counts under fault");
                } else {
                    enum wm_err we = wm_cursor_error(c);
                    if (cfgs[ci].act == FI_ACT_ENOMEM && we != WM_E_NOMEM)
                        failf("wm_rb_fault", fn, mode, "expected WM_E_NOMEM on alloc fault");
                    if (cfgs[ci].act == FI_ACT_EIO && we != WM_E_IO)
                        failf("wm_rb_fault", fn, mode, "expected WM_E_IO on EIO fault");
                    if (cfgs[ci].act == FI_ACT_EOF && we != WM_E_CORRUPT)
                        failf("wm_rb_fault", fn, mode, "expected WM_E_CORRUPT on EOF fault");
                    if (cfgs[ci].act == FI_ACT_EINTR || cfgs[ci].act == FI_ACT_SHORT)
                        failf("wm_rb_fault", fn, mode, "EINTR/SHORT failed instead of retrying cleanly");
                }
                /* Immediate retry on the SAME worker cursor WITHOUT purging cache -> proves zero
                 * cache contamination or stale cursor state survived the injected fault! */
                memset(got, 0, sizeof got);
                if (wm_range_count_many(c, ivs, 6u, 1u, 2u, got) != 0 || memcmp(got, want, sizeof want) != 0)
                    failf("wm_rb_retry", fn, mode, "immediate post-fault retry failed on same cursor");
                wm_cursor_free(c);
                if (inj == 0u)
                    break;
            }
            if (inj_sum == 0u)
                failf("wm_rb_vacuity", ci, mode, "zero faults injected in multi-span WM sweep");
        }
    }

    /* Deterministic concurrent bypass+purge during span 0 pread: MUST return exact counts AND
     * admit ZERO entries into blkcache after bypass flips! */
    wm_set_cache(wm, cache, 702u);
    wm_set_bypass_cache(wm, 0);
    blkcache_purge(cache, 702u);
    struct wm_rb_bypass_ctx bctx = {.wm = wm, .cache = cache, .ds_id = 702u, .fired = 0};
    struct wm_cursor *bc = wm_cursor_new(wm);
    if (bc == NULL)
        failf("wm_rb_bypass", 0, 0, "wm_cursor_new failed");
    uint64_t got_b[6] = {0};
    fi_reset_all();
    fi_set_pread_hook(wm_rb_bypass_hook, &bctx);
    int brc = wm_range_count_many(bc, ivs, 6u, 1u, 2u, got_b);
    fi_set_pread_hook(NULL, NULL);
    if (!bctx.fired || brc != 0 || memcmp(got_b, want, sizeof want) != 0)
        failf("wm_rb_bypass", 0, 0, "mid-batch concurrent bypass+purge query failed");
    /* Verify ZERO chunks from dataset 702 (levels 0 & 1) were admitted after bypass flipped during span 0 pread! */
    wm_set_bypass_cache(wm, 0);
    for (uint16_t lvl = 0u; lvl < 2u; lvl++) {
        for (uint64_t chk = 0u; chk < 12u; chk++) {
            struct blkcache_key k0 = {.dataset_id = 702u, .chunk_id = chk, .section = BLKCACHE_WM_CHUNK, .level = lvl};
            struct blkcache_entry *e = blkcache_get(cache, k0);
            if (e != NULL) {
                blkcache_release(e);
                failf("wm_rb_bypass", chk, lvl, "chunk admitted into cache after concurrent bypass+purge!");
            }
        }
    }
    wm_cursor_free(bc);

    wm_close(wm);
    blkcache_free(cache);
    fclose(wmf);
}

/* ---- 10. Step 37 Polygon Query Nth-Malloc & Nth-Pread Fault-Injection Sweeps ---- */

static int poly_res_equal(const struct area_poly_request *req, const struct area_poly_result *a,
                          const struct area_poly_result *b)
{
    if (a->total != b->total || a->nrows != b->nrows)
        return 0;
    if (req->bins != 0u) {
        if (a->hist.requested_bins != b->hist.requested_bins || a->hist.bins != b->hist.bins ||
            a->hist.active_bins != b->hist.active_bins || a->hist.t_epoch != b->hist.t_epoch ||
            a->hist.t_step != b->hist.t_step || a->hist.t_max != b->hist.t_max ||
            a->hist.max_bucket != b->hist.max_bucket || a->hist.bin_buckets != b->hist.bin_buckets ||
            a->hist.bin_seconds != b->hist.bin_seconds || a->hist.total != b->hist.total)
            return 0;
        for (uint32_t i = 0u; i < b->hist.bins; i++) {
            if (a->hist.counts[i] != b->hist.counts[i])
                return 0;
        }
    }
    if (req->export_rows) {
        for (uint32_t i = 0u; i < b->nrows; i++) {
            if (a->rows[i].x != b->rows[i].x || a->rows[i].y != b->rows[i].y ||
                a->rows[i].time != b->rows[i].time)
                return 0;
        }
    }
    return 1;
}

static void sweep_poly_queries(const unsigned char *v2_timed, size_t v2_len)
{
    fi_disarm();
    int fd = write_temp_fd(v2_timed, v2_len);
    if (fd < 0)
        failf("poly_fi", 0, 0, "write_temp_fd failed");
    struct tilefile tf;
    memset(&tf, 0, sizeof tf);
    if (gpt2_open_fd(fd, (uint64_t)v2_len, &tf.v2, &tf.header) != TILEFILE_OK) {
        close(fd);
        failf("poly_fi", 0, 0, "gpt2_open_fd failed");
    }
    tf.format = TILEFILE_FORMAT_V2;
    tf.size = (uint64_t)v2_len;

    struct area_polygon poly;
    memset(&poly, 0, sizeof poly);
    poly.n = 4u;
    poly.v[0] = (struct area_xy){UINT32_C(0x10800000), UINT32_C(0x10100000)};
    poly.v[1] = (struct area_xy){UINT32_C(0x10F00000), UINT32_C(0x10800000)};
    poly.v[2] = (struct area_xy){UINT32_C(0x10800000), UINT32_C(0x10F00000)};
    poly.v[3] = (struct area_xy){UINT32_C(0x10100000), UINT32_C(0x10800000)};
    poly.bounds = (struct area_box){.x0 = UINT32_C(0x10100000), .y0 = UINT32_C(0x10100000),
                                    .x1 = UINT32_C(0x10F00000), .y1 = UINT32_C(0x10F00000)};

    int64_t t_min = 0, t_max = 0;
    uint32_t t_step = 0u, t_bits = 0u;
    if (tilefile_time_info(&tf, &t_min, &t_max, &t_step, &t_bits) != 0)
        failf("poly_fi", 0, 0, "tilefile_time_info failed");
    int64_t mid_t = t_min + (t_max - t_min) / 2;

    struct area_poly_request reqs[3] = {
        {.has_time = 1, .t0 = t_min, .t1 = mid_t},
        {.bins = 128u},
        {.has_time = 1, .export_rows = 1, .include_time = 1, .t0 = t_min, .t1 = mid_t, .limit = 200u},
    };
    struct area_poly_result want[3];
    for (int q = 0; q < 3; q++) {
        if (area_poly_query(&tf, &poly, &reqs[q], &want[q]) != AREA_OK || want[q].total == 0u)
            failf("poly_fi", (uint64_t)q, 0, "baseline polygon query failed");
    }

    struct blkcache *cache = blkcache_new_bytes(2u * 1024u * 1024u);
    if (cache == NULL)
        failf("poly_fi", 0, 0, "blkcache_new failed");

    static const enum fi_action pread_acts[4] = {FI_ACT_SHORT, FI_ACT_EINTR, FI_ACT_EOF, FI_ACT_EIO};
    for (int with_cache = 0; with_cache < 2; with_cache++) {
        tilefile_set_cache(&tf, with_cache ? cache : NULL);
        for (int q = 0; q < 3; q++) {
            /* Alloc fault sweep */
            for (uint64_t n = 1u; n <= 40u; n++) {
                if (with_cache)
                    blkcache_purge(cache, tilefile_dataset_id(&tf));
                fi_reset_all();
                fi_arm(FI_ALLOC, n, 0, FI_ACT_ENOMEM);
                struct area_poly_result got;
                enum area_status st = area_poly_query(&tf, &poly, &reqs[q], &got);
                uint64_t inj = fi_injected(FI_ALLOC);
                fi_disarm();
                g_total_sweeps++;
                g_total_faults_injected += inj;
                if (st == AREA_OK) {
                    if (!poly_res_equal(&reqs[q], &got, &want[q])) {
                        free(got.rows);
                        failf("poly_fi_alloc", n, with_cache, "wrong result after alloc fault");
                    }
                    free(got.rows);
                } else {
                    if (st != AREA_NO_MEMORY || got.rows != NULL || got.total != 0u || got.nrows != 0u) {
                        free(got.rows);
                        failf("poly_fi_alloc", n, with_cache, "bad status or leaked rows on alloc fault");
                    }
                }
                /* Immediate retry on same worker MUST return exact answer (incl. hist bins & rows)! */
                struct area_poly_result retry;
                if (area_poly_query(&tf, &poly, &reqs[q], &retry) != AREA_OK ||
                    !poly_res_equal(&reqs[q], &retry, &want[q])) {
                    free(retry.rows);
                    failf("poly_fi_alloc_retry", n, with_cache, "post-fault retry failed");
                }
                free(retry.rows);
                if (inj == 0u)
                    break;
            }
            /* Pread fault sweep (SHORT, EINTR, EOF, EIO) */
            for (int ai = 0; ai < 4; ai++) {
                enum fi_action act = pread_acts[ai];
                for (uint64_t n = 1u; n <= 30u; n++) {
                    if (with_cache)
                        blkcache_purge(cache, tilefile_dataset_id(&tf));
                    fi_reset_all();
                    fi_arm(FI_PREAD, n, 0, act);
                    struct area_poly_result got;
                    enum area_status st = area_poly_query(&tf, &poly, &reqs[q], &got);
                    uint64_t inj = fi_injected(FI_PREAD);
                    fi_disarm();
                    g_total_sweeps++;
                    g_total_faults_injected += inj;
                    if (act == FI_ACT_SHORT || act == FI_ACT_EINTR) {
                        if (st != AREA_OK || !poly_res_equal(&reqs[q], &got, &want[q])) {
                            free(got.rows);
                            failf("poly_fi_pread_retryable", n, (int)act, "short/EINTR did not recover exactly");
                        }
                        free(got.rows);
                    } else if (st == AREA_OK) {
                        if (!poly_res_equal(&reqs[q], &got, &want[q])) {
                            free(got.rows);
                            failf("poly_fi_pread", n, (int)act, "wrong result");
                        }
                        free(got.rows);
                    } else {
                        enum area_status exp_err = act == FI_ACT_EOF ? AREA_DATA_ERROR : AREA_IO_ERROR;
                        if (st != exp_err || got.rows != NULL || got.total != 0u || got.nrows != 0u) {
                            free(got.rows);
                            failf("poly_fi_pread", n, (int)act, "wrong error code or partial result");
                        }
                    }
                    struct area_poly_result retry;
                    if (area_poly_query(&tf, &poly, &reqs[q], &retry) != AREA_OK ||
                        !poly_res_equal(&reqs[q], &retry, &want[q])) {
                        free(retry.rows);
                        failf("poly_fi_pread_retry", n, (int)act, "post-fault retry failed");
                    }
                    free(retry.rows);
                    if (inj == 0u)
                        break;
                }
            }
        }
    }

    for (int q = 0; q < 3; q++)
        free(want[q].rows);
    tilefile_set_cache(&tf, NULL);
    blkcache_free(cache);
    tilefile_close(&tf);
}

/* ---- 11. Step 38 Manifest Atomic Commit (>= 1,000 runs) & Manifest Query Fault Sweeps ---- */

static void fi_rm_tree_shallow(const char *dir)
{
    DIR *d = opendir(dir);
    if (d != NULL) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                continue;
            char p[512];
            int n = snprintf(p, sizeof p, "%s/%s", dir, de->d_name);
            if (n > 0 && (size_t)n < sizeof p)
                (void)unlink(p);
        }
        closedir(d);
    }
    (void)rmdir(dir);
}

static void fi_assert_no_tmp(const char *dir, const char *label, uint64_t n)
{
    DIR *d = opendir(dir);
    if (d == NULL)
        failf(label, n, 0, "opendir failed during temp-file check");
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strstr(de->d_name, ".mtmp-") != NULL || strstr(de->d_name, ".tmp-") != NULL ||
            strstr(de->d_name, ".tmp.") != NULL || strstr(de->d_name, ".old-") != NULL) {
            closedir(d);
            failf(label, n, 0, "leaked temp file in manifest directory after fault");
        }
    }
    closedir(d);
}

/* A segment whose points have the first `steps` times from `day_base` on, by turns. `timed`: as for build_ref(). */
static int fi_build_steps(const char *path, int64_t anchor, uint32_t step, int64_t slot, int64_t day_base, size_t npts, uint32_t steps, int timed)
{
    fi_disarm();
    FILE *in = tmpfile();
    FILE *runs = tmpfile();
    FILE *out = fopen(path, "w+b"); /* the writer reads larger files back */
    if (in == NULL || runs == NULL || out == NULL) {
        if (in)
            fclose(in);
        if (runs)
            fclose(runs);
        if (out)
            fclose(out);
        return -1;
    }
    unsigned char thdr[IMPORT_TIMED_HEADER_SIZE];
    import_encode_timed_header(thdr, (uint64_t)npts);
    if (fwrite(thdr, 1u, sizeof thdr, in) != sizeof thdr)
        goto fail;
    for (size_t i = 0u; i < npts; i++) {
        uint32_t x = UINT32_C(0x10000000) + (uint32_t)((i * 7919u) & 0x000FFFFFu);
        uint32_t y = UINT32_C(0x10000000) + (uint32_t)((i * 6271u) & 0x000FFFFFu);
        int64_t ts = day_base + (int64_t)(i % steps) * (int64_t)step + (timed & SECONDS ? (int64_t)(i * 7u % step) : 0);
        unsigned char rec[16];
        put64(rec, geo_code(x, y));
        put64(rec + 8, (uint64_t)ts);
        if (fwrite(rec, 1u, sizeof rec, in) != sizeof rec)
            goto fail;
    }
    if (fflush(in) != 0 || fseeko(in, 0, SEEK_SET) != 0)
        goto fail;
    struct build *b = build_start(65536u, runs);
    if (b == NULL || build_add_mode(b, in, 2) != BUILD_OK) {
        build_free(b);
        goto fail;
    }
    struct build_finish_opts opts = {
        .format = BUILD_FORMAT_V2,
        .pyr_thresh = 4096u,
        .time_step = step,
        .open_tmp = counted_open_tmp,
        .has_grid = 1,
        .grid_anchor = anchor,
        .has_slot = 1,
        .want_slot = slot,
        .by_time = (timed & 3) >= 2,
        .seconds = (timed & SECONDS) != 0,
    };
    struct build_header hdr;
    size_t runs_used = 0u;
    enum build_status st = build_finish_opts(b, out, &opts, &hdr, &runs_used);
    build_free(b);
    fclose(in);
    fclose(runs);
    if (fclose(out) != 0 || st != BUILD_OK) {
        unlink(path);
        return -1;
    }
    return 0;
fail:
    fclose(in);
    fclose(runs);
    fclose(out);
    unlink(path);
    return -1;
}

static int fi_build_seg(const char *path, int64_t anchor, uint32_t step, int64_t slot, int64_t day_base, size_t npts)
{
    return fi_build_steps(path, anchor, step, slot, day_base, npts, 600u, 1);
}

static int fi_build_slot_seg(const char *path, int64_t anchor, uint32_t step, int64_t day_base, size_t npts)
{
    return fi_build_seg(path, anchor, step, 0, day_base, npts);
}

static unsigned char *fi_read_file_bytes(const char *path, size_t *len_out)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return NULL;
    unsigned char *buf = read_stream_all(f, len_out);
    fclose(f);
    return buf;
}

static void fi_write_file_bytes(const char *path, const unsigned char *buf, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (f == NULL || (len > 0u && fwrite(buf, 1u, len, f) != len) || fclose(f) != 0)
        failf("man_restore", 0, 0, "failed restoring baseline manifest");
}

/* Open descriptors. All are counted: the lowest free number alone would hide a leak above it. */
static int fi_open_fds(void)
{
    int open_fds = 0;
    for (int fd = 0; fd < 256; fd++)
        open_fds += fcntl(fd, F_GETFD) >= 0;
    return open_fds;
}

/* What the manifest's first segment has: `timed` as for build_ref(). */
static int fi_first_segment(const char *path)
{
    char err[192];
    struct manifest *m = NULL;
    if (manifest_open(path, NULL, &m, err, sizeof err) != 0)
        failf("man_first_segment", 0, 0, err);
    const struct tilefile *tf = &m->segs[0].tf;
    const int has = (gpt2_time_order_bytes(tf->v2) != 0u ? 2 : 1) + (wm_get_params(tilefile_wm(tf))->seconds ? SECONDS : 0);
    manifest_close(m);
    return has;
}

static const char *fi_zone_id(uint32_t z)
{
    static const char *const id[] = {"square", "corner", "none"};
    return id[z];
}

static const char *fi_zone_name(uint32_t z)
{
    return z == 0u ? "With a hole" : "";
}

/* Zones where fi_build_steps() puts its points: a square with a hole, a corner that lies over it, and one without an area. */
static size_t fi_zones(unsigned char out[1024])
{
    enum { AT = 0x10000000 };
    static const struct corner c[] = {
        {0u, 0u, 0u, AT + 0x10000, AT + 0x10000}, {0u, 0u, 0u, AT + 0xD0000, AT + 0x10000}, {0u, 0u, 0u, AT + 0xD0000, AT + 0xD0000},
        {0u, 0u, 0u, AT + 0x10000, AT + 0xD0000}, {0u, 0u, 1u, AT + 0x40000, AT + 0x40000}, {0u, 0u, 1u, AT + 0x90000, AT + 0x40000},
        {0u, 0u, 1u, AT + 0x90000, AT + 0x90000}, {0u, 0u, 1u, AT + 0x40000, AT + 0x90000}, {1u, 0u, 0u, AT, AT},
        {1u, 0u, 0u, AT + 0x90000, AT},           {1u, 0u, 0u, AT, AT + 0x90000},
    };
    return zone_bytes(c, sizeof c / sizeof c[0], 3u, fi_zone_id, fi_zone_name, out);
}

/* Counts the points of the manifest's segments in these zones. */
static void fi_make_tables(const char *dir, const char *man)
{
    unsigned char bytes[1024];
    char err[256] = "";
    const char *why = "";
    struct manifest *m = NULL;
    struct zones_file files[MANIFEST_MAX_SEGMENTS];
    struct zones_result sum;
    struct text made = {0};
    struct zones *z = zones_read(bytes, fi_zones(bytes), UINT64_MAX, &why);
    const int dir_fd = open(dir, O_RDONLY | O_DIRECTORY);
    if (z == NULL || dir_fd < 0 || manifest_open(man, NULL, &m, err, sizeof err) != 0)
        failf("man_zones", 0, 0, err);
    const size_t n = manifest_zones_files(m, files);
    if (zones_make(z, "areas", dir_fd, files, n, UINT64_C(1) << 30, &made, &sum, err, sizeof err) != n ||
        zones_place(dir_fd, &made, err, sizeof err) != 0)
        failf("man_zones", n, 0, err);
    zones_end(dir_fd, &made, 1);
    manifest_close(m);
    zones_free(z);
    close(dir_fd);
}

/* 1 if each of the manifest's segments has its table of zones, and these have as many points. */
static int fi_has_tables(const char *dir, const char *man)
{
    char err[256] = "";
    int http;
    uint64_t points = 0u;
    struct manifest *m = NULL;
    struct zones_file files[MANIFEST_MAX_SEGMENTS];
    const int dir_fd = open(dir, O_RDONLY | O_DIRECTORY);
    if (dir_fd < 0 || manifest_open(man, NULL, &m, err, sizeof err) != 0)
        failf("man_zones", 0, 0, err);
    struct zones_set *s = zones_open_set(dir_fd, "areas", 1, files, manifest_zones_files(m, files), &http, err, sizeof err);
    for (size_t i = 0u; s != NULL && i < s->n; i++)
        points += s->table[i]->count;
    const int all = s != NULL && points == m->header.count;
    zones_close_set(s);
    manifest_close(m);
    close(dir_fd);
    return all;
}

/* The tables of zones in the folder whose names aren't in `but`, each with a byte 0 behind it. */
static struct text fi_tables(const char *dir, const struct text *but)
{
    struct text names = {0};
    DIR *d = opendir(dir);
    for (const struct dirent *e; d != NULL && (e = readdir(d)) != NULL;) {
        int has = strstr(e->d_name, ".gpzt") == NULL;
        for (size_t at = 0u; !has && but != NULL && at < but->length; at += strlen(but->data + at) + 1u)
            has = strcmp(but->data + at, e->d_name) == 0;
        if (!has)
            text_put(&names, e->d_name, strlen(e->d_name) + 1u);
    }
    if (d == NULL || names.failed)
        failf("man_tables", 0, 0, "can't list the folder");
    closedir(d);
    return names;
}

static const unsigned char SOMEONES[] = "someone's table";

static size_t fi_someones_in(const struct text *names)
{
    size_t n = 0u;
    for (size_t at = 0u; at < names->length; at++)
        n += names->data[at] == '\0';
    return n;
}

/* Puts files with these names there; or, if `look`, counts those that still are as they were put there. */
static size_t fi_someones(const char *dir, const struct text *names, int look)
{
    size_t same = 0u;
    for (size_t at = 0u; at < names->length; at += strlen(names->data + at) + 1u) {
        char path[512];
        snprintf(path, sizeof path, "%s/%s", dir, names->data + at);
        if (!look) {
            fi_write_file_bytes(path, SOMEONES, sizeof SOMEONES);
            continue;
        }
        size_t size = 0u;
        unsigned char *is = fi_read_file_bytes(path, &size);
        same += is != NULL && size == sizeof SOMEONES && memcmp(is, SOMEONES, size) == 0;
        free(is);
    }
    return same;
}

/* How many files there are in the folder. */
static unsigned fi_files_in(const char *dir)
{
    unsigned n = 0u;
    DIR *d = opendir(dir);
    if (d == NULL)
        failf("man_files", 0, 0, "opendir failed");
    while (readdir(d) != NULL)
        n++;
    closedir(d);
    return n;
}

/* catches: a command that opens all files of a manifest and keeps their lists of times, though it won't ask for any: 64 files with a point in
 * each of 65,536 steps have 150 MB of them, and `merge --mem 1M` held these beside its 1 MB. */
static void test_manifest_commands_hold_no_lists_of_times(void)
{
    enum { FILES = 16, STEPS = 32768 };
    const size_t list = STEPS * 36u; /* of one file */
    const int64_t anchor = 1700000000;
    char dir[] = "/tmp/gpstiles_fi_man_XXXXXX", seg[FILES][96], man[96], other[96], err[192] = "";
    const char *add[FILES];
    if (mkdtemp(dir) == NULL)
        failf("man_memory", 0, 0, "mkdtemp failed");
    snprintf(man, sizeof man, "%s/m.gpsm", dir);
    snprintf(other, sizeof other, "%s/merged.gpt2", dir);
    for (unsigned i = 0u; i < FILES; i++) { /* two files a slot */
        snprintf(seg[i], sizeof seg[i], "%s/s%u.gpt2", dir, i);
        add[i] = seg[i];
        if (fi_build_steps(seg[i], anchor, 60u, i / 2u, anchor + (int64_t)i * STEPS * 60, STEPS, STEPS, 2) != 0)
            failf("man_memory", i, 0, "can't build the files");
    }
    const struct manifest_merge_opts opts = {.mem_bytes = 1u << 20};
    const struct manifest_merge_opts longer = {.mem_bytes = 1u << 20, .has_grid = 1, .grid_anchor = anchor, .grid_step = 960u};
    static const char *const LABEL[] = {"man_memory_add",  "man_memory_verify", "man_memory_reopen",
                                        "man_memory_drop", "man_memory_merge",  "man_memory_compact"};
    for (int c = 0; c < 6; c++) {
        struct manifest_commit_info ci;
        struct manifest_verify_result r;
        uint32_t n = 0u;
        uint64_t points = 0u, bytes = 0u;
        const char *in = man;
        struct manifest *used = NULL, *again = NULL;
        fi_reset_all();
        fi_set_force_single_thread(1);
        if (c == 2 && manifest_open(man, NULL, &used, err, sizeof err) != 0)
            failf(LABEL[c], 0, 0, err);
        fi_watch_memory();
        const int rc = c == 0   ? manifest_cmd_add(man, add, FILES, &ci, err, sizeof err)
                       : c == 1 ? (int)manifest_verify_path(man, &r)
                       : c == 2 ? manifest_reopen(used, &again, err, sizeof err)
                       : c == 3 ? manifest_cmd_drop(man, MANIFEST_DROP_SLOT, 0, NULL, &ci, &n, err, sizeof err)
                       : c == 4 ? manifest_cmd_merge_to_gpt2(&in, 1u, other, &longer, &points, &bytes, err, sizeof err)
                                : manifest_cmd_merge_compact(man, man, &opts, &ci, &n, err, sizeof err);
        const size_t most = fi_most_held();
        fi_reset_all();
        if (rc != 0)
            failf(LABEL[c], 0, 0, err);
        if (most > FILES * list)
            failf(LABEL[c], most, 0, "holds more than all files' lists of times would take");
        manifest_close(again);
        manifest_close(used);
        g_total_sweeps++;
    }
    fi_rm_tree_shallow(dir);
}

static void sweep_manifest_atomic_commit(void)
{
    fi_disarm();
    char dir_tmpl[] = "/tmp/gpstiles_fi_man_XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    if (dir == NULL)
        failf("man_fi_setup", 0, 0, "mkdtemp failed");

    const int64_t anchor = 1700000000;
    const uint32_t step = 60u;
    const size_t npts = 240u;
    char p_s0[320], p_s1[320], p_s2[320], p_s3[320], p_man[320], p_dst[320], p_rolled[320], p_keep[320], p_exact[320], p_e0[320], p_e1[320];
    snprintf(p_s0, sizeof p_s0, "%s/src0.gpt2", dir);
    snprintf(p_s1, sizeof p_s1, "%s/src1.gpt2", dir);
    snprintf(p_s2, sizeof p_s2, "%s/src2.gpt2", dir);
    snprintf(p_s3, sizeof p_s3, "%s/src3.gpt2", dir);
    snprintf(p_man, sizeof p_man, "%s/ds.gpsm", dir);
    snprintf(p_dst, sizeof p_dst, "%s/dst.gpsm", dir);
    snprintf(p_rolled, sizeof p_rolled, "%s/rolled.gpsm", dir);
    snprintf(p_keep, sizeof p_keep, "%s/keep.gpsm", dir);
    snprintf(p_exact, sizeof p_exact, "%s/exact.gpsm", dir);
    snprintf(p_e0, sizeof p_e0, "%s/exact0.gpt2", dir);
    snprintf(p_e1, sizeof p_e1, "%s/exact1.gpt2", dir);

    if (fi_build_slot_seg(p_s0, anchor, step, anchor + 100 * (int64_t)step, npts) != 0 ||
        fi_build_slot_seg(p_s1, anchor, step, anchor + 1500 * (int64_t)step, npts) != 0 ||
        fi_build_slot_seg(p_s2, anchor, step, anchor + 3000 * (int64_t)step, npts) != 0 ||
        fi_build_slot_seg(p_s3, anchor, step, anchor + 4500 * (int64_t)step, npts) != 0)
        failf("man_fi_setup", 0, 0, "failed building test epoch segments");

    char err[192];
    struct manifest_commit_info ci;
    const char *init_segs[2] = {p_s0, p_s1};
    if (manifest_cmd_add(p_man, init_segs, 2u, &ci, err, sizeof err) != 0 || ci.generation != 1u ||
        ci.seg_count != 2u || ci.total_points != 2u * npts)
        failf("man_fi_setup", 0, 0, "initial manifest_cmd_add failed");

    size_t base_len = 0u;
    unsigned char *base_man = fi_read_file_bytes(p_man, &base_len);
    if (base_man == NULL)
        failf("man_fi_setup", 0, 0, "failed reading baseline manifest");

    /* Baseline pre-existing destination manifest for Op 3: seed p_dst by pre-compacting p_man -> p_dst ONCE
     * so p_dst ALREADY references the EXACT compacted canonical segment (proving rollback never unlinks it!). */
    {
        struct manifest_merge_opts init_mopts = {.mem_bytes = 8u * 1024u * 1024u};
        uint32_t bs = 0u;
        if (manifest_cmd_merge_compact(p_man, p_dst, &init_mopts, &ci, &bs, err, sizeof err) != 0 || ci.generation != 1u ||
            ci.seg_count != 1u || ci.total_points != 2u * npts)
            failf("man_fi_setup", 0, 0, "initial dst pre-compaction failed");
    }
    size_t dst_base_len = 0u;
    unsigned char *dst_base_man = fi_read_file_bytes(p_dst, &dst_base_len);
    if (dst_base_man == NULL)
        failf("man_fi_setup", 0, 0, "failed reading dst baseline manifest");

    fi_write_file_bytes(p_keep, base_man, base_len); /* gc leaves alone what another manifest names */
    /* The same two segments with a rollup, in a manifest of its own. */
    const struct manifest_merge_opts mopts = {.mem_bytes = 8u * 1024u * 1024u}, topts = {.mem_bytes = 1u, .by_time = 1};
    if (manifest_cmd_add(p_rolled, init_segs, 2u, &ci, err, sizeof err) != 0 ||
        manifest_cmd_rollup(p_rolled, &mopts, &ci, err, sizeof err) != 0 || ci.generation != 2u || ci.rollup_segments != 2u)
        failf("man_fi_setup", 0, 0, "manifest_cmd_rollup failed");
    size_t rolled_len = 0u;
    unsigned char *rolled_man = fi_read_file_bytes(p_rolled, &rolled_len);
    if (rolled_man == NULL)
        failf("man_fi_setup", 0, 0, "failed reading manifest with a rollup");
    /* And two segments that know their points' seconds. */
    const char *exact_segs[2] = {p_e0, p_e1};
    size_t exact_len = 0u;
    if (fi_build_steps(p_e0, anchor, step, 0, anchor + 100 * (int64_t)step, npts, 600u, 1 + SECONDS) != 0 ||
        fi_build_steps(p_e1, anchor, step, 0, anchor + 1500 * (int64_t)step, npts, 600u, 1 + SECONDS) != 0 ||
        manifest_cmd_add(p_exact, exact_segs, 2u, &ci, err, sizeof err) != 0)
        failf("man_fi_setup", 0, 0, "a manifest of files with seconds failed");
    unsigned char *exact_man = fi_read_file_bytes(p_exact, &exact_len);
    if (exact_man == NULL)
        failf("man_fi_setup", 0, 0, "failed reading the manifest of files with seconds");
    const struct {
        const unsigned char *bytes;
        size_t len;
        uint64_t generation;
        uint32_t rollup_segs;
    } begin[] = {{base_man, base_len, 1u, 0u}, {rolled_man, rolled_len, 2u, 2u}, {exact_man, exact_len, 1u, 0u}};

    struct {
        enum fi_class cls;
        enum fi_action act;
        int sticky;
    } cfgs[] = {
        {FI_ALLOC, FI_ACT_ENOMEM, 0},
        {FI_ALLOC, FI_ACT_ENOMEM, 1},
        {FI_WRITE, FI_ACT_ENOSPC, 0},
        {FI_WRITE, FI_ACT_EIO, 0},
        {FI_WRITE, FI_ACT_SHORT, 0},
        {FI_WRITE, FI_ACT_ONCE, 0},
        {FI_FSYNC_FILE, FI_ACT_EIO, 0},
        {FI_FSYNC_FILE, FI_ACT_ENOSPC, 0},
        {FI_FSYNC_DIR, FI_ACT_EIO, 0},
        {FI_FSYNC_DIR, FI_ACT_ENOSPC, 0},
        {FI_RENAME, FI_ACT_EIO, 0},
        {FI_RENAME, FI_ACT_ENOSPC, 0},
        {FI_PREAD, FI_ACT_EIO, 0},
        {FI_PREAD, FI_ACT_EOF, 0},
        {FI_PREAD, FI_ACT_EINTR, 0},
        {FI_PREAD, FI_ACT_SHORT, 0},
    };
    uint64_t cls_inj[FI_CLASS_N] = {0};
    uint64_t faulted_commits = 0u;

    enum man_op { OP_ADD, OP_DROP, OP_COMPACT, OP_COMPACT_BY_TIME, OP_COMPACT_ELSEWHERE, OP_ROLLUP };
    static const struct {
        const char *label;
        enum man_op op;
        int begin;             /* with the manifest begin[]: 1 has a rollup, 2 knows its points' seconds */
        int threads;           /* the files are verified at the same time, so any of them can meet the fault */
        int zones;             /* 1: its segments have tables of zones, which the new ones get too; 2: files with these tables' names are there */
        uint32_t segs, days;   /* afterwards: segments, and points in npts */
        uint32_t rollup_segs;  /* afterwards: segments in the rollup */
    } ops[] = {
        {"man_add", OP_ADD, 0, 0, 0, 3u, 3u, 0u},
        {"man_add_two", OP_ADD, 0, 0, 0, 4u, 4u, 0u}, /* one of them fails: nothing of the other stays */
        {"man_add_threads", OP_ADD, 0, 1, 0, 4u, 4u, 0u},
        {"man_drop", OP_DROP, 0, 0, 0, 1u, 1u, 0u},
        {"man_compact", OP_COMPACT, 0, 0, 0, 1u, 2u, 0u},
        {"man_compact_by_time", OP_COMPACT_BY_TIME, 0, 0, 0, 1u, 2u, 0u},
        {"man_compact_seconds", OP_COMPACT, 2, 0, 0, 1u, 2u, 0u},
        {"man_compact_seconds_by_time", OP_COMPACT_BY_TIME, 2, 0, 0, 1u, 2u, 0u},
        {"man_compact_oop", OP_COMPACT_ELSEWHERE, 0, 0, 0, 1u, 2u, 0u}, /* over the existing dst.gpsm */
        {"man_rollup", OP_ROLLUP, 0, 0, 0, 2u, 2u, 2u},
        {"man_add_rolled", OP_ADD, 1, 0, 0, 3u, 3u, 2u},
        {"man_drop_rolled", OP_DROP, 1, 0, 0, 1u, 1u, 0u},
        {"man_compact_rolled", OP_COMPACT, 1, 0, 0, 1u, 2u, 0u},
        {"man_add_two_zones", OP_ADD, 0, 0, 1, 4u, 4u, 0u},
        {"man_compact_zones", OP_COMPACT, 0, 0, 1, 1u, 2u, 0u},
        {"man_add_two_zones_there", OP_ADD, 0, 0, 2, 4u, 4u, 0u},
        {"man_compact_zones_there", OP_COMPACT, 0, 0, 2, 1u, 2u, 0u},
    };
    for (size_t oi = 0u; oi < sizeof ops / sizeof ops[0]; oi++) {
        const enum man_op op = ops[oi].op;
        const char *label = ops[oi].label;
        const char *target_man = op == OP_COMPACT_ELSEWHERE ? p_dst : p_man;
        const uint32_t prev_segs = op == OP_COMPACT_ELSEWHERE ? 1u : 2u, prev_rollup = begin[ops[oi].begin].rollup_segs;
        const uint64_t prev_gen = begin[ops[oi].begin].generation, prev_pts = 2u * npts;
        const int merged = (op == OP_COMPACT_BY_TIME ? 2 : 1) + (ops[oi].begin == 2 ? SECONDS : 0);
        const uint32_t new_segs = ops[oi].segs, new_rollup = ops[oi].rollup_segs;
        const uint64_t new_pts = ops[oi].days * npts;
        struct text old_tables = {0}, new_tables = {0};
        if (ops[oi].zones) {
            fi_disarm();
            fi_write_file_bytes(p_man, base_man, base_len);
            fi_make_tables(dir, p_man);
            old_tables = fi_tables(dir, NULL);
        }
        for (size_t c = 0u; c < sizeof cfgs / sizeof cfgs[0]; c++) {
            for (uint64_t n = ops[oi].zones == 2 && c == 0u ? 0u : 1u;; n++) { /* 0: nothing fails, to learn the names */
                fi_disarm();
                fi_write_file_bytes(p_man, begin[ops[oi].begin].bytes, begin[ops[oi].begin].len);
                fi_write_file_bytes(p_dst, dst_base_man, dst_base_len);
                if (ops[oi].zones)
                    (void)unlink(p_dst); /* it names the merged file, which must be new to get its table */
                uint32_t gcr = 0u, gck = 0u;
                (void)manifest_cmd_gc(p_man, 0, &gcr, &gck, err, sizeof err);
                (void)manifest_cmd_gc(p_dst, 0, &gcr, &gck, err, sizeof err);
                (void)fi_someones(dir, &new_tables, 0);

                fi_reset_all();
                fi_set_force_single_thread(!ops[oi].threads);
                if (n > 0u)
                    fi_arm(cfgs[c].cls, n, cfgs[c].sticky, cfgs[c].act);

                int rc = -1;
                uint32_t changed = 0u;
                const char *add[2] = {p_s2, p_s3};
                const int open_fds = fi_open_fds();
                const unsigned files = fi_files_in(dir);
                switch (op) {
                case OP_ADD: rc = manifest_cmd_add(p_man, add, new_segs - prev_segs, &ci, err, sizeof err); break;
                case OP_DROP:
                    rc = manifest_cmd_drop(p_man, MANIFEST_DROP_BEFORE, anchor + 1500 * (int64_t)step, NULL, &ci, &changed,
                                           err, sizeof err);
                    break;
                case OP_COMPACT:
                case OP_COMPACT_BY_TIME:
                case OP_COMPACT_ELSEWHERE:
                    rc = manifest_cmd_merge_compact(p_man, target_man, op == OP_COMPACT_BY_TIME ? &topts : &mopts, &ci, &changed, err,
                                                    sizeof err);
                    break;
                case OP_ROLLUP: rc = manifest_cmd_rollup(p_man, &mopts, &ci, err, sizeof err); break;
                }
                uint64_t inj = fi_injected(cfgs[c].cls);
                fi_disarm();
                g_total_sweeps++;
                g_total_faults_injected += inj;
                if (inj > 0u)
                    faulted_commits++;
                cls_inj[cfgs[c].cls] += inj;

                /* Invariant 1: ZERO leaked .tmp- files and descriptors after any commit or injected failure! */
                fi_assert_no_tmp(dir, label, n);
                if (fi_open_fds() != open_fds)
                    failf(label, n, cfgs[c].sticky, "file descriptor leaked by a manifest commit");
                if (fi_unsafe_commits() != 0u)
                    failf(label, n, cfgs[c].sticky, "manifest in place before the names of its files were synced");

                if (ops[oi].zones && !fi_has_tables(dir, p_man))
                    failf(label, n, cfgs[c].sticky, "a manifest that is in place lacks a table of zones");

                /* Invariant 2: On-disk target manifest ALWAYS passes full cryptographic/structural verification! */
                struct manifest_verify_result mvr;
                if (manifest_verify_path(target_man, &mvr) != VERIFY_OK)
                    failf(label, n, cfgs[c].sticky, "manifest corrupted after faulted atomic commit!");
                if (op == OP_COMPACT_ELSEWHERE) {
                    struct manifest_verify_result src_mvr;
                    if (manifest_verify_path(p_man, &src_mvr) != VERIFY_OK || src_mvr.generation != 1u ||
                        src_mvr.seg_count != 2u || src_mvr.total_points != 2u * npts)
                        failf(label, n, cfgs[c].sticky, "out-of-place compact mutated source manifest!");
                }

                if (rc == 0) {
                    if (mvr.generation != prev_gen + 1u || mvr.seg_count != new_segs || mvr.total_points != new_pts ||
                        mvr.rollup_segments != new_rollup)
                        failf(label, n, cfgs[c].sticky, "rc==0 produced wrong manifest state");
                    if ((op == OP_COMPACT || op == OP_COMPACT_BY_TIME) && fi_first_segment(p_man) != merged)
                        failf(label, n, cfgs[c].sticky, "a merge left out the points by time or their seconds, and nobody was told");
                } else {
                    if (cfgs[c].cls == FI_PREAD &&
                        (cfgs[c].act == FI_ACT_EINTR || cfgs[c].act == FI_ACT_SHORT))
                        failf(label, n, cfgs[c].sticky, "retryable pread EINTR/SHORT failed atomic commit");
                    int is_prev = (mvr.generation == prev_gen && mvr.seg_count == prev_segs && mvr.total_points == prev_pts &&
                                   mvr.rollup_segments == prev_rollup);
                    /* With the new manifest in place, the folder can't be synced. */
                    int is_post_rename_dirsync =
                        (cfgs[c].cls == FI_FSYNC_DIR && mvr.generation == prev_gen + 1u && mvr.seg_count == new_segs &&
                         mvr.total_points == new_pts && mvr.rollup_segments == new_rollup);
                    if (!is_prev && !is_post_rename_dirsync)
                        failf(label, n, cfgs[c].sticky, "failed commit mutated manifest to invalid state");
                    if (is_prev && fi_someones(dir, &new_tables, 1) != fi_someones_in(&new_tables))
                        failf(label, n, cfgs[c].sticky, "failed commit replaced a table that isn't its own");
                    if (is_prev && fi_files_in(dir) != files)
                        failf(label, n, cfgs[c].sticky, "failed commit left a file behind");
                }

                if (inj == 0u) {
                    if (rc != 0)
                        failf(label, n, cfgs[c].sticky, "unfaulted manifest commit failed");
                    if (n > 0u)
                        break;
                    new_tables = fi_tables(dir, &old_tables);
                    if (new_tables.length == 0u)
                        failf(label, n, 0, "vacuous: no new table");
                    continue;
                }
                /* Cap FI_PREAD per op/action at 64 (full tilefile_verify_fd pread is already swept exhaustively in §1)
                 * while keeping FI_ALLOC, FI_WRITE, FI_FSYNC_FILE, FI_FSYNC_DIR, and FI_RENAME 100% exhaustive. */
                if (cfgs[c].cls == FI_PREAD && n >= 64u)
                    break;
            }
        }
        if (ops[oi].zones) { /* without segments there are no tables */
            const int dir_fd = open(dir, O_RDONLY | O_DIRECTORY);
            struct dirent *e;
            DIR *d = dir_fd < 0 ? NULL : fdopendir(dir_fd);
            unsigned tables = 0u;
            while (d != NULL && (e = readdir(d)) != NULL)
                tables += strstr(e->d_name, ".gpzt") != NULL && unlinkat(dir_fd, e->d_name, 0) == 0;
            if (d == NULL || tables < 2u)
                failf(label, tables, 0, "the segments had no tables");
            closedir(d);
        }
        free(old_tables.data);
        free(new_tables.data);
    }

    /* A merged file replaces others that gc then deletes. So a wrong bit in anything that a merge writes, in the merged file,
     * in the times that wait in temporary files or in the manifest, is either noticed, and the manifest stays as it was, or
     * leaves no trace (in a header that is written again at the end). `streamed`: with too little memory for the times.
     * `by_time`: the points also in the order of their times. `exact`: with their seconds. */
    for (unsigned v = 0u; v < 8u; v++) {
        const int exact = v >= 6u, by_time = v == 4u || v == 5u, rolled = v < 4u && (v & 1u) != 0u, streamed = v < 4u ? (v & 2u) != 0u : (v & 1u) != 0u;
        const char *label = exact     ? "man_compact_flip_seconds"
                            : by_time ? "man_compact_flip_by_time"
                            : rolled  ? "man_rollup_flip"
                            : streamed ? "man_compact_flip_streamed"
                                       : "man_compact_flip";
        const struct manifest_merge_opts fopts = {.mem_bytes = streamed ? 1u : 8u * 1024u * 1024u, .by_time = by_time};
        uint64_t refused = 0u, flipped = 0u;
        unsigned char *right = NULL; /* the manifest without a wrong bit: it has the fingerprints of its files */
        size_t right_len = 0u;
        for (uint64_t n = 1u, last = UINT64_MAX; n <= last; n++) {
            fi_disarm();
            fi_write_file_bytes(p_man, begin[exact ? 2 : 0].bytes, begin[exact ? 2 : 0].len);
            uint32_t gcr = 0u, gck = 0u;
            (void)manifest_cmd_gc(p_man, 0, &gcr, &gck, err, sizeof err);
            (void)unlink(p_dst); /* it names the same merged file, which must be made anew */
            (void)manifest_cmd_gc(p_man, 0, &gcr, &gck, err, sizeof err);
            fi_reset_all();
            fi_set_force_single_thread(1);
            if (n > 1u)
                fi_arm(FI_WRITE, n - 1u, 0, FI_ACT_FLIP);
            int rc = rolled ? manifest_cmd_rollup(p_man, &fopts, &ci, err, sizeof err)
                            : manifest_cmd_merge_compact(p_man, p_man, &fopts, &ci, &gck, err, sizeof err);
            uint64_t writes = fi_calls(FI_WRITE), inj = fi_injected(FI_WRITE);
            fi_disarm();
            size_t got_len = 0u;
            unsigned char *got = fi_read_file_bytes(p_man, &got_len);
            if (n == 1u) { /* counts them */
                if (rc != 0 || writes < 5u || got == NULL)
                    failf(label, 0u, 0, "a merge without a fault failed");
                last = writes + 1u;
                right = got;
                right_len = got_len;
                continue;
            }
            if (rc == 0 && (got == NULL || got_len != right_len || memcmp(got, right, got_len) != 0))
                failf(label, n - 1u, 0, "a wrong bit changed the merged data, and nobody noticed");
            free(got);
            g_total_sweeps++;
            g_total_faults_injected += inj;
            fi_assert_no_tmp(dir, label, n);
            struct manifest_verify_result mvr;
            if (manifest_verify_path(p_man, &mvr) != VERIFY_OK)
                failf(label, n - 1u, 0, "a damaged merged file got into the manifest");
            if (mvr.generation != (rc == 0 ? 2u : 1u))
                failf(label, n - 1u, 0, "a refused merge changed the manifest");
            flipped += inj;
            refused += rc != 0;
        }
        free(right);
        if (refused < 3u)
            failf(label, flipped, 0, "too few merges with a wrong bit were refused");
    }

    /* A segment that is already in the folder under its final name, as after a power cut before the manifest was written:
     * its name, too, must be synced before the manifest that needs it. */
    {
        fi_disarm();
        const char *add1[1] = {p_s2};
        fi_write_file_bytes(p_man, base_man, base_len);
        if (manifest_cmd_add(p_man, add1, 1u, &ci, err, sizeof err) != 0)
            failf("man_leftover", 0, 0, "add failed");
        fi_write_file_bytes(p_man, base_man, base_len); /* back to before; the segment stays */
        fi_reset_all();
        if (manifest_cmd_add(p_man, add1, 1u, &ci, err, sizeof err) != 0 || fi_calls(FI_RENAME) != 1u)
            failf("man_leftover", 1u, 0, "adding a segment that is already in the folder must rename the manifest alone");
        if (fi_unsafe_commits() != 0u)
            failf("man_leftover", 1u, 0, "manifest in place before the names of its files were synced");
    }

    /* Restore baseline manifests */
    fi_disarm();
    fi_write_file_bytes(p_man, base_man, base_len);
    fi_write_file_bytes(p_dst, dst_base_man, dst_base_len);
    {
        uint32_t gcr = 0u, gck = 0u;
        (void)manifest_cmd_gc(p_man, 0, &gcr, &gck, err, sizeof err);
        (void)manifest_cmd_gc(p_dst, 0, &gcr, &gck, err, sizeof err);
    }

    if (cls_inj[FI_ALLOC] == 0u || cls_inj[FI_WRITE] == 0u || cls_inj[FI_FSYNC_FILE] == 0u ||
        cls_inj[FI_FSYNC_DIR] == 0u || cls_inj[FI_RENAME] == 0u || cls_inj[FI_PREAD] == 0u)
        failf("man_fi_vacuity", faulted_commits, 0, "vacuous: one or more fault classes never fired in manifest commit");

    /* Ensure >= 1,000 actually fault-injected atomic commit runs (every iteration injects >= 1 fault). */
    while (faulted_commits < 1000u) {
        const enum fi_class extra_cls = (faulted_commits & 1u) ? FI_WRITE : FI_ALLOC;
        const enum fi_action extra_act = extra_cls == FI_WRITE ? FI_ACT_ENOSPC : FI_ACT_ENOMEM;
        uint64_t fn = (faulted_commits % 6u) + 1u;
        fi_disarm();
        fi_write_file_bytes(p_man, base_man, base_len);
        uint32_t gcr = 0u, gck = 0u;
        (void)manifest_cmd_gc(p_man, 0, &gcr, &gck, err, sizeof err);
        fi_reset_all();
        fi_arm(extra_cls, fn, 1, extra_act);
        const char *add1[1] = {p_s2};
        int rc = manifest_cmd_add(p_man, add1, 1u, &ci, err, sizeof err);
        uint64_t inj = fi_injected(extra_cls);
        fi_disarm();
        g_total_sweeps++;
        g_total_faults_injected += inj;
        if (inj == 0u)
            failf("man_pad1000", fn, 1, "padding commit failed to inject fault");
        faulted_commits++;
        fi_assert_no_tmp(dir, "man_pad1000", fn);
        struct manifest_verify_result mvr;
        if (manifest_verify_path(p_man, &mvr) != VERIFY_OK)
            failf("man_pad1000", fn, 1, "manifest corrupted");
        if (rc != 0 && (mvr.generation != 1u || mvr.seg_count != 2u || mvr.total_points != 2u * npts))
            failf("man_pad1000", fn, 1, "failed commit altered prior manifest");
    }

    /* Verify ZERO file-descriptor leaks when manifest_open fails under FI_ALLOC at every allocation point! */
    fi_disarm();
    const int base_open = fi_open_fds();
    for (uint64_t n = 1u; n <= 40u; n++) {
        fi_reset_all();
        fi_arm(FI_ALLOC, n, 0, FI_ACT_ENOMEM);
        struct manifest *om = NULL;
        int orc = manifest_open(p_rolled, NULL, &om, err, sizeof err); /* two segments and a rollup */
        uint64_t inj = fi_injected(FI_ALLOC);
        fi_disarm();
        g_total_sweeps++;
        g_total_faults_injected += inj;
        if (orc == 0)
            manifest_close(om);
        if (fi_open_fds() != base_open)
            failf("man_open_fd", n, 0, "file descriptor leaked across manifest_open FI_ALLOC failure");
        if (inj == 0u)
            break;
    }

    /* `verify` doesn't call a file damaged that can't be read, or that there is no memory for. */
    for (unsigned cls = 0u; cls < 2u; cls++) {
        for (uint64_t n = 1u;; n++) {
            fi_reset_all();
            fi_set_force_single_thread(1);
            fi_arm(cls == 0u ? FI_PREAD : FI_ALLOC, n, 0, cls == 0u ? FI_ACT_EIO : FI_ACT_ENOMEM);
            struct manifest_verify_result mvr;
            const enum verify_status got = manifest_verify_path(p_rolled, &mvr);
            const uint64_t inj = fi_injected(cls == 0u ? FI_PREAD : FI_ALLOC);
            fi_disarm();
            g_total_sweeps++;
            g_total_faults_injected += inj;
            if (got != (inj == 0u ? VERIFY_OK : cls == 0u ? VERIFY_IO_ERROR : VERIFY_NO_MEMORY))
                failf(cls == 0u ? "man_verify_eio" : "man_verify_enomem", n, 0, mvr.message[0] != '\0' ? mvr.message : "ok");
            if (inj == 0u)
                break;
        }
    }

    /* Manifest query (open + tile_counts_time + poly_query_limits) fault sweep + immediate retry */
    fi_disarm();
    fi_write_file_bytes(p_man, base_man, base_len);
    {
        uint32_t gcr = 0u, gck = 0u;
        (void)manifest_cmd_gc(p_man, 0, &gcr, &gck, err, sizeof err);
    }
    struct manifest *man = NULL;
    if (manifest_open(p_man, NULL, &man, err, sizeof err) != 0)
        failf("man_q_setup", 0, 0, err);
    struct area_polygon poly;
    memset(&poly, 0, sizeof poly);
    poly.n = 4u;
    poly.v[0] = (struct area_xy){UINT32_C(0x10080000), UINT32_C(0x10010000)};
    poly.v[1] = (struct area_xy){UINT32_C(0x100F0000), UINT32_C(0x10080000)};
    poly.v[2] = (struct area_xy){UINT32_C(0x10080000), UINT32_C(0x100F0000)};
    poly.v[3] = (struct area_xy){UINT32_C(0x10010000), UINT32_C(0x10080000)};
    poly.bounds = (struct area_box){.x0 = UINT32_C(0x10010000), .y0 = UINT32_C(0x10010000),
                                    .x1 = UINT32_C(0x100F0000), .y1 = UINT32_C(0x100F0000)};
    struct area_poly_request preq = {.has_time = 1,
                                     .export_rows = 1,
                                     .include_time = 1,
                                     .t0 = anchor + 200 * (int64_t)step,
                                     .t1 = anchor + 1800 * (int64_t)step,
                                     .limit = 100u};
    struct area_poly_result want_pr;
    const char *why = NULL;
    if (manifest_poly_query_limits(man, &poly, &preq, NULL, &want_pr, &why) != AREA_OK || want_pr.total == 0u)
        failf("man_q_setup", 0, 0, "baseline manifest_poly_query_limits failed");
    const enum fi_class qcls[3] = {FI_ALLOC, FI_PREAD, FI_PREAD};
    const enum fi_action qact[3] = {FI_ACT_ENOMEM, FI_ACT_EIO, FI_ACT_EOF};
    for (size_t qi = 0u; qi < 3u; qi++) {
        for (uint64_t n = 1u; n <= 40u; n++) {
            fi_reset_all();
            fi_arm(qcls[qi], n, 0, qact[qi]);
            struct area_poly_result got;
            enum area_status st = manifest_poly_query_limits(man, &poly, &preq, NULL, &got, &why);
            uint64_t inj = fi_injected(qcls[qi]);
            fi_disarm();
            g_total_sweeps++;
            g_total_faults_injected += inj;
            if (st == AREA_OK) {
                if (got.total != want_pr.total || got.nrows != want_pr.nrows) {
                    free(got.rows);
                    failf("man_q_poly", n, (int)qi, "mismatched manifest poly result after fault");
                }
                free(got.rows);
            } else if (got.rows != NULL) {
                free(got.rows);
                failf("man_q_poly", n, (int)qi, "leaked rows on manifest poly fault");
            }
            struct area_poly_result retry;
            if (manifest_poly_query_limits(man, &poly, &preq, NULL, &retry, &why) != AREA_OK ||
                retry.total != want_pr.total || retry.nrows != want_pr.nrows) {
                free(retry.rows);
                failf("man_q_retry", n, (int)qi, "immediate post-fault retry failed");
            }
            free(retry.rows);
            if (inj == 0u)
                break;
        }
    }
    free(want_pr.rows);
    manifest_close(man);
    free(rolled_man);
    free(exact_man);
    free(dst_base_man);
    free(base_man);
    fi_rm_tree_shallow(dir);
}

/* A new thread with no memory for its context: nothing crashes or claims a wrong reason, and it works once memory is back. */
static void *no_context_worker(void *arg)
{
    int *ok = arg, owned = 0, freed_by_us = 0;
    struct tilefile_explain ex;
    fi_arm(FI_ALLOC, 1u, 1, FI_ACT_ENOMEM);
    int none = threadctx_get() == NULL && threadctx_scratch(THREADCTX_COUNTS) == NULL &&
               threadctx_keep(THREADCTX_COUNTS, &freed_by_us, free) == -1 && tilefile_counts_acquire(&owned) == NULL;
    tilefile_clear_error();
    tilefile_record_error("gpt2", "broken", 0u, 0, 0);
    tilefile_explain_inc_ranks(5u);
    tilefile_explain_get(&ex);
    none = none && tilefile_last_error()[0] == '\0' && ex.ranks == 0u;
    g_total_faults_injected += fi_injected(FI_ALLOC);
    fi_disarm();
    /* One failure only: asking for the lost error mustn't make a context, and the next error is kept. */
    fi_arm(FI_ALLOC, 1u, 0, FI_ACT_ENOMEM);
    tilefile_record_error("gpt2", "lost", 0u, 0, 0);
    none = none && tilefile_last_error()[0] == '\0' && threadctx_peek() == NULL;
    g_total_faults_injected += fi_injected(FI_ALLOC);
    fi_disarm();
    tilefile_record_error("gpt2", "kept", 0u, 0, 0);
    none = none && strcmp(tilefile_last_error(), "gpt2: kept") == 0;
    tilefile_clear_error();
    uint64_t *counts = tilefile_counts_acquire(&owned);
    *ok = none && counts != NULL && owned == 0 && threadctx_get() != NULL;
    tilefile_counts_release(counts, owned);
    return NULL;
}

static void test_thread_without_context(void)
{
    pthread_t tid;
    int ok = 0;
    if (pthread_create(&tid, NULL, no_context_worker, &ok) != 0 || pthread_join(tid, NULL) != 0 || !ok)
        failf("threadctx", 1u, 1, "a thread without a context crashed, gave a wrong reason, or didn't recover");
    g_total_sweeps++;
}

/* A read that waits for the disk is told from one that doesn't, once, and its error stays what it was (src/ahead.h). */
static void test_slow_reads_are_noticed(void)
{
    char path[] = "/tmp/gpstiles_fi_ahead_XXXXXX", some[4096];
    const int fd = mkstemp(path);
    memset(some, 7, sizeof some);
    if (fd < 0 || unlink(path) != 0 || write(fd, some, sizeof some) != (ssize_t)sizeof some || threadctx_get() == NULL)
        failf("ahead_setup", 0, 0, "no file or no memory");
    fi_arm(FI_PREAD, 1u, 1, FI_ACT_SLOW);
    if (ahead_pread(fd, some, sizeof some, 0) != (ssize_t)sizeof some || !ahead_due())
        failf("ahead_slow", 1u, 1, "a read of a millisecond isn't a slow one");
    if (ahead_due())
        failf("ahead_slow", 2u, 1, "one slow read counts twice");
    fi_disarm();
    int fast = 0;
    for (int i = 0; i < 200 && !fast; i++) /* even a busy machine reads one of them without a break */
        fast = ahead_pread(fd, some, sizeof some, 0) == (ssize_t)sizeof some && !ahead_due();
    if (!fast)
        failf("ahead_fast", 0, 0, "a read from memory is taken for a slow one");
    fi_arm(FI_PREAD, 1u, 1, FI_ACT_EIO);
    errno = 0;
    if (ahead_pread(fd, some, sizeof some, 0) != -1 || errno != EIO)
        failf("ahead_error", 1u, 1, "the read's error is lost");
    fi_disarm();
    close(fd);
    g_total_sweeps += 2u;
    g_total_faults_injected += 2u;
}

/* ---- 12. The library (step 43): every kind of question, while each allocation and each read fails in turn ---- */

struct lib_answers {
    uint64_t tile[65536], hist[8], points, boxed, starred, total, asked, rows, most, sum, arrow, streamed;
    int64_t time[3];
};

/* The sum of all columns of a scan that is read by two Arrow streams in turn, and its rows. Their errors are errnos: the
 * library's code is guessed. */
static int lib_ask_arrow(gpstiles_dataset *ds, const gpstiles_where *where, uint64_t *sum, uint64_t *rows, gpstiles_error *e)
{
    gpstiles_scan *s[2] = {NULL};
    struct ArrowArrayStream in[2] = {{.release = NULL}, {.release = NULL}};
    struct ArrowSchema schema = {.release = NULL};
    struct ArrowArray batch = {.release = NULL};
    int rc = gpstiles_scan_open(ds, where, &s[0], NULL, e);
    if (rc == 0)
        rc = gpstiles_scan_fork(s[0], &s[1], e);
    for (int i = 0; rc == 0 && i < 2; i++) {
        if ((rc = gpstiles_scan_to_arrow(s[i], 63u, 1000u, &in[i], e)) == 0)
            s[i] = NULL; /* else it is still ours */
    }
    if (rc != 0) {
        for (int i = 0; i < 2; i++) {
            gpstiles_scan_close(s[i]);
            if (in[i].release != NULL)
                in[i].release(&in[i]);
        }
        return rc;
    }
    int at = 0, done[2] = {0};
    rc = in[0].get_schema(&in[0], &schema);
    if ((rc == 0) != (schema.release != NULL))
        failf("lib_arrow", 0, rc, "a schema that wasn't made isn't released, or one that was");
    for (; rc == 0 && done[0] + done[1] < 2; at ^= 1) {
        rc = in[at].get_next(&in[at], &batch);
        if (rc != 0)
            break;
        done[at] = batch.release == NULL;
        if (done[at])
            continue;
        for (int64_t c = 0; c < batch.n_children; c++) {
            const size_t bytes = c != 3 && c != 4 ? 8u : 4u;
            for (int64_t i = 0; i < batch.length; i++) {
                uint64_t v = 0u;
                memcpy(&v, (const char *)batch.children[c]->buffers[1] + bytes * (size_t)i, bytes);
                *sum += v * (uint64_t)(2 * c + 1);
            }
        }
        *rows += (uint64_t)batch.length;
        batch.release(&batch);
    }
    if (rc != 0) {
        const char *why = in[at].get_last_error(&in[at]);
        char first[sizeof e->message];
        if (why == NULL || why[0] == '\0' || batch.release != NULL)
            failf("lib_arrow", 0, rc, "a stream fails without a word, or with a batch");
        if (strstr(why, "damaged") != NULL && rc != EIO)
            failf("lib_arrow", 0, rc, "damage should be EIO");
        snprintf(first, sizeof first, "%s", why);
        for (int k = 0; schema.release != NULL && k < 4; k++) { /* a batch failed: both streams end so, though the fault may be gone */
            struct ArrowArrayStream *again = &in[k % 2];
            batch.release = (void (*)(struct ArrowArray *))abort;
            if (again->get_next(again, &batch) != rc || batch.release != NULL || strcmp(again->get_last_error(again), first) != 0)
                failf("lib_arrow", (uint64_t)k, rc, "a stream goes on after an error, or gives another one");
        }
        memset(e, 0, sizeof *e);
        e->code = rc == ENOMEM ? GPSTILES_ERR_MEMORY : strstr(first, "damaged") != NULL ? GPSTILES_ERR_CORRUPT : GPSTILES_ERR_IO;
        e->system_error = e->code == GPSTILES_ERR_CORRUPT ? 0 : rc;
        snprintf(e->message, sizeof e->message, "%s", first);
        rc = e->code;
    }
    if (schema.release != NULL)
        schema.release(&schema);
    for (int i = 0; i < 2; i++)
        in[i].release(&in[i]);
    return rc;
}

/* Asks everything once. Returns the first error's code, or 0; what the header promises about errors holds, or failf(). */
static int lib_ask(gpstiles_dataset *ds, int verify, struct lib_answers *a, gpstiles_error *e)
{
    /* fi_build_seg() puts its points at -157.5..-157.412, 82.665..82.676, and into the first 600 steps of a slot. */
    static const double corner[] = {-157.49, 82.666, -157.42, 82.668, -157.43, 82.6755, -157.46, 82.671};
    static const double share[] = {0.1, 0.5, 1.0};
    static uint32_t x[700], y[700];
    static int64_t t[700];
    const int64_t anchor = 1700000000, step = 60;
    int64_t edge[9];
    for (int i = 0; i < 8; i++)
        edge[i] = anchor + 80 * i * step + 7 * i;
    edge[8] = anchor + (65536 + 600) * step;
    const gpstiles_where box = {.struct_size = sizeof box,
                                .use = GPSTILES_WHERE_BBOX | GPSTILES_WHERE_TIME,
                                .west = -157.49,
                                .south = 82.667,
                                .east = -157.43,
                                .north = 82.675,
                                .t0 = anchor + 100 * step + 23,
                                .t1 = anchor + (65536 + 300) * step + 35};
    const gpstiles_where star = {.struct_size = sizeof star,
                                 .use = GPSTILES_WHERE_POLYGON | GPSTILES_WHERE_TIME,
                                 .corners = corner,
                                 .corner_count = 4u,
                                 .t0 = box.t0,
                                 .t1 = box.t1};
    const gpstiles_where when = {.struct_size = sizeof when, .use = GPSTILES_WHERE_TIME, .t0 = box.t0, .t1 = box.t1};
    gpstiles_scan *s[2] = {(gpstiles_scan *)&ds, NULL};
    memset(a, 0, sizeof *a);
    memset(e, 0, sizeof *e);
    int rc = verify ? gpstiles_verify(ds, e) : 0;
    if (rc == 0)
        rc = gpstiles_count(ds, NULL, &a->points, e);
    if (rc == 0)
        rc = gpstiles_count(ds, &box, &a->boxed, e);
    if (rc == 0)
        rc = gpstiles_count(ds, &star, &a->starred, e);
    if (rc == 0 && (rc = gpstiles_time_histogram(ds, &star, edge, 9u, a->hist, e)) != 0 && a->hist[0] + a->hist[1] != 0u)
        failf("lib", 0, 0, "half a histogram was written");
    if (rc == 0 && (rc = gpstiles_time_quantiles(ds, &box, share, 3u, a->time, &a->asked, e)) != 0 &&
        a->time[0] + (int64_t)a->asked != 0)
        failf("lib", 0, 0, "half of the quantiles were written");
    if (rc == 0 && (rc = gpstiles_tile_counts(ds, 1u, 0u, 0u, &when, a->tile, &a->total, e)) != 0) {
        for (int i = 0; i < 65536; i++) {
            if (a->tile[i] != 0u)
                failf("lib", 0, 0, "half a tile was written");
        }
    }
    if (rc == 0) {
        rc = gpstiles_scan_open(ds, &star, &s[0], &a->most, e);
        if (rc != 0 && s[0] != NULL)
            failf("lib", 0, 0, "a scan that wasn't opened isn't NULL");
        if (rc == 0 && gpstiles_scan_fork(s[0], &s[1], e) != 0)
            rc = e->code;
        int done[2] = {0};
        for (int i = 0; rc == 0 && done[0] + done[1] < 2; i ^= 1) {
            gpstiles_batch b = {.struct_size = sizeof b, .capacity = 700u, .x = x, .y = y, .time = t};
            const int got = gpstiles_scan_next(s[i], &b, e);
            done[i] |= got == GPSTILES_DONE;
            for (uint32_t k = 0u; got == 0 && k < b.rows; k++)
                a->sum += (uint64_t)x[k] * 3u + (uint64_t)y[k] * 5u + (uint64_t)t[k] * 7u;
            a->rows += got == 0 ? b.rows : 0u;
            if (got < 0) {
                gpstiles_error other;
                rc = got;
                if (gpstiles_scan_next(s[i ^ 1], &b, &other) != rc || strcmp(other.message, e->message) != 0)
                    failf("lib", 0, 0, "the other handle of a broken scan doesn't give the same error");
            }
        }
        gpstiles_scan_close(s[0]);
        gpstiles_scan_close(s[1]);
    }
    if (rc == 0)
        rc = lib_ask_arrow(ds, &box, &a->arrow, &a->streamed, e);
    if (rc != 0 && (e->code != rc || e->message[0] == '\0'))
        failf("lib", 0, rc, "an error without its code or its text");
    if (threadctx_peek() != NULL)
        failf("lib", 0, 0, "the library left its context in the thread");
    return rc;
}

static int lib_open(const char *path, gpstiles_dataset **ds, gpstiles_error *e)
{
    *ds = (gpstiles_dataset *)ds;
    memset(e, 0, sizeof *e);
    const int rc = gpstiles_open(path, NULL, ds, e);
    if ((rc != 0) != (*ds == NULL) || e->code != rc || threadctx_peek() != NULL)
        failf("lib", 0, rc, "a dataset that wasn't opened isn't NULL, or an error without its code");
    return rc;
}

/* Changes a file while it is read. */
struct meddler {
    const char *path;
    char moved[96];
    uint64_t at; /* the read during which it does, or 0 for every one */
    off_t flip;  /* the byte that changes, or -1: only the name changes, and changes back */
};

static void fi_flip(const char *path, off_t at)
{
    struct stat st;
    unsigned char b = 0u;
    const int fd = open(path, O_RDWR);
    if (fd < 0 || fstat(fd, &st) != 0 || pread(fd, &b, 1u, at) != 1)
        failf("lib_change", 0, 0, "can't read the file");
    b ^= 0x10u;
    if (pwrite(fd, &b, 1u, at) != 1 || close(fd) != 0)
        failf("lib_change", 0, 0, "can't write into the file");
#ifdef __APPLE__
    const struct timespec times[2] = {st.st_atimespec, st.st_mtimespec};
#else
    const struct timespec times[2] = {st.st_atim, st.st_mtim};
#endif
    if (utimensat(AT_FDCWD, path, times, 0) != 0) /* nobody can tell by its date */
        failf("lib_change", 0, 0, "can't set the file's time");
}

static void meddle(uint64_t call, void *arg)
{
    struct meddler *m = arg;
    if (m->at != 0u && call != m->at)
        return;
    if (m->flip >= 0)
        fi_flip(m->path, m->flip);
    else if (rename(m->path, m->moved) != 0 || rename(m->moved, m->path) != 0)
        failf("lib_change", call, 0, "can't rename the file");
}

/* One byte of a file changes during gpstiles_verify(), whichever of its reads that is, and the file's date is put back: verify
 * must not call it sound. A file that is only renamed is; one that never comes to rest is refused. */
static void sweep_verify_while_a_file_changes(const char *opened, const char *changed)
{
    struct stat st;
    gpstiles_dataset *ds;
    gpstiles_error e;
    if (lib_open(opened, &ds, &e) != 0 || stat(changed, &st) != 0)
        failf("lib_change", 0, 0, e.message);
    struct meddler m = {.path = changed};
    snprintf(m.moved, sizeof m.moved, "%s.moved", changed);
    fi_reset_all();
    if (gpstiles_verify(ds, &e) != 0)
        failf("lib_change", 0, 0, e.message);
    const uint64_t reads = fi_calls(FI_PREAD);
    const off_t flips[] = {-1, 600 < st.st_size ? 600 : 100, st.st_size / 2, st.st_size - 5};
    for (size_t f = 0u; f < sizeof flips / sizeof flips[0]; f++) {
        m.flip = flips[f];
        for (m.at = 1u; m.at <= reads; m.at++) {
            fi_reset_all();
            fi_set_pread_hook(meddle, &m);
            const int rc = gpstiles_verify(ds, &e);
            fi_disarm();
            if (m.flip >= 0)
                fi_flip(changed, m.flip);
            g_total_sweeps++;
            g_total_faults_injected++;
            if (m.flip < 0 ? rc != 0 : rc != GPSTILES_ERR_CORRUPT)
                failf("lib_change", m.at, (int)f, rc != 0 ? e.message : "a file with a wrong byte is called sound");
        }
        if (gpstiles_verify(ds, &e) != 0)
            failf("lib_change", 0, (int)f, "the file is as it was, and refused");
    }
    m = (struct meddler){.path = changed, .flip = -1, .at = 0u};
    snprintf(m.moved, sizeof m.moved, "%s.moved", changed);
    fi_reset_all();
    fi_set_pread_hook(meddle, &m);
    const int rc = gpstiles_verify(ds, &e);
    const uint64_t took = fi_calls(FI_PREAD);
    fi_disarm();
    if (rc != GPSTILES_ERR_CORRUPT || took > 4u * reads + 8u)
        failf("lib_change", took, rc, "a file that is renamed all the time isn't refused, or late");
    gpstiles_close(ds);
}

/* While one handle waits for its first rows, another one gives all others and is done. Then the first one's read fails: the rows
 * of the second one are a part of the answer, and only the first one's error says so. */
struct late_reader {
    gpstiles_scan *other;
    uint64_t rows, calls;
    int rc;
};

static void read_all_others(uint64_t call, void *arg)
{
    struct late_reader *l = arg;
    (void)call;
    if (l->calls++ != 0u)
        return; /* its own reads come here, too */
    static uint32_t x[700];
    gpstiles_batch b = {.struct_size = sizeof b, .capacity = 700u, .x = x};
    while ((l->rc = gpstiles_scan_next(l->other, &b, NULL)) == GPSTILES_OK)
        l->rows += b.rows;
}

static void lib_scan_fails_in_the_first_batch(const char *path, uint64_t points)
{
    static uint32_t x[700];
    gpstiles_dataset *ds;
    gpstiles_error e, again;
    gpstiles_scan *a = NULL, *b = NULL;
    if (lib_open(path, &ds, &e) != 0 || gpstiles_scan_open(ds, NULL, &a, NULL, &e) != 0 || gpstiles_scan_fork(a, &b, &e) != 0)
        failf("lib_first_batch", 0, 0, e.message);
    struct late_reader late = {.other = b};
    gpstiles_batch batch = {.struct_size = sizeof batch, .capacity = 700u, .x = x};
    fi_reset_all();
    fi_arm(FI_PREAD, 1u, 0, FI_ACT_EIO); /* the first read is a's; the others are b's */
    fi_set_pread_hook(read_all_others, &late);
    const int rc = gpstiles_scan_next(a, &batch, &e);
    fi_disarm();
    if (late.rc != GPSTILES_DONE || late.rows == 0u || late.rows >= points)
        failf("lib_first_batch", late.rows, late.rc, "the other handle should give a part of the rows, and be done");
    if (rc != GPSTILES_ERR_IO || e.system_error != EIO || gpstiles_scan_next(a, &batch, &again) != rc || strcmp(again.message, e.message) != 0 ||
        gpstiles_scan_next(b, &batch, &again) != rc || strcmp(again.message, e.message) != 0)
        failf("lib_first_batch", 1u, rc, "the error of the first handle isn't the scan's");
    gpstiles_scan_close(a);
    gpstiles_scan_close(b);
    gpstiles_close(ds);
}

/* The next batch of a stream of all columns, up to 16,777,216 rows. If there is one, its values are those of `want`, by row. */
struct lib_rows {
    double lon[5400], lat[5400];
    int64_t time[5400];
    uint32_t x[5400], y[5400];
};

static uint32_t lib_next_batch(struct ArrowArrayStream *in, const struct lib_rows *want)
{
    struct ArrowArray a;
    const int rc = in->get_next(in, &a);
    if (rc != 0)
        failf("lib_memory", 0, rc, in->get_last_error(in));
    if (a.release == NULL)
        return 0u;
    const uint64_t *row = a.children[5]->buffers[1];
    const uint32_t n = (uint32_t)a.length;
    for (uint32_t i = 0u; i < n; i++) {
        const uint64_t r = row[i];
        if (r >= 5400u || ((const double *)a.children[0]->buffers[1])[i] != want->lon[r] ||
            ((const double *)a.children[1]->buffers[1])[i] != want->lat[r] ||
            ((const int64_t *)a.children[2]->buffers[1])[i] != want->time[r] ||
            ((const uint32_t *)a.children[3]->buffers[1])[i] != want->x[r] ||
            ((const uint32_t *)a.children[4]->buffers[1])[i] != want->y[r])
            failf("lib_memory", i, (int)r, "a batch has the values of another row");
    }
    a.release(&a);
    return n;
}

/* A stream asks for memory for the rows that can be left, and for none when there are none: a program with 16 million rows a batch
 * and 8 streams isn't to need gigabytes for a small answer, nor to lose the answer when a stream that is over can't have them. */
static void lib_streams_ask_for_little(const char *dir)
{
    char seg[2][96], man[96], err[256] = "";
    snprintf(seg[0], sizeof seg[0], "%s/few.gpt2", dir);
    snprintf(seg[1], sizeof seg[1], "%s/many.gpt2", dir);
    snprintf(man, sizeof man, "%s/few_many.gpsm", dir);
    const char *const add[] = {seg[0], seg[1]};
    struct manifest_commit_info ci;
    const int64_t anchor = 1700000000;
    if (fi_build_slot_seg(seg[0], anchor, 60u, anchor, 900u) != 0 || fi_build_seg(seg[1], anchor, 60u, 1, anchor + 60 * 65536, 4500u) != 0 ||
        manifest_cmd_add(man, add, 2u, &ci, err, sizeof err) != 0)
        failf("lib_memory", 0, 0, "can't build the segments");
    threadctx_end();
    gpstiles_dataset *ds;
    gpstiles_error e;
    if (lib_open(man, &ds, &e) != 0)
        failf("lib_memory", 0, 0, e.message);
    struct lib_rows *want = malloc(sizeof *want);
    gpstiles_scan *s[2] = {NULL};
    if (want == NULL || gpstiles_scan_open(ds, NULL, &s[0], NULL, &e) != 0)
        failf("lib_memory", 0, 0, "no scan");
    uint32_t n = 0u;
    for (gpstiles_batch b = {.struct_size = sizeof b}; b.capacity = 5400u - n, n < 5400u; n += b.rows) {
        b.lon = want->lon + n, b.lat = want->lat + n, b.time = want->time + n, b.x = want->x + n, b.y = want->y + n;
        if (gpstiles_scan_next(s[0], &b, &e) != GPSTILES_OK || b.first_row != n)
            failf("lib_memory", n, 0, "one handle doesn't give the rows in order");
    }
    gpstiles_scan_close(s[0]);
    gpstiles_close(ds);

    /* 0: one stream after the other. 1: while the first one waits for its first rows, the other handle takes most of them. 2: and then
     * there is no memory for a batch of the right size, so the rows stay in the big one. */
    uint64_t asked = 0u;
    for (int race = 0; race < 3; race++) {
        struct ArrowArrayStream in[2];
        fi_reset_all();
        if (lib_open(man, &ds, &e) != 0 || gpstiles_scan_open(ds, NULL, &s[0], NULL, &e) != 0 || gpstiles_scan_fork(s[0], &s[1], &e) != 0 ||
            gpstiles_scan_to_arrow(s[0], 63u, 1u << 24, &in[0], &e) != 0)
            failf("lib_memory", 0, race, "no stream");
        struct late_reader late = {.other = s[1]};
        fi_reset_all();
        if (race == 2)
            fi_arm(FI_ALLOC, asked, 0, FI_ACT_ENOMEM);
        if (race)
            fi_set_pread_hook(read_all_others, &late);
        n = lib_next_batch(&in[0], want);
        asked = fi_calls(FI_ALLOC);
        if (fi_injected(FI_ALLOC) != (race == 2 ? 1u : 0u))
            failf("lib_memory", asked, race, "the last request for memory didn't fail");
        /* 40 bytes a row, or what else a scan needs: the times of a piece, 2 bytes for each of its 262,144 rows */
        if (n != (race ? 900u : 5400u) || late.rows != (race ? 4500u : 0u) || fi_most_bytes() > 524288u)
            failf("lib_memory", n, race, "wrong rows, or too much memory for them");
        if (gpstiles_scan_to_arrow(s[1], 63u, 1u << 24, &in[1], &e) != 0)
            failf("lib_memory", 1u, race, "no second stream");
        fi_reset_all();
        fi_arm(FI_ALLOC, 1u, 1, FI_ACT_ENOMEM);
        for (int i = 0; i < 4; i++) {
            if (lib_next_batch(&in[i % 2], want) != 0u || fi_calls(FI_ALLOC) != 0u)
                failf("lib_memory", (uint64_t)i, race, "a stream needs memory to say that it is over");
        }
        fi_disarm();
        in[0].release(&in[0]);
        in[1].release(&in[1]);
        gpstiles_close(ds); /* the next time nothing is in the cache */
    }
    fi_reset_all();
    free(want);
}

static void sweep_library(void)
{
    char dir[] = "/tmp/gpstiles_fi_lib_XXXXXX";
    if (mkdtemp(dir) == NULL)
        failf("lib_setup", 0, 0, "mkdtemp failed");
    const int64_t anchor = 1700000000, step = 60, slot = step * 65536;
    char seg[3][96], man[96], err[256] = "";
    snprintf(seg[0], sizeof seg[0], "%s/a.gpt2", dir);
    snprintf(seg[1], sizeof seg[1], "%s/b.gpt2", dir);
    snprintf(seg[2], sizeof seg[2], "%s/seconds.gpt2", dir);
    snprintf(man, sizeof man, "%s/m.gpsm", dir);
    const char *const add[] = {seg[0], seg[1]};
    struct manifest_commit_info ci;
    const struct manifest_merge_opts opts = {.mem_bytes = 1u << 20};
    if (fi_build_slot_seg(seg[0], anchor, (uint32_t)step, anchor, 4500u) != 0 ||
        fi_build_seg(seg[1], anchor, (uint32_t)step, 1, anchor + slot, 900u) != 0 ||
        fi_build_steps(seg[2], anchor, (uint32_t)step, 0, anchor, 4500u, 600u, 1 + SECONDS) != 0 ||
        manifest_cmd_add(man, add, 2u, &ci, err, sizeof err) != 0 || manifest_cmd_rollup(man, &opts, &ci, err, sizeof err) != 0)
        failf("lib_setup", 0, 0, err[0] != '\0' ? err : "can't build the segments");
    threadctx_end(); /* what building left in this thread */
    const char *const path[] = {seg[0], man, seg[2]};
    static const char *const LABEL[] = {"lib_gpt2", "lib_gpsm", "lib_seconds"};
    struct lib_answers *want = malloc(sizeof *want), *got = malloc(sizeof *got);
    if (want == NULL || got == NULL)
        failf("lib_setup", 0, 0, "out of memory");
    const struct {
        enum fi_class cls;
        enum fi_action act;
        int sticky, code; /* the error it must be, or 0: none, the library copes */
        int system_error;
    } mode[] = {{FI_ALLOC, FI_ACT_ENOMEM, 0, GPSTILES_ERR_MEMORY, ENOMEM}, {FI_ALLOC, FI_ACT_ENOMEM, 1, GPSTILES_ERR_MEMORY, ENOMEM},
                {FI_PREAD, FI_ACT_EIO, 0, GPSTILES_ERR_IO, EIO},           {FI_PREAD, FI_ACT_ESTALE, 1, GPSTILES_ERR_IO, ESTALE},
                {FI_PREAD, FI_ACT_EOF, 1, GPSTILES_ERR_CORRUPT, 0},        {FI_PREAD, FI_ACT_SHORT, 0, 0, 0},
                {FI_PREAD, FI_ACT_EINTR, 0, 0, 0},                         {FI_STAT, FI_ACT_ESTALE, 0, GPSTILES_ERR_IO, ESTALE}};
    for (int p = 0; p < 3; p++) {
        gpstiles_dataset *ds;
        gpstiles_error e;
        fi_reset_all();
        if (lib_open(path[p], &ds, &e) != 0 || lib_ask(ds, 1, want, &e) != 0)
            failf("lib_setup", 0, p, e.message);
        gpstiles_close(ds);
        if (want->points != (p == 1 ? 5400u : 4500u) || want->boxed == 0u || want->starred == 0u ||
            want->rows != want->starred || want->asked != want->boxed || want->most != want->rows || want->streamed != want->boxed ||
            want->arrow == 0u)
            failf("lib_setup", 0, p, "the questions find nothing, or contradict each other");
        const int fds = fi_open_fds();
        for (size_t m = 0u; m < sizeof mode / sizeof mode[0]; m++) {
            for (uint64_t n = 1u;; n++) {
                fi_reset_all();
                fi_arm(mode[m].cls, n, mode[m].sticky, mode[m].act);
                int rc = lib_open(path[p], &ds, &e);
                if (rc == 0)
                    rc = lib_ask(ds, 1, got, &e);
                const uint64_t inj = fi_injected(mode[m].cls);
                fi_disarm();
                g_total_sweeps++;
                g_total_faults_injected += inj;
                const int fine = rc == 0 && memcmp(want, got, sizeof *got) == 0;
                /* Memory that can't be had may be done without. A read that ends early can be a file cut short or a disk's fault. */
                if (inj == 0u           ? !fine
                    : mode[m].code == 0 ? !fine
                                        : !(rc == mode[m].code || (fine && mode[m].cls == FI_ALLOC) ||
                                            (mode[m].act == FI_ACT_EOF && rc == GPSTILES_ERR_IO)))
                    failf(LABEL[p], n, (int)m,
                          rc != 0 ? e.message
                          : fine  ? "a failure without an error"
                                  : "a wrong answer");
                if (rc != 0 && mode[m].act != FI_ACT_EOF && e.system_error != mode[m].system_error)
                    failf("lib_errno", n, e.system_error, e.message);
                if (rc != 0 && ds != NULL && (lib_ask(ds, 1, got, &e) != 0 || memcmp(want, got, sizeof *got) != 0))
                    failf("lib_again", n, (int)m, "the same dataset doesn't answer once the fault is gone");
                gpstiles_close(ds);
                if (fi_open_fds() != fds)
                    failf("lib_fds", n, (int)m, "a file is still open");
                if (inj == 0u)
                    break;
            }
        }
    }
    lib_scan_fails_in_the_first_batch(man, 5400u); /* its two segments are two pieces of the scan */
    lib_streams_ask_for_little(dir);
    /* The manifest has copies of its segments. */
    struct manifest *m = NULL;
    char copy[96] = "";
    if (manifest_open(man, NULL, &m, err, sizeof err) != 0)
        failf("lib_change", 0, 0, err);
    snprintf(copy, sizeof copy, "%s/%.60s", dir, m->segs[1].filename);
    manifest_close(m);
    threadctx_end();
    sweep_verify_while_a_file_changes(seg[0], seg[0]);
    sweep_verify_while_a_file_changes(man, copy);
    sweep_verify_while_a_file_changes(man, man);
    free(got);
    free(want);
    fi_rm_tree_shallow(dir);
}

/* A point of the files that fi_build_steps() makes with steps of 60 seconds. */
struct one_point {
    uint64_t code;
    uint32_t bucket, second;
};

static int by_place(const void *a, const void *b)
{
    const uint64_t x = ((const struct one_point *)a)->code, y = ((const struct one_point *)b)->code;
    return x < y ? -1 : x > y;
}

/* The points of such a file as they lie in it. */
static struct one_point *points_of(size_t n, uint32_t steps)
{
    struct one_point *p = malloc(n * sizeof *p);
    if (p == NULL)
        failf("points_of", 0, 0, "no memory");
    for (size_t i = 0u; i < n; i++)
        p[i] = (struct one_point){geo_code(UINT32_C(0x10000000) + (uint32_t)((i * 7919u) & 0x000FFFFFu), UINT32_C(0x10000000) + (uint32_t)((i * 6271u) & 0x000FFFFFu)),
                                  (uint32_t)(i % steps), (uint32_t)(i * 7u % 60u)};
    qsort(p, n, sizeof *p, by_place);
    return p;
}

/* 40,000 points in each of two minutes: a run of a minute's seconds is read in parts of LONGEST_RUN points, here 100. The files that the program is made for
 * would need more than two billion points in one time step for that. */
static void long_runs(void)
{
    enum { POINTS = 80000, FROM = 13, END = 44 };
    char dir[] = "/tmp/gpstiles_fi_runs_XXXXXX", path[96];
    struct tilefile tf;
    if (mkdtemp(dir) == NULL)
        failf("long_runs", 0, 0, "no folder");
    snprintf(path, sizeof path, "%s/a.gpt2", dir);
    if (fi_build_steps(path, 1700000000, 60u, 0, 1700000000, POINTS, 2u, 1 + SECONDS) != 0 || tilefile_open(path, &tf) != TILEFILE_OK)
        failf("long_runs", 0, 0, "can't build the file");
    struct one_point *const p = points_of(POINTS, 2u);
    const struct wm_time_filter in = {.active = 1, .hi = 1u, .from = FROM, .end = END};
    const struct wm_interval iv[2] = {{0u, 30001u}, {30002u, POINTS}};
    uint64_t want[2] = {0u, 0u}, second[60] = {0u}, got[2], each[60] = {0u}, total = 0u;
    for (size_t k = 0u; k < 2u; k++) {
        for (uint64_t i = iv[k].a; i < iv[k].b; i++) {
            want[k] += p[i].bucket == 0u ? p[i].second >= FROM : p[i].second < END;
            second[p[i].second] += p[i].bucket == 1u;
        }
    }
    for (int k = 1; k <= 2; k++) { /* a new cursor has no room from an earlier question */
        struct wm_cursor *c = wm_cursor_new(tilefile_wm(&tf));
        if (c == NULL || wm_window_count_many(c, iv, (size_t)k, &in, got) != 0 || memcmp(got, want, (size_t)k * sizeof *got) != 0)
            failf("long_runs", 0, 0, "wrong counts of a window that cuts both steps");
        wm_cursor_free(c);
        c = wm_cursor_new(tilefile_wm(&tf));
        if (c == NULL || wm_window_count_total(c, iv, (size_t)k, &in, &total) != 0 || total != want[0] + (k > 1 ? want[1] : 0u))
            failf("long_runs", 0, 0, "a wrong count of both intervals");
        wm_cursor_free(c);
    }
    struct wm_cursor *c = wm_cursor_new(tilefile_wm(&tf));
    if (c == NULL || wm_seconds_count(c, iv, 2u, 1u, each) != 0 || memcmp(each, second, sizeof each) != 0)
        failf("long_runs", 0, 0, "wrong counts of a step's seconds");
    wm_cursor_free(c);
    g_total_sweeps += 5u;
    tilefile_close(&tf);
    free(p);
    fi_rm_tree_shallow(dir);
}

/* Many questions about the times of many short intervals. wm_order_many() answers those about ranks by looking at every point,
 * and those about buckets, or moments within them, in two walks: they need tables and reads that the small files above don't make it ask for. */
static void sweep_order_many(void)
{
    enum { POINTS = 80000, STEPS = 600, PIECES = POINTS / 4, ASK = 100 };
    char dir[] = "/tmp/gpstiles_fi_order_XXXXXX", path[96];
    struct tilefile tf;
    struct wm_interval *iv = malloc(PIECES * sizeof *iv);
    if (iv == NULL || mkdtemp(dir) == NULL)
        failf("order_setup", 0, 0, "no memory or folder");
    snprintf(path, sizeof path, "%s/a.gpt2", dir);
    if (fi_build_steps(path, 1700000000, 60u, 0, 1700000000, POINTS, STEPS, 1 + SECONDS) != 0 || tilefile_open(path, &tf) != TILEFILE_OK)
        failf("order_setup", 0, 0, "can't build the file");
    struct one_point *const p = points_of(POINTS, STEPS);
    static uint64_t earlier[STEPS * 60 + 1]; /* than each second: how many points in the intervals */
    for (uint64_t i = 0u; i < PIECES; i++) { /* half of them end where the next one begins */
        iv[i] = (struct wm_interval){4u * i, 4u * i + 3u + i % 2u};
        for (uint64_t k = iv[i].a; k < iv[i].b; k++)
            earlier[p[k].bucket * 60u + p[k].second + 1u]++;
    }
    for (size_t i = 0u; i < STEPS * 60u; i++)
        earlier[i + 1u] += earlier[i];
    free(p);
    struct wm_order want[3][ASK], got[ASK];
    for (uint32_t i = 0u; i < ASK; i++) {
        uint32_t bucket = 0u;
        while (earlier[(bucket + 1u) * 60u] <= 600u * i)
            bucket++;
        want[0][i] = (struct wm_order){.rank = earlier[6u * i * 60u], .bucket = 6u * i};
        want[1][i] = (struct wm_order){.rank = 600u * i, .bucket = bucket};
        want[2][i] = (struct wm_order){.rank = earlier[6u * i * 60u + 1u + i % 59u], .bucket = 6u * i, .second = 1u + i % 59u};
    }
    const struct {
        enum fi_class cls;
        enum fi_action act;
        enum wm_err err; /* WM_OK: the reader copes */
    } mode[] = {{FI_ALLOC, FI_ACT_ENOMEM, WM_E_NOMEM}, {FI_PREAD, FI_ACT_EIO, WM_E_IO}, {FI_PREAD, FI_ACT_SHORT, WM_OK}};
    for (int what = 0; what < 3; what++) { /* buckets, ranks, moments */
        const int by_rank = what == 1;
        for (size_t m = 0u; m < sizeof mode / sizeof mode[0]; m++) {
            for (uint64_t n = 0u;; n++) { /* 0: nothing fails */
                for (uint32_t i = 0u; i < ASK; i++)
                    got[i] = (struct wm_order){.rank = by_rank ? 600u * i : 0u, .bucket = by_rank ? 0u : 6u * i, .second = what == 2 ? 1u + i % 59u : 0u};
                fi_reset_all();
                if (n > 0u)
                    fi_arm(mode[m].cls, n, 0, mode[m].act);
                struct wm_cursor *c = wm_cursor_new(tilefile_wm(&tf));
                struct wm_work_budget left = {.wm_positions_left = UINT64_MAX, .payload_bytes_left = UINT64_MAX};
                wm_cursor_set_budget(c, &left);
                const int rc = c != NULL ? wm_order_many(c, iv, PIECES, got, ASK, by_rank) : -1;
                const enum wm_err e = c != NULL ? wm_cursor_error(c) : WM_E_NOMEM;
                const uint64_t inj = fi_injected(mode[m].cls);
                fi_disarm();
                wm_cursor_free(c);
                g_total_sweeps++;
                g_total_faults_injected += inj;
                if (n == 0u && m == 0u) {
                    if (by_rank && UINT64_MAX - left.wm_positions_left != POINTS / 8u * 7u * (uint64_t)wm_get_params(tilefile_wm(&tf))->wm_bits)
                        failf("order_setup", 0, by_rank, "that wasn't answered by looking at every point");
                }
                const int fine = rc == 0 && memcmp(want[what], got, sizeof got) == 0;
                if (inj == 0u || mode[m].err == WM_OK ? !fine : rc != -1 || e != mode[m].err)
                    failf("order_many", n, (int)m, rc == 0 ? "a wrong answer, or a failure without an error" : "a wrong error");
                if (n > 0u && inj == 0u)
                    break;
            }
        }
    }
    /* Times come round every 600 points, so each of the 100 questions has the same share of the points before it. */
    if (want[0][99].rank < POINTS / 4u * 3u || want[0][99].rank > POINTS || want[1][99].bucket < 500u || want[2][50].rank <= want[0][50].rank)
        failf("order_setup", 0, 0, "the questions find too little");
    tilefile_close(&tf);
    free(iv);
    fi_rm_tree_shallow(dir);
}

/* The writer of the time index by itself, with more lines in a level than it keeps before it writes (WM_STAGE_SIZE is one chunk here). Whatever fails: the index is right,
 * or it says so; it closes the files it has opened, and leaves the caller's as it was. A bit that changes on the way through a file is noticed. */
static void sweep_index_writer(void)
{
    enum { POINTS = 60000, BITS = 3, WAYS = 6 };
    static unsigned char buckets[2 * POINTS];
    static const enum fi_class classes[WAYS] = {FI_ALLOC, FI_WRITE, FI_WRITE, FI_TMPFILE, FI_PREAD, FI_WRITE};
    static const enum fi_action acts[WAYS] = {FI_ACT_ENOMEM, FI_ACT_ENOSPC, FI_ACT_ONCE, FI_ACT_ENOSPC, FI_ACT_EIO, FI_ACT_FLIP};
    uint64_t sum = 0u, state = 49u;
    for (size_t i = 0u; i < POINTS; i++) {
        state = state * UINT64_C(6364136223846793005) + 1442695040888963407u;
        buckets[2u * i] = (unsigned char)(state >> 61);
        sum += buckets[2u * i];
    }
    const struct wm_params params = {.t_max = 7, .t_step = 1u, .wm_bits = BITS, .max_bucket = 7u};
    const struct wm_tmp_factory tmp = {.open = counted_open_tmp};
    unsigned char *right = NULL;
    size_t right_size = 0u;
    uint64_t noticed = 0u;
    for (unsigned way = 0u; way < 2u * WAYS; way++) {
        const char *const what = way < WAYS ? "index_writer_in_memory" : "index_writer_with_files";
        const enum fi_class class = classes[way % WAYS];
        for (uint64_t n = 0u;; n++) { /* first without a fault */
            FILE *const in = tmpfile(), *const out = tmpfile();
            if (in == NULL || out == NULL || fwrite(buckets, 1u, sizeof buckets, in) != sizeof buckets)
                failf(what, n, 0, "host tmpfile failed");
            const int files = fi_open_fds();
            uint64_t size = 0u;
            uint32_t crc = 0u;
            fi_reset_all();
            if (n > 0u)
                fi_arm(class, n, 0, acts[way % WAYS]);
            const enum build_status st = wm_write_section(out, in, POINTS, &params, &tmp, way < WAYS ? 1u << 20 : 0u, &sum, &size, &crc);
            const uint64_t injected = fi_injected(class);
            fi_disarm();
            g_total_sweeps++;
            g_total_faults_injected += injected;
            if (fi_open_fds() != files)
                failf(what, n, 0, "a temporary file is still open");
            size_t got_size = 0u, in_size = 0u, differ = 0u;
            unsigned char *const left = read_stream_all(in, &in_size), *const got = read_stream_all(out, &got_size);
            if (left == NULL || in_size != sizeof buckets || memcmp(left, buckets, sizeof buckets) != 0)
                failf(what, n, 0, "the caller's file has changed");
            if (st != BUILD_OK) {
                if (injected == 0u || (st == BUILD_NO_MEMORY) != (class == FI_ALLOC) || (st != BUILD_TEMP_ERROR && st != BUILD_WRITE_ERROR && st != BUILD_NO_MEMORY))
                    failf(what, n, 0, "another error than what failed");
                noticed += acts[way % WAYS] == FI_ACT_FLIP;
            } else if (right == NULL) {
                right = got;
                right_size = got_size;
            } else {
                for (size_t i = 0u; got != NULL && i < got_size && i < right_size; i++)
                    differ += got[i] != right[i];
                /* A bit that has changed in the index itself is for its checksums. */
                if (got == NULL || got_size != right_size || size != right_size || differ > (acts[way % WAYS] == FI_ACT_FLIP))
                    failf(what, n, 0, "a wrong index");
            }
            free(left);
            if (got != right)
                free(got);
            fclose(in);
            fclose(out);
            if (n > 0u && injected == 0u) {
                if (n < (class == FI_TMPFILE && way < WAYS ? 1u : 2u))
                    failf(what, n, 0, "nothing was there that could fail");
                break;
            }
        }
    }
    if (noticed < 100u)
        failf("index_writer_with_files", 0, 0, "too few changed bits were noticed");
    free(right);
}

static const char *fi_any_id(uint32_t z)
{
    static char id[16];
    snprintf(id, sizeof id, "%" PRIu32, z);
    return id;
}

/* `zones` zones with `polygons` triangles together over the points, and one ring with `corners` corners more in the first. */
static unsigned char *fi_many_zones(uint32_t zones, uint32_t polygons, uint32_t side, uint32_t corners, size_t *size)
{
    enum { AT = 0x10000000 };
    const size_t n = 3u * (size_t)polygons + corners;
    struct corner *c = calloc(n + 1u, sizeof *c);
    unsigned char *file = calloc(64u + 16u * (size_t)zones + 12u * n, 1u);
    if (c == NULL || file == NULL)
        failf("zones_memory", 0, 0, "out of memory");
    for (uint32_t i = 0u; i < corners; i++) { /* a zigzag beside the points, or four corners: the whole world */
        c[i] = (struct corner){0u, 0u, 0u, AT + (1u + i % 2u) * 0x100000u, AT + 0x60000u + (i * 7919u) % 0x40000u};
        if (corners == 4u)
            c[i] = (struct corner){0u, 0u, 0u, i % 3u != 0u ? UINT32_MAX : 0u, i > 1u ? UINT32_MAX : 0u};
    }
    for (uint32_t i = 0u; i < polygons; i++) {
        const uint32_t each = (polygons + zones - 1u) / zones, zone = i / each, here = i % each + (zone == 0u && corners > 0u);
        const uint32_t x = AT + (i * 6271u) % 0xC0000u, y = AT + (i * 7919u) % 0xC0000u;
        for (uint32_t k = 0u; k < 3u; k++)
            c[corners + 3u * i + k] = (struct corner){zone, here, 0u, x + (k == 1u ? side : 0u), y + (k == 2u ? side : 0u)};
    }
    *size = zone_bytes(c, n, zones, fi_any_id, fi_zone_name, file);
    free(c);
    return file;
}

/* catches: `gpstiles zones --mem` that takes more than it was given, for many polygons, long borders, many numbers or many points at once, or that says
 * a size with which it refuses again (step 48) */
static void test_zones_keep_to_their_memory(void)
{
    static const struct {
        const char *what;
        uint32_t zones, polygons, side, corners, points, steps;
        unsigned least; /* it must need so many MB, or the case shows nothing */
    } cases[] = {{"polygons", 3u, 150000u, 0x30000u, 0u, 20000u, 600u, 80u},
                 {"borders", 1u, 1u, 0x30000u, 1100000u, 20000u, 600u, 35u},
                 {"numbers", 4096u, 4096u, 0x30000u, 0u, 20000u, 5000u, 180u},
                 /* Points of one place at any time, in a few pieces: each of them is soon alone, and that takes the most room. */
                 {"points", 24u, 24u, 0x4000u, 4u, 1600000u, 65536u, 25u}};
    char path[] = "/tmp/gpstiles_fi_zonesmem_XXXXXX", err[256] = "";
    unsigned read_large = 0u;
    const int fd = mkstemp(path);
    if (fd < 0 || close(fd) != 0)
        failf("zones_memory", 0, 0, "no file");
    for (size_t k = 0u; k < sizeof cases / sizeof cases[0]; k++) {
        struct tilefile tf;
        if (fi_build_steps(path, 1700000000, 60u, 0, 1700000000, cases[k].points, cases[k].steps, 0) != 0 || tilefile_open(path, &tf) != TILEFILE_OK)
            failf("zones_memory", k, 0, "can't build the file");
        const struct zones_file file = {.name = "a.gpt2", .fp1 = 1u, .fp2 = 2u, .tf = &tf};
        size_t size;
        unsigned char *bytes = fi_many_zones(cases[k].zones, cases[k].polygons, cases[k].side, cases[k].corners, &size);
        /* Reading alone: refused with a MiB less than it takes, and not with a MiB more. */
        const char *read_why = "";
        fi_reset_all();
        fi_watch_memory();
        zones_free(zones_read(bytes, size, UINT64_MAX, &read_why));
        const size_t takes = size + fi_most_held(), mib = (size_t)1 << 20;
        struct zones *enough = zones_read(bytes, size, takes + mib, &read_why);
        if (enough == NULL)
            failf("zones_memory", takes, (int)k, read_why);
        zones_free(enough);
        if (takes > 2u * mib) {
            struct zones *little = zones_read(bytes, size, takes - mib, &read_why);
            if (little != NULL || strcmp(read_why, "these zones need more memory: a larger --mem") != 0)
                failf("zones_memory", takes, (int)k, "reading the zones takes more memory than --mem");
        }
        read_large += takes > 2u * mib;
        unsigned least = 1u;
        for (unsigned turn = 0u; turn < 4u; turn++) { /* 1M: too little; what it says it needs; 1M less; and twice of it */
            const char *why = "";
            const unsigned mem = turn == 0u ? 1u : turn == 1u ? least : turn == 2u ? least - 1u : 2u * least;
            FILE *out = tmpfile();
            fi_reset_all();
            fi_set_force_single_thread(0);
            fi_watch_memory();
            struct zones *z = zones_read(bytes, size, UINT64_MAX, &why);
            if (z == NULL || out == NULL)
                failf("zones_memory", k, 0, why);
            const int rc = zones_count(z, &file, (uint64_t)mem << 20, out, -1, NULL, err, sizeof err);
            const size_t held = size + fi_most_held(); /* the file of the zones, too, is in memory */
            zones_free(z);
            fclose(out);
            g_total_sweeps++;
            if (held > (size_t)mem << 20 && turn != 0u)
                failf("zones_memory", held >> 20, (int)mem, "counting takes more memory than --mem");
            if (turn % 2u == 0u ? rc == 0 || strncmp(err, "that needs more memory: --mem ", 30u) != 0 : rc != 0)
                failf("zones_memory", mem, (int)turn, turn % 2u == 0u ? "so little memory can't be enough" : err);
            if (turn == 0u)
                least = (unsigned)strtoul(err + 30, NULL, 10);
            if (least < cases[k].least)
                failf("zones_memory", least, (int)k, "vacuous: this case needs more");
        }
        free(bytes);
        tilefile_close(&tf);
    }
    if (read_large < 2u)
        failf("zones_memory", read_large, 0, "vacuous: too few zones to need memory");
    (void)unlink(path);
}

/* catches: a table that ends too early, or that can't be read, passes for right where the part before looks the same: zones without points make long
 * runs of zeros (step 48) */
static void test_a_table_that_ends_is_no_right_one(void)
{
    char path[] = "/tmp/gpstiles_fi_zonesend_XXXXXX", err[256] = "";
    const char *why = "";
    const int fd = mkstemp(path);
    struct tilefile tf;
    if (fd < 0 || close(fd) != 0 || fi_build_seg(path, 1700000000, 60u, 0, 1700000000, 1000u) != 0 || tilefile_open(path, &tf) != TILEFILE_OK)
        failf("zones_end", 0, 0, "can't build the file");
    size_t size;
    unsigned char *bytes = fi_many_zones(4000u, 1u, 0x30000u, 0u, &size);
    const struct zones_file file = {.name = "a.gpt2", .fp1 = 1u, .fp2 = 2u, .tf = &tf};
    struct zones *z = zones_read(bytes, size, UINT64_MAX, &why);
    FILE *out = tmpfile();
    fi_reset_all();
    if (z == NULL || out == NULL || zones_count(z, &file, ZONES_OR_MORE, out, -1, NULL, err, sizeof err) != 0 || fflush(out) != 0)
        failf("zones_end", 0, 0, why);
    static const enum fi_action act[] = {FI_ACT_EOF, FI_ACT_EIO};
    for (size_t a = 0u; a < 2u; a++) {
        for (uint64_t n = 0u;; n++) {
            fi_reset_all();
            fi_set_force_single_thread(1);
            if (n > 0u)
                fi_arm(FI_PREAD, n, 0, act[a]);
            const int rc = zones_count(z, &file, ZONES_OR_MORE, NULL, fileno(out), NULL, err, sizeof err);
            const uint64_t inj = fi_injected(FI_PREAD);
            fi_disarm();
            g_total_sweeps++;
            g_total_faults_injected += inj;
            if ((rc == 0) != (inj == 0u))
                failf("zones_end", n, (int)a, rc == 0 ? "a table that wasn't read passes for right" : err);
            if (n > 0u && inj == 0u) {
                if (n < 20u)
                    failf("zones_end", n, 0, "vacuous: too few reads");
                break;
            }
        }
    }
    fclose(out);
    zones_free(z);
    free(bytes);
    tilefile_close(&tf);
    (void)unlink(path);
}

/* catches: a table of zones with wrong numbers, cut short or gone after a full disk, a read error or too little memory; two files' tables of which
 * only one is new, though nothing was wrong with the other's; an answer from such a table; a thread or a file that is left behind (step 48) */
/* A table's first block says that it has a megabyte, under right checksums, though its numbers can't take more than 3,840 bytes: it is refused, and
 * nobody makes room for it. */
static void test_a_block_is_no_longer_than_its_numbers(void)
{
    enum { LONG = 1 << 20, ROW = 24 + 8 * (ZTABLE_EXTRA + 3) };
    char path[] = "/tmp/gpstiles_fi_zonesblock_XXXXXX", err[256] = "";
    const char *why = "";
    unsigned char zone_file[1024];
    struct zones *z = zones_read(zone_file, fi_zones(zone_file), UINT64_MAX, &why);
    struct tilefile tf;
    int fd = mkstemp(path);
    FILE *made = tmpfile();
    if (z == NULL || fd < 0 || close(fd) != 0 || made == NULL || fi_build_steps(path, 1700000000, 60u, 0, 1700000000, 3000u, 600u, 0) != 0 ||
        tilefile_open(path, &tf) != TILEFILE_OK)
        failf("zones_block", 0, 0, "can't build the file");
    const struct zones_file file = {.name = "a.gpt2", .fp1 = 1u, .fp2 = 2u, .tf = &tf};
    if (zones_count(z, &file, UINT64_C(1) << 30, made, -1, NULL, err, sizeof err) != 0 || fseek(made, 0, SEEK_END) != 0)
        failf("zones_block", 0, 0, err);
    zones_free(z);
    tilefile_close(&tf);
    size_t size = (size_t)ftell(made);
    unsigned char *f = calloc(size + LONG, 1u);
    if (f == NULL || pread(fileno(made), f, size, 0) != (ssize_t)size)
        failf("zones_block", size, 0, "can't read the table");
    fclose(made);
    for (int is_long = 0; is_long < 2; is_long++) {
        if (is_long) { /* what the first row says is behind all other blocks */
            const size_t data = get32(f + 96), rows = get32(f + 120);
            unsigned char *row = f + rows + LONG;
            memmove(row, f + rows, size - rows);
            memset(f + rows, 0, LONG);
            put_le(row, rows, 8u);
            put_le(row + 8, LONG, 4u);
            put_le(row + 12, crc32(0u, f + rows, LONG), 4u);
            put_le(row + ROW - 4, crc32(crc32(crc32(0u, f + 16, 16u), f + 572, 4u), row, ROW - 4u), 4u);
            put_le(f + 48, size + LONG, 8u);
            put_le(f + 92, crc32(0u, f + data, (uInt)(rows + LONG - data)), 4u);
            put_le(f + 104, rows + LONG - data, 8u);
            put_le(f + 116, crc32(0u, row, (uInt)(size - rows)), 4u);
            put_le(f + 120, rows + LONG, 8u);
            put_le(f + 508, crc32(0u, f, 508u), 4u);
            size += LONG;
        }
        struct ztable *t = NULL;
        struct text out = {0};
        const struct zonal_ask ask = {.has_time = 1, .t0 = 1700000060, .t1 = 1700000239}; /* three steps of the first block */
        fd = open(path, O_RDWR | O_TRUNC);
        if (fd < 0 || pwrite(fd, f, size, 0) != (ssize_t)size || ztable_open(fd, size, 1, &t) != ZTABLE_OK)
            failf("zones_block", (uint64_t)is_long, 0, "can't open the table");
        fi_reset_all();
        fi_watch_memory();
        const enum zonal_status said = zonal_answer((const struct ztable *const *)&t, 1u, "data", "areas", &ask, &out);
        g_total_sweeps++;
        if (said != (is_long ? ZONAL_CORRUPT : ZONAL_OK) || fi_most_bytes() >= LONG)
            failf("zones_block", fi_most_bytes(), (int)said, "a block that is longer than its numbers");
        free(out.data);
        ztable_close(t);
    }
    free(f);
    (void)unlink(path);
}

static void sweep_zones(void)
{
    enum { FILES = 3 }; /* two small ones, and one for several threads */
    static const size_t POINTS[FILES] = {5000u, 3000u, 200000u};
    const uint64_t threads = radix_default_threads(), mem = UINT64_C(1) << 30;
    char dir[] = "/tmp/gpstiles_fi_zones_XXXXXX", table[FILES][128], err[256] = "";
    unsigned char zone_file[1024];
    const size_t zone_size = fi_zones(zone_file);
    struct tilefile tf[FILES];
    struct zones_file file[FILES] = {{.name = "a.gpt2", .tf = &tf[0]}, {.name = "b.gpt2", .tf = &tf[1]}, {.name = "c.gpt2", .tf = &tf[2]}};
    if (mkdtemp(dir) == NULL)
        failf("zones_setup", 0, 0, "mkdtemp failed");
    const int dir_fd = open(dir, O_RDONLY | O_DIRECTORY);
    for (int i = 0; i < FILES; i++) {
        char path[96];
        snprintf(path, sizeof path, "%s/%s", dir, file[i].name);
        snprintf(table[i], sizeof table[i], "%s.areas.gpzt", path);
        if (dir_fd < 0 || fi_build_seg(path, 1700000000, 60u, 0, 1700000000, POINTS[i]) != 0 || tilefile_open(path, &tf[i]) != TILEFILE_OK ||
            tilefile_header_fingerprint(&tf[i], &file[i].fp1, &file[i].fp2) != 0)
            failf("zones_setup", 0, 0, "can't build the file");
    }

    /* Making tables: good ones take the place of those before, or these stay. */
    static const struct {
        enum fi_class cls;
        enum fi_action act;
        int sticky;
        enum { NO, YES, PERHAPS } copes; /* perhaps: a thread can do without its counters */
        int threads;                     /* the large file */
        const char *reason;
    } mode[] = {
        {FI_ALLOC, FI_ACT_ENOMEM, 0, NO, 0, "out of memory"},
        {FI_ALLOC, FI_ACT_ENOMEM, 1, NO, 0, "out of memory"},
        {FI_ALLOC, FI_ACT_ENOMEM, 0, PERHAPS, 1, "out of memory"},
        {FI_PREAD, FI_ACT_EIO, 0, NO, 0, "read"},
        {FI_PREAD, FI_ACT_EIO, 0, NO, 1, "read"},
        {FI_PREAD, FI_ACT_SHORT, 0, YES, 0, NULL},
        {FI_PREAD, FI_ACT_EINTR, 0, YES, 0, NULL},
        {FI_WRITE, FI_ACT_ENOSPC, 0, NO, 0, "No space left on device"},
        {FI_WRITE, FI_ACT_EIO, 0, NO, 0, "Input/output error"},
        {FI_WRITE, FI_ACT_SHORT, 0, NO, 0, "No space left on device"},
        {FI_WRITE, FI_ACT_ONCE, 0, NO, 0, "No space left on device"},
        {FI_FSYNC_FILE, FI_ACT_ENOSPC, 0, NO, 0, "No space left on device"},
        {FI_RENAME, FI_ACT_EIO, 0, NO, 0, "Input/output error"},
        {FI_RENAME, FI_ACT_EIO, 1, NO, 0, "Input/output error"},
        {FI_LINK, FI_ACT_EIO, 0, YES, 0, NULL},
        {FI_LINK, FI_ACT_EIO, 1, YES, 0, NULL},
        {FI_FSYNC_DIR, FI_ACT_EIO, 0, YES, 0, NULL},
        {FI_THREAD, FI_ACT_EIO, 1, YES, 1, NULL},
    };
    static const unsigned char old[] = "the table before";
    size_t right_size[FILES] = {0u};
    unsigned char *right[FILES] = {NULL};
    for (size_t m = 0u; m < sizeof mode / sizeof mode[0]; m++) {
        const int first = mode[m].threads ? 2 : 0, end = mode[m].threads ? FILES : 2;
        for (uint64_t n = 0u;; n++) { /* 0: nothing fails */
            const char *why = "";
            for (int t = first; t < end; t++)
                fi_write_file_bytes(table[t], old, sizeof old);
            const int open_fds = fi_open_fds();
            struct zones_result sum = {0};
            struct text made = {0};
            fi_reset_all();
            fi_set_force_single_thread(!mode[m].threads);
            if (n > 0u)
                fi_arm(mode[m].cls, n, mode[m].sticky, mode[m].act);
            struct zones *z = zones_read(zone_file, zone_size, UINT64_MAX, &why);
            int rc = -1;
            if (z != NULL) {
                why = err;
                rc = zones_make(z, "areas", dir_fd, file + first, (size_t)(end - first), mem, &made, &sum, err, sizeof err) ==
                             (size_t)(end - first) && zones_place(dir_fd, &made, err, sizeof err) == 0 ? 0 : -1;
                zones_end(dir_fd, &made, rc == 0);
            }
            const uint64_t inj = fi_injected(mode[m].cls);
            fi_disarm();
            zones_free(z);
            g_total_sweeps++;
            g_total_faults_injected += inj;
            fi_assert_no_tmp(dir, "zones_make", n);
            if (fi_open_fds() != open_fds || made.data != NULL)
                failf("zones_make", n, (int)m, "a file stays open, or a list is left behind");
            int stayed = 0;
            for (int t = first; t < end; t++) {
                size_t size = 0u;
                unsigned char *now = fi_read_file_bytes(table[t], &size);
                if (right[t] == NULL) {
                    right[t] = now;
                    right_size[t] = size;
                    if (rc != 0 || now == NULL || size < 2000u)
                        failf("zones_make", 0, 0, err);
                    continue;
                }
                const int is_old = now != NULL && size == sizeof old && memcmp(now, old, size) == 0;
                if (!is_old && (now == NULL || size != right_size[t] || memcmp(now, right[t], size) != 0))
                    failf("zones_make", n, (int)m, "a wrong table, or none");
                stayed += is_old;
                free(now);
            }
            if (rc == 0 ? stayed != 0 : stayed != end - first) /* also when only the second one can't get its name */
                failf("zones_make", n, (int)m, rc == 0 ? "an old table" : "the tables before are gone");
            if (rc == 0 ? inj > 0u && mode[m].copes == NO : inj == 0u || mode[m].copes == YES)
                failf("zones_make", n, (int)m, rc == 0 ? "a failure that nobody was told" : why);
            if (rc != 0 && strstr(why, mode[m].reason) == NULL && (mode[m].act != FI_ACT_ENOMEM || strstr(why, strerror(ENOMEM)) == NULL))
                failf("zones_make", n, (int)m, why);
            if (n > 0u && inj == 0u) {
                if (n == 1u && (mode[m].cls != FI_THREAD || threads > 1u))
                    failf("zones_make", m, 0, "vacuous: that never happens");
                break;
            }
        }
    }

    /* Reading it: comparing it with the points, and answers. */
    static const struct {
        enum fi_class cls;
        enum fi_action act;
        int http;                 /* if it can't be opened */
        enum zonal_status status; /* of an answer; ZONAL_OK: the reader copes */
        const char *reason;       /* when comparing */
    } way[] = {{FI_ALLOC, FI_ACT_ENOMEM, 500, ZONAL_NO_MEMORY, "out of memory"},
               {FI_PREAD, FI_ACT_EIO, 500, ZONAL_IO_ERROR, "read"},
               {FI_PREAD, FI_ACT_EOF, 500, ZONAL_CORRUPT, "the "}, /* data is damaged, or table isn't what ... */
               {FI_PREAD, FI_ACT_SHORT, 0, ZONAL_OK, NULL},
               {FI_PREAD, FI_ACT_EINTR, 0, ZONAL_OK, NULL},
               {FI_STAT, FI_ACT_ESTALE, 500, ZONAL_OK, NULL}};
    const struct zonal_ask ask[] = {{0}, {.every = 3600u}, {.has_time = 1, .t0 = 1700000100, .t1 = 1700020000, .zone = "corner", .csv = 1}};
    enum { ASKS = sizeof ask / sizeof ask[0] };
    struct text want[ASKS + 1] = {{0}};
    fi_write_file_bytes(table[0], right[0], right_size[0]);
    for (size_t w = 0u; w < sizeof way / sizeof way[0]; w++) {
        for (int again = 0; again < 2; again++) { /* 0: answers, 1: counts the points and compares */
            for (uint64_t n = 0u;; n++) {
                const int open_fds = fi_open_fds();
                const char *why = "";
                struct zones *z = again ? zones_read(zone_file, zone_size, UINT64_MAX, &why) : NULL;
                const int fd = again ? open(table[0], O_RDONLY) : -1;
                int http = 0, bad = 0, stopped = 0;
                fi_reset_all();
                fi_set_force_single_thread(1);
                if (n > 0u)
                    fi_arm(way[w].cls, n, 0, way[w].act);
                if (again && zones_count(z, &file[0], mem, NULL, fd, NULL, err, sizeof err) != 0) {
                    stopped = 1;
                    bad = way[w].reason == NULL || strstr(err, way[w].reason) == NULL;
                }
                struct zones_set *s = again ? NULL : zones_open_set(dir_fd, "areas", 1, &file[0], 1u, &http, err, sizeof err);
                if (!again && s == NULL) {
                    stopped = 1;
                    bad = http != way[w].http;
                }
                for (size_t q = 0u; s != NULL && !stopped && q < ASKS + 1u; q++) { /* the last question is for the zones themselves */
                    const struct ztable *const *t = (const struct ztable *const *)s->table;
                    struct text got = {0};
                    const enum zonal_status st = q == ASKS ? ztable_zones(t[0], &got) : zonal_answer(t, 1u, "data", "areas", &ask[q], &got);
                    if (n == 0u && w == 0u && st == ZONAL_OK && got.length > 0u) {
                        want[q] = got;
                        continue;
                    }
                    stopped = st != ZONAL_OK;
                    bad = stopped ? st != way[w].status : got.length != want[q].length || memcmp(got.data, want[q].data, got.length) != 0;
                    free(got.data);
                    if (stopped && !bad) { /* the next one gets its answer */
                        fi_disarm();
                        got = (struct text){0};
                        bad = (q == ASKS ? ztable_zones(t[0], &got) : zonal_answer(t, 1u, "data", "areas", &ask[q], &got)) != ZONAL_OK ||
                              got.length != want[q].length || memcmp(got.data, want[q].data, got.length) != 0;
                        free(got.data);
                    }
                }
                const uint64_t inj = fi_injected(way[w].cls);
                fi_disarm();
                zones_close_set(s);
                zones_free(z);
                if (fd >= 0)
                    close(fd);
                g_total_sweeps++;
                g_total_faults_injected += inj;
                if (bad || (n == 0u && stopped) || (stopped ? inj == 0u || way[w].http == 0 : inj > 0u && way[w].http != 0))
                    failf(again ? "zones_compare" : "zonal", n, (int)w, stopped ? err : "a failure that nobody was told, or a wrong answer");
                if (fi_open_fds() != open_fds)
                    failf("zonal", n, (int)w, "a file stays open");
                if (n > 0u && inj == 0u)
                    break;
            }
        }
    }
    if (want[ASKS].length != zone_size || memcmp(want[ASKS].data, zone_file, zone_size) != 0)
        failf("zonal", 0, 0, "the zones in the table aren't those that went in");
    for (size_t q = 0u; q < ASKS + 1u; q++)
        free(want[q].data);
    for (int i = 0; i < FILES; i++) {
        free(right[i]);
        tilefile_close(&tf[i]);
    }
    close(dir_fd);
    fi_rm_tree_shallow(dir);
}

/* catches: a page that is sent cut, or not at all but as if it were, when there was no memory to unpack it; and a program in which the page
 * doesn't lie in front of its scripts, so that a look at "/" takes ten times as long */
static void sweep_page(void)
{
    const size_t page = www_files[0].at + www_files[0].size;
    fi_reset_all();
    char *whole = unpack(www_packed, www_packed_size, www_size);
    if (whole == NULL || strlen(whole) != www_size || strcmp(www_files[0].path, "/") != 0 || www_files[0].at != www_help_size)
        failf("page", 0, 0, "the page isn't there, or isn't the first file");
    for (uint64_t n = 1u; n <= 3u; n++) {
        fi_reset_all();
        fi_arm(FI_ALLOC, n, 0, FI_ACT_ENOMEM);
        char *text = unpack(www_packed, www_packed_size, page);
        const uint64_t hit = fi_injected(FI_ALLOC);
        fi_disarm();
        g_total_sweeps++;
        g_total_faults_injected += hit;
        if (hit != (n <= 2u ? 1u : 0u) || (text == NULL) != (hit != 0u))
            failf("page", n, 0, "without memory there is a page, or with memory none");
        if (text != NULL && (strlen(text) != page || memcmp(text, whole, page) != 0))
            failf("page", n, 0, "the page alone isn't what the whole text begins with");
        free(text);
    }
    free(whole);
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--leak-canary") == 0) {
        char *volatile p = malloc(64u);
        if (p != NULL) {
            memset(p, 0x5A, 64u);
            p = NULL;
        }
        return 0; /* LSan detect_leaks=1 MUST fail this canary! */
    }

    size_t v2_len = 0u, v1_len = 0u, pts_t_len = 0u, pts_u_len = 0u;
    unsigned char *pts_timed = NULL, *pts_untimed = NULL;
    /* 4,500 clustered timed points with pyr_thresh=4096 -> 2 superblocks, real multi-zoom pyramid,
     * alignment pad, and timed WM! */
    unsigned char *v2_timed = build_ref(4500u, 1, BUILD_FORMAT_V2, 4096u, &v2_len, &pts_timed, &pts_t_len);
    unsigned char *v1_untimed = build_ref(1200u, 0, BUILD_FORMAT_V1, 0u, &v1_len, &pts_untimed, &pts_u_len);

    size_t v2_u_len = 0u;
    unsigned char *v2_untimed = build_ref(1200u, 0, BUILD_FORMAT_V2, 4096u, &v2_u_len, NULL, NULL);

    /* Smaller 600-point timed fixture for exhaustive in-RAM & streaming WM build sweeps. */
    size_t sm_pts_len = 0u, sm_v2_len = 0u;
    unsigned char *sm_pts = NULL;
    unsigned char *sm_v2 = build_ref(600u, 1, BUILD_FORMAT_V2, 4096u, &sm_v2_len, &sm_pts, &sm_pts_len);

    /* The same points, also in the order of their times (step 47). */
    size_t bt_len = 0u, sm_bt_len = 0u;
    unsigned char *v2_by_time = build_ref(4500u, 2, BUILD_FORMAT_V2, 4096u, &bt_len, NULL, NULL);
    unsigned char *sm_by_time = build_ref(600u, 2, BUILD_FORMAT_V2, 4096u, &sm_bt_len, NULL, NULL);
    if (bt_len < v2_len + 4500u || sm_bt_len < sm_v2_len + 600u)
        failf("setup", bt_len, 0, "the points aren't in the file twice");

    /* Points whose seconds the file keeps (step 49). */
    size_t sec_pts_len = 0u, sec_len = 0u, sm_sec_pts_len = 0u, sm_sec_len = 0u;
    unsigned char *sec_pts = NULL, *sm_sec_pts = NULL;
    unsigned char *v2_seconds = build_ref(4500u, 1 + SECONDS, BUILD_FORMAT_V2, 4096u, &sec_len, &sec_pts, &sec_pts_len);
    size_t both_len = 0u;
    unsigned char *v2_both = build_ref(4500u, 2 + SECONDS, BUILD_FORMAT_V2, 4096u, &both_len, NULL, NULL);
    unsigned char *sm_seconds = build_ref(600u, 2 + SECONDS, BUILD_FORMAT_V2, 4096u, &sm_sec_len, &sm_sec_pts, &sm_sec_pts_len);

    /* 0. A thread that can't get its context */
    test_thread_without_context();
    test_slow_reads_are_noticed();

    /* 1. Open & Verify sweeps */
    sweep_open_and_verify(v2_timed, v2_len, v1_untimed, v1_len);
    sweep_open_and_verify(v2_by_time, bt_len, v1_untimed, v1_len);
    sweep_open_and_verify(v2_seconds, sec_len, v1_untimed, v1_len);

    /* 2. Queries + Fresh-Thread Render TLS + Cache sweeps + post-fault retry invariant */
    test_shards_that_cannot_grow();
    sweep_queries_render_cache(v2_timed, v2_len);
    gpt2_set_way_for_test(2);
    sweep_queries_render_cache(v2_by_time, bt_len);
    sweep_queries_render_cache(v2_both, both_len); /* parts of steps, in the order of times */
    gpt2_set_way_for_test(0);
    sweep_queries_render_cache(v2_seconds, sec_len);

    /* 3. Build sweeps: v1 multi-run, untimed v2 multi-run, timed v2 in-RAM WM, streaming WM, AND pyramid! */
    sweep_build_case("build_v1_multirun", pts_untimed, pts_u_len, 0, BUILD_FORMAT_V1, 500u, 0u, v1_untimed, v1_len, 0,
                     0);
    sweep_build_case("build_v2_untimed_multirun", pts_untimed, pts_u_len, 0, BUILD_FORMAT_V2, 500u, 4096u, v2_untimed,
                     v2_u_len, 0, 0);
    sweep_build_case("build_v2_timed_inram_wm", sm_pts, sm_pts_len, 1, BUILD_FORMAT_V2, 65536u, 4096u, sm_v2,
                     sm_v2_len, 0, 0);
    sweep_build_case("build_v2_timed_stream_wm", sm_pts, sm_pts_len, 1, BUILD_FORMAT_V2, 100u, 4096u, sm_v2, sm_v2_len,
                     1, 0);
    /* Pyramid build fault sweep: 4,500 clustered points with pyr_thresh=4096 (verified pyramid_tiles > 0!) */
    sweep_build_case("build_v2_timed_pyramid", pts_timed, pts_t_len, 1, BUILD_FORMAT_V2, 65536u, 4096u, v2_timed,
                     v2_len, 0, 1);

    sweep_build_case("build_v2_by_time", pts_timed, pts_t_len, 2, BUILD_FORMAT_V2, 65536u, 4096u, v2_by_time, bt_len, 0, 1);
    sweep_build_case("build_v2_by_time_stream_wm", sm_pts, sm_pts_len, 2, BUILD_FORMAT_V2, 100u, 4096u, sm_by_time, sm_bt_len, 1, 0);
    /* With so little memory the points are read three times: for the buckets before a large one, for that one, whose blocks are
     * written while it is read, and for those after it. */
    size_t large_len = 0u, large_pts_len = 0u;
    unsigned char *large_pts = NULL, *large = build_ref(12305u, 3, BUILD_FORMAT_V2, 4096u, &large_len, &large_pts, &large_pts_len);
    sweep_build_case("build_v2_by_time_passes", large_pts, large_pts_len, 3, BUILD_FORMAT_V2, 700u, 4096u, large, large_len, 1, 1);
    free(large);
    free(large_pts);

    /* With little memory (SECONDS_AT_ONCE is small here) the seconds are read several times, too. */
    sweep_build_case("build_v2_seconds", sec_pts, sec_pts_len, 1 + SECONDS, BUILD_FORMAT_V2, 65536u, 4096u, v2_seconds, sec_len, 0, 1);
    sweep_build_case("build_v2_seconds_by_time", sm_sec_pts, sm_sec_pts_len, 2 + SECONDS, BUILD_FORMAT_V2, 100u, 4096u, sm_seconds, sm_sec_len, 1, 0);
    sweep_index_writer();

    /* 4. One-record FI_ACT_SHORT regression */
    test_one_record_short_write();

    /* 5. Multi-threaded radix sort pthread_create failure fallback (70,000 pts > 65,536 threshold!) */
    test_pthread_create_fallback();

    /* 6. Deterministic mid-verify concurrent mutation guard (ctime-only, rename-swap, truncate) */
    test_verify_concurrent_mutation(v2_timed, v2_len);
    test_verify_memory();
    test_manifest_commands_hold_no_lists_of_times();

    /* 7. Raw binary import (--raw 16/24) Nth-fault sweep (OOM, ENOSPC, EIO, SHORT, EINTR) */
    sweep_raw_import();

    /* 8. GPSCNT1 counts wire encoder/decoder OOM sweeps */
    sweep_counts_wire();

    /* 9. Multi-span WM ReadBatch fault-injection sweep (cache ON & OFF + immediate retry) */
    sweep_wm_read_batch();

    /* 10. Step 37 Polygon query Nth-alloc & Nth-pread sweeps (cache ON & OFF + immediate retry) */
    sweep_poly_queries(v2_timed, v2_len);
    sweep_poly_queries(v2_seconds, sec_len); /* its windows end in the middle of a step */

    /* 11. Step 38 Manifest atomic commit (>= 1,000 sweeps) + manifest query fault sweeps */
    sweep_manifest_atomic_commit();

    /* 12. Step 43: the library */
    sweep_library();
    sweep_order_many();
    long_runs();

    /* 13. Step 48: tables of zones */
    test_zones_keep_to_their_memory();
    test_a_table_that_ends_is_no_right_one();
    sweep_zones();
    sweep_page();
    test_a_block_is_no_longer_than_its_numbers();

    free(v2_seconds);
    free(v2_both);
    free(sm_seconds);
    free(sec_pts);
    free(sm_sec_pts);
    free(v2_by_time);
    free(sm_by_time);
    free(v2_timed);
    free(v1_untimed);
    free(v2_untimed);
    free(pts_timed);
    free(pts_untimed);
    free(sm_pts);
    free(sm_v2);

    printf("fault-inject %" PRIu64 " sweeps (%" PRIu64 " faults injected) — 100%% exact or clean error\n",
           g_total_sweeps, g_total_faults_injected);
    return 0;
}
