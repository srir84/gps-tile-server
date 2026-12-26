/* unit_files.c: makes and removes files for unit tests (unit_files.h). */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include "unit_files.h"

#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "build.h"
#include "import.h"

static void put_le64_u(unsigned char *p, uint64_t v)
{
    for (unsigned k = 0u; k < 8u; k++)
        p[k] = (unsigned char)(v >> (8u * k));
}

static FILE *ut_open_tmp(void *ctx)
{
    (void)ctx;
    return tmpfile();
}

static int build_file(const char *path, const struct pt_rec *pts, size_t n, const struct build_finish_opts *opts)
{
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
    import_encode_timed_header(thdr, (uint64_t)n);
    if (fwrite(thdr, 1u, sizeof thdr, in) != sizeof thdr)
        goto fail;
    for (size_t i = 0u; i < n; i++) {
        unsigned char rec[16];
        put_le64_u(rec, pts[i].code);
        put_le64_u(rec + 8, (uint64_t)pts[i].ts);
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
    struct build_header hdr;
    size_t runs_used = 0u;
    enum build_status st = build_finish_opts(b, out, opts, &hdr, &runs_used);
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

int build_epoch_gpt2_file(const char *path, const struct pt_rec *pts, size_t n, int has_grid, int64_t anchor,
                                 uint32_t step, int has_slot, int64_t slot, uint64_t pyr_thresh)
{
    struct build_finish_opts opts = {
        .format = BUILD_FORMAT_V2,
        .pyr_thresh = pyr_thresh,
        .time_step = step,
        .min_time_step_out = NULL,
        .open_tmp = ut_open_tmp,
        .tmp_ctx = NULL,
        .has_grid = has_grid,
        .grid_anchor = anchor,
        .has_slot = has_slot,
        .want_slot = slot,
    };
    return build_file(path, pts, n, &opts);
}

int build_seconds_file(const char *path, const struct pt_rec *pts, size_t n, int has_grid, int64_t anchor, uint32_t step)
{
    struct build_finish_opts opts = {.format = BUILD_FORMAT_V2, .pyr_thresh = 4096u, .time_step = step, .open_tmp = ut_open_tmp,
                                     .has_grid = has_grid, .grid_anchor = anchor, .seconds = 1};
    return build_file(path, pts, n, &opts);
}

int build_by_time_file(const char *path, const struct pt_rec *pts, size_t n, uint32_t step)
{
    struct build_finish_opts opts = {.format = BUILD_FORMAT_V2, .time_step = step, .open_tmp = ut_open_tmp, .by_time = 1};
    return build_file(path, pts, n, &opts);
}

void rm_tree_shallow(const char *dir)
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

int build_plain_file(const char *path, const struct pt_rec *pts, size_t n, int version)
{
    FILE *in = tmpfile(), *runs = tmpfile(), *out = fopen(path, "w+b");
    int ok = in != NULL && runs != NULL && out != NULL;
    for (size_t i = 0u; ok && i < n; i++) {
        unsigned char rec[8];
        put_le64_u(rec, pts[i].code);
        ok = fwrite(rec, 1u, sizeof rec, in) == sizeof rec;
    }
    struct build *b = ok && fflush(in) == 0 && fseeko(in, 0, SEEK_SET) == 0 ? build_start(65536u, runs) : NULL;
    struct build_finish_opts opts = {.format = version == 1 ? BUILD_FORMAT_V1 : BUILD_FORMAT_V2, .open_tmp = ut_open_tmp};
    struct build_header hdr;
    size_t runs_used = 0u;
    ok = b != NULL && build_add_mode(b, in, 1) == BUILD_OK && build_finish_opts(b, out, &opts, &hdr, &runs_used) == BUILD_OK;
    build_free(b);
    if (in != NULL)
        fclose(in);
    if (runs != NULL)
        fclose(runs);
    return out != NULL && fclose(out) == 0 && ok ? 0 : -1;
}
