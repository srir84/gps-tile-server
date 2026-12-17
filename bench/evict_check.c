/* evict_check.c: Linux helper for bench/ that evicts file page cache via
 * posix_fadvise(POSIX_FADV_DONTNEED) and verifies page residency via mincore(). */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64

#ifndef __linux__
#error "evict_check requires Linux (posix_fadvise + mincore)"
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int evict_file(const char *path, uint64_t *total_pages, uint64_t *res_pages)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "evict_check: open %s: %s\n", path, strerror(errno));
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        fprintf(stderr, "evict_check: fstat %s: %s\n", path, strerror(errno));
        close(fd);
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        return 0;
    }
    if (st.st_size <= 0) {
        close(fd);
        return 0;
    }
    int adv_rc = posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    if (adv_rc != 0) {
        fprintf(stderr, "evict_check: posix_fadvise %s: %s\n", path, strerror(adv_rc));
        close(fd);
        return -1;
    }
    long psize_l = sysconf(_SC_PAGESIZE);
    size_t psize = psize_l > 0 ? (size_t)psize_l : 4096u;
    /* Check residency in 64 MiB windows via mincore() without faulting pages in. */
    size_t win = 64u * 1024u * 1024u;
    size_t max_vec = (win + psize - 1u) / psize;
    unsigned char *vec = malloc(max_vec);
    if (vec == NULL) {
        fprintf(stderr, "evict_check: malloc failed\n");
        close(fd);
        return -1;
    }
    uint64_t file_sz = (uint64_t)st.st_size;
    for (uint64_t off = 0; off < file_sz; off += win) {
        size_t chunk = (file_sz - off) < win ? (size_t)(file_sz - off) : win;
        void *p = mmap(NULL, chunk, PROT_READ, MAP_SHARED, fd, (off_t)off);
        if (p == MAP_FAILED) {
            fprintf(stderr, "evict_check: mmap %s off=%llu: %s\n",
                    path, (unsigned long long)off, strerror(errno));
            free(vec);
            close(fd);
            return -1;
        }
        size_t npages = (chunk + psize - 1u) / psize;
        if (mincore(p, chunk, vec) != 0) {
            fprintf(stderr, "evict_check: mincore %s: %s\n", path, strerror(errno));
            munmap(p, chunk);
            free(vec);
            close(fd);
            return -1;
        }
        for (size_t i = 0; i < npages; i++)
            *res_pages += (uint64_t)(vec[i] & 1u);
        *total_pages += (uint64_t)npages;
        munmap(p, chunk);
    }
    free(vec);
    close(fd);
    return 0;
}

static int evict_stdin_null(uint64_t *total_pages, uint64_t *res_pages)
{
    size_t cap = 4096u;
    char *buf = malloc(cap);
    if (buf == NULL) {
        fprintf(stderr, "evict_check: malloc failed\n");
        return -1;
    }
    size_t len = 0;
    int ch;
    while ((ch = getchar()) != EOF) {
        if (ch == '\0') {
            if (len > 0) {
                buf[len] = '\0';
                if (evict_file(buf, total_pages, res_pages) != 0) {
                    free(buf);
                    return -1;
                }
                len = 0;
            }
            continue;
        }
        if (len + 1u >= cap) {
            if (cap > (size_t)1024u * 1024u) {
                fprintf(stderr, "evict_check: path exceeds 1 MiB\n");
                free(buf);
                return -1;
            }
            size_t next_cap = cap * 2u;
            char *nbuf = realloc(buf, next_cap);
            if (nbuf == NULL) {
                fprintf(stderr, "evict_check: realloc failed\n");
                free(buf);
                return -1;
            }
            buf = nbuf;
            cap = next_cap;
        }
        buf[len++] = (char)ch;
    }
    if (len > 0) {
        buf[len] = '\0';
        if (evict_file(buf, total_pages, res_pages) != 0) {
            free(buf);
            return -1;
        }
    }
    free(buf);
    return 0;
}

int main(int argc, char **argv)
{
    uint64_t total = 0, resident = 0;
    if (argc == 2 && strcmp(argv[1], "evict-null") == 0) {
        if (evict_stdin_null(&total, &resident) != 0)
            return 1;
    } else if (argc >= 3 && strcmp(argv[1], "evict") == 0) {
        for (int i = 2; i < argc; i++) {
            if (evict_file(argv[i], &total, &resident) != 0)
                return 1;
        }
    } else {
        fprintf(stderr, "usage: evict_check evict FILE... | evict_check evict-null\n");
        return 2;
    }
    if (total == 0) {
        fprintf(stderr, "evict_check: no non-empty regular files checked (total_pages == 0)\n");
        return 1;
    }
    double pct = 100.0 * (double)resident / (double)total;
    printf("{\"total_pages\":%llu,\"resident_pages\":%llu,\"resident_pct\":%.4f}\n",
           (unsigned long long)total, (unsigned long long)resident, pct);
    return 0;
}
