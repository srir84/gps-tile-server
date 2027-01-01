/* sweeps.c: what the fault tests share: how one ends, counts of what was tried, and files and folders. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif
#include <dirent.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "fault_inject.h"
#include "sweeps.h"

uint64_t g_total_sweeps;
uint64_t g_total_faults_injected;

void failf(const char *what, uint64_t n, int sticky, const char *detail)
{
    fi_disarm();
    fprintf(stderr, "FAIL test_fault [%s N=%" PRIu64 " sticky=%d]: %s\n", what, n, sticky, detail);
    exit(1);
}

unsigned char *read_stream_all(FILE *f, size_t *len_out)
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

void fi_rm_tree_shallow(const char *dir)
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

void fi_assert_no_tmp(const char *dir, const char *label, uint64_t n)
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

unsigned char *fi_read_file_bytes(const char *path, size_t *len_out)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return NULL;
    unsigned char *buf = read_stream_all(f, len_out);
    fclose(f);
    return buf;
}

void fi_write_file_bytes(const char *path, const unsigned char *buf, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (f == NULL || (len > 0u && fwrite(buf, 1u, len, f) != len) || fclose(f) != 0)
        failf("man_restore", 0, 0, "failed restoring baseline manifest");
}

int fi_open_fds(void)
{
    int open_fds = 0;
    for (int fd = 0; fd < 256; fd++)
        open_fds += fcntl(fd, F_GETFD) >= 0;
    return open_fds;
}
