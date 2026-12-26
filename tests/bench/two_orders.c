/* two_orders.c: asks a .gpt2 that has its points by place and by time (build --by-time) each question both ways, and once more as the
 * program itself chooses, and times it. For tests/validate/step-47.sh and step-49.sh: it is linked with the program's own objects.
 *
 * two_orders FILE.gpt2 [steps] < QUESTIONS (steps: as if the file didn't know its points' seconds), one per line: CLASS box X0 Y0 X1 Y1 T0 T1
 * POINTS, or CLASS tile Z X Y T0 T1 POINTS (both times included; POINTS may be - if nobody knows). Prints for each: CLASS, whether the choice is
 * by time, three times in ms: by place, by time, as chosen, and for the first two how many reads they make and how often they would wait for a
 * disk (see seen()). Every answer must have POINTS points, and a tile the same pixels both ways. Nothing is in the cache when a question is asked. */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "ahead.h"
#include "area.h"
#include "cache.h"
#include "gpt2.h"
#include "tilefile.h"

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

/* If the file were on a disk, and what a question says that it will read (src/ahead.h) came all at once: how often would it wait? */
static struct {
    unsigned char *pages; /* of 4 KiB each: 0 on the disk, 1 on its way, 2 here */
    uint64_t reads, waits;
    int coming;
} disk;

static int seen(int said, uint64_t off, uint64_t size)
{
    int least = 2;
    for (uint64_t p = off / 4096u; p <= (off + size - 1u) / 4096u; p++) {
        least = disk.pages[p] < least ? disk.pages[p] : least;
        disk.pages[p] = said && disk.pages[p] == 0u ? 1u : said ? disk.pages[p] : 2u;
    }
    if (said) {
        disk.coming = 1;
        return 0;
    }
    disk.reads++;
    if (least == 0 || (least == 1 && disk.coming)) {
        disk.waits++;
        disk.coming = 0;
    }
    return 1;
}

int main(int argc, char **argv)
{
    static uint64_t pixels[3][GPT2_TILE_PIXELS];
    static const int ways[3] = {1, 2, 0}; /* by place, by time, the program's choice */
    struct tilefile tf;
    char class[64], kind[8];
    if (argc < 2 || argc > 3 || (argc == 3 && strcmp(argv[2], "steps") != 0) || tilefile_open(argv[1], &tf) != TILEFILE_OK || tf.v2 == NULL ||
        gpt2_time_order_bytes(tf.v2) == 0u) {
        fprintf(stderr, "want a .gpt2 made with --by-time\n");
        return 2;
    }
    if (argc == 3)
        gpt2_use_seconds(tf.v2, 0);
    struct stat st;
    const size_t pages = gpt2_fd(tf.v2) >= 0 && fstat(gpt2_fd(tf.v2), &st) == 0 ? (size_t)(st.st_size / 4096 + 1) : 0u;
    disk.pages = malloc(pages + 1u);
    if (pages == 0u || disk.pages == NULL)
        return 2;
    struct blkcache *cache = blkcache_new(1024u);
    tilefile_set_cache(&tf, cache);
    while (scanf("%63s %7s", class, kind) == 2) {
        const int box = strcmp(kind, "box") == 0;
        uint32_t q[4] = {0u, 0u, 0u, 0u};
        int64_t t0, t1;
        char points[24];
        double ms[3] = {1e9, 1e9, 1e9};
        for (int i = 0; i < (box ? 4 : 3); i++) {
            if (scanf("%" SCNu32, &q[i]) != 1)
                return 2;
        }
        if (scanf("%" SCNd64 " %" SCNd64 " %23s", &t0, &t1, points) != 3)
            return 2;
        uint64_t want = strcmp(points, "-") == 0 ? UINT64_MAX : strtoull(points, NULL, 10);
        const struct area_box area = {.x0 = q[0], .y0 = q[1], .x1 = q[2], .y1 = q[3]};
        int by_time = 0;
        /* Three times each, and each time another one is first; if one takes longer than 20 ms, once is enough for all of them. */
        for (int round = 0; round < 3 && (round == 0 || (ms[0] <= 20.0 && ms[1] <= 20.0)); round++) {
            for (int turn = 0; turn < 3; turn++) {
                const int w = (round + turn) % 3;
                struct tilefile_explain told;
                uint64_t got = UINT64_MAX;
                gpt2_set_way_for_test(ways[w]);
                tilefile_purge_cache(&tf);
                tilefile_explain_reset();
                const double start = now_ms();
                const int bad = box ? area_count_checked_time(&tf, &area, t0, t1, &got, NULL) != AREA_OK
                                    : tilefile_tile_counts_time(&tf, q[0], q[1], q[2], t0, t1, pixels[w], &got) != 0;
                const double took = now_ms() - start;
                tilefile_explain_get(&told);
                want = want == UINT64_MAX ? got : want;
                if (bad || got != want || (!box && memcmp(pixels[w], pixels[0], sizeof pixels[0]) != 0)) {
                    fprintf(stderr, "%s %s %u %u %u %u, %" PRId64 " to %" PRId64 ", way %d: %" PRIu64 " points or wrong pixels, want %" PRIu64 "\n",
                            class, kind, q[0], q[1], q[2], q[3], t0, t1, ways[w], got, want);
                    return 1;
                }
                if (w == 2)
                    by_time = told.by_time != 0u;
                ms[w] = took < ms[w] ? took : ms[w];
            }
        }
        printf("%s %d %.4f %.4f %.4f", class, by_time, ms[0], ms[1], ms[2]);
        for (int w = 0; w < 2; w++) {
            uint64_t got = 0u;
            memset(disk.pages, 0, pages);
            disk.reads = disk.waits = 0u, disk.coming = 0;
            gpt2_set_way_for_test(ways[w]);
            tilefile_purge_cache(&tf);
            ahead_watch_for_test(seen);
            const int bad = box ? area_count_checked_time(&tf, &area, t0, t1, &got, NULL) != AREA_OK
                                : tilefile_tile_counts_time(&tf, q[0], q[1], q[2], t0, t1, pixels[w], &got) != 0;
            ahead_watch_for_test(NULL);
            if (bad || got != want)
                return 1;
            printf(" %" PRIu64 " %" PRIu64, disk.reads, disk.waits);
        }
        printf("\n");
    }
    free(disk.pages);
    tilefile_close(&tf);
    blkcache_free(cache);
    return 0;
}
