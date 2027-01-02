/* sorter.c: the external merge sort of sorter.h. */
#define _POSIX_C_SOURCE 200809L /* fseeko and off_t with -std=c11: run files can pass 2 GB */
#include "sorter.h"

#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include "radix.h"
#include "sys.h"

int sorter_begin(struct sorter *s, size_t bytes, FILE *runs)
{
    memset(s, 0, sizeof *s);
    s->runs = runs;
    s->bytes = bytes;
    s->chunk = sys_malloc(bytes < SORTER_WORDS * sizeof(uint64_t) ? SORTER_WORDS * sizeof(uint64_t) : bytes);
    return s->chunk != NULL ? 0 : -1;
}

void sorter_free(struct sorter *s)
{
    free(s->chunk);
    s->chunk = NULL;
}

void sorter_set_words(struct sorter *s, unsigned words)
{
    const size_t fit = s->bytes / (words * sizeof(uint64_t));
    s->words = words;
    s->room = fit != 0u ? fit : 1u;
}

enum build_status sorter_flush(struct sorter *s)
{
    if (s->filled == 0u)
        return BUILD_OK;
    if (s->run_count == BUILD_MAX_RUNS)
        return BUILD_TOO_MANY_RUNS;
    radix_sort_records(s->chunk, s->filled, s->words, 0);
    if (sys_fwrite(s->chunk, s->words * sizeof *s->chunk, s->filled, s->runs) != s->filled)
        return BUILD_TEMP_ERROR;
    s->begin[s->run_count] = s->total;
    s->length[s->run_count++] = s->filled;
    s->total += s->filled;
    s->filled = 0u;
    return BUILD_OK;
}

enum build_status sorter_end(struct sorter *s)
{
    const enum build_status status = sorter_flush(s);
    if (status != BUILD_OK)
        return status;
    sorter_free(s);
    return sys_fflush(s->runs) == 0 ? BUILD_OK : BUILD_TEMP_ERROR;
}

/* One run during the merge: a window of its records, refilled from the file. */
struct run {
    uint64_t pos, left; /* the next record to read, and how many are still there */
    uint64_t *buf;
    size_t have, next;
};

static int run_load(struct run *r, FILE *runs, size_t window, unsigned words)
{
    const size_t n = r->left < window ? (size_t)r->left : window;
    r->next = 0u;
    r->have = n;
    if (n == 0u)
        return 0;
    if (sys_fseeko(runs, (off_t)(r->pos * words * sizeof(uint64_t)), SEEK_SET) != 0 ||
        sys_fread(r->buf, words * sizeof(uint64_t), n, runs) != n)
        return -1;
    r->pos += n;
    r->left -= n;
    return 0;
}

/* 1 if run a's next record comes before run b's. */
static int comes_first(const struct run *a, const struct run *b, unsigned words)
{
    const uint64_t *const x = a->buf + a->next * words, *const y = b->buf + b->next * words;
    for (unsigned w = 0u; w < words; w++) {
        if (x[w] != y[w])
            return x[w] < y[w];
    }
    return 0;
}

/* Min-heap of run numbers, ordered by each run's next record. */
static void sift_down(size_t *heap, size_t n, const struct run *runs, size_t i, unsigned words)
{
    for (;;) {
        size_t smallest = i, left = 2u * i + 1u, right = left + 1u;
        if (left < n && comes_first(&runs[heap[left]], &runs[heap[smallest]], words))
            smallest = left;
        if (right < n && comes_first(&runs[heap[right]], &runs[heap[smallest]], words))
            smallest = right;
        if (smallest == i)
            return;
        const size_t swap = heap[i];
        heap[i] = heap[smallest];
        heap[smallest] = swap;
        i = smallest;
    }
}

enum build_status sorter_merge(struct sorter *s, uint64_t memory, enum build_status (*give)(void *ctx, const uint64_t *record), void *ctx)
{
    const unsigned words = s->words;
    size_t n = s->run_count;
    if (n == 0u)
        return BUILD_OK;
    enum build_status status = BUILD_NO_MEMORY;
    struct run *const runs = sys_calloc(n, sizeof *runs);
    size_t *const heap = sys_calloc(n, sizeof *heap);
    if (runs == NULL || heap == NULL)
        goto done;
    memory /= n;
    const size_t window = (size_t)(memory < BUILD_MERGE_MIN ? BUILD_MERGE_MIN : memory > BUILD_MERGE_MOST ? BUILD_MERGE_MOST : memory) / (words * sizeof(uint64_t));
    for (size_t i = 0u; i < n; i++) {
        struct run *const r = &runs[i];
        *r = (struct run){.pos = s->begin[i], .left = s->length[i], .buf = sys_malloc(window * words * sizeof(uint64_t))};
        if (r->buf == NULL)
            goto done;
        if (run_load(r, s->runs, window, words) != 0) {
            status = BUILD_TEMP_ERROR;
            goto done;
        }
        heap[i] = i;
    }
    for (size_t i = n / 2u; i-- > 0u;)
        sift_down(heap, n, runs, i, words);
    status = BUILD_OK;
    while (n > 0u) {
        struct run *const r = &runs[heap[0]];
        if ((status = give(ctx, r->buf + r->next * words)) != BUILD_OK)
            break; /* the run's next record may be behind its window */
        if (++r->next == r->have) {
            if (run_load(r, s->runs, window, words) != 0) {
                status = BUILD_TEMP_ERROR;
                break;
            }
            if (r->have == 0u) /* this run is used up */
                heap[0] = heap[--n];
        }
        sift_down(heap, n, runs, 0u, words);
    }
done:
    for (size_t i = 0u; runs != NULL && i < s->run_count; i++)
        free(runs[i].buf);
    free(runs);
    free(heap);
    return status;
}
