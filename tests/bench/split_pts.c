/* split_pts.c: cuts a timed .pts file into one file per piece of time, for tests that need real segments (step 41).
 * Shares no code with gpstiles, so its counts are an independent check.
 * split_pts IN.pts OUT_PREFIX EDGE EDGE [EDGE...]: points with EDGE[i] <= time < EDGE[i+1] go to OUT_PREFIX<i>.pts (two
 * digits). Prints one count per file. A point outside all edges is an error. */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

enum { HEAD = 36, REC = 16, MAX_PARTS = 99, BATCH = 65536 };

static uint64_t get(const unsigned char *p, unsigned n)
{
    uint64_t v = 0u;
    while (n-- > 0u)
        v = v << 8 | p[n];
    return v;
}

static void put(unsigned char *p, uint64_t v, unsigned n)
{
    for (unsigned k = 0u; k < n; k++)
        p[k] = (unsigned char)(v >> (8u * k));
}

static void header(unsigned char h[HEAD], uint64_t count)
{
    memset(h, 0, HEAD);
    memcpy(h, "GPSTPTT", 7);
    put(h + 8, 1u, 4u);
    put(h + 12, REC, 4u);
    put(h + 16, count, 8u);
    put(h + 24, crc32(0u, h, 24u), 4u);
}

static void need(int ok, const char *what)
{
    if (!ok) {
        fprintf(stderr, "split_pts: %s\n", what);
        exit(1);
    }
}

int main(int argc, char **argv)
{
    need(argc >= 5 && argc - 4 <= MAX_PARTS, "usage: split_pts IN.pts OUT_PREFIX EDGE EDGE [EDGE...]");
    const int parts = argc - 4;
    int64_t edge[MAX_PARTS + 1];
    FILE *out[MAX_PARTS];
    uint64_t count[MAX_PARTS] = {0}, total = 0u;
    static unsigned char buf[BATCH * REC];
    unsigned char h[HEAD], want[HEAD];
    FILE *in = fopen(argv[1], "rb");
    need(in != NULL && fread(h, 1, HEAD, in) == HEAD, "can't read the input");
    header(want, get(h + 16, 8u));
    need(memcmp(h, want, HEAD) == 0, "not a timed .pts file");
    for (int i = 0; i <= parts; i++) {
        edge[i] = strtoll(argv[3 + i], NULL, 10);
        need(i == 0 || edge[i] > edge[i - 1], "edges must rise");
    }
    for (int i = 0; i < parts; i++) {
        char name[4096];
        snprintf(name, sizeof name, "%s%02d.pts", argv[2], i);
        out[i] = fopen(name, "wb");
        need(out[i] != NULL && fwrite(want, 1, HEAD, out[i]) == HEAD, "can't write an output file");
    }
    for (size_t n; (n = fread(buf, REC, BATCH, in)) > 0u; total += n) {
        for (size_t k = 0u; k < n; k++) {
            const unsigned char *rec = buf + k * REC;
            const int64_t t = (int64_t)get(rec + 8, 8u);
            int i = 0;
            while (i < parts && t >= edge[i + 1])
                i++;
            need(i < parts && t >= edge[0], "a point outside the edges");
            need(fwrite(rec, REC, 1, out[i]) == 1u, "can't write an output file");
            count[i]++;
        }
    }
    need(feof(in) && total == get(h + 16, 8u), "the input ends too early");
    for (int i = 0; i < parts; i++) {
        header(h, count[i]);
        need(fseek(out[i], 0L, SEEK_SET) == 0 && fwrite(h, 1, HEAD, out[i]) == HEAD && fclose(out[i]) == 0,
             "can't write an output file");
        printf("%" PRIu64 "\n", count[i]);
    }
    return 0;
}
