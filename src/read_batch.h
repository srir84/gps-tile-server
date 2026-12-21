/* read_batch.h: bounded, Sans-I/O read-span batch planner (step 35). Collects up to RB_MAX
 * strictly increasing, non-overlapping extent candidates within a byte cap for Linux
 * POSIX_FADV_WILLNEED readahead and WASM buffer/FileReaderSync consumers. */
#ifndef READ_BATCH_H
#define READ_BATCH_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { RB_MAX = 8 };

typedef struct {
    uint64_t off;
    uint32_t len;
    uint32_t end; /* exclusive caller index relative to window origin */
} ReadSpan;

typedef struct {
    ReadSpan v[RB_MAX];
    uint32_t n;
    uint32_t used;
} ReadBatch;

_Static_assert(sizeof(ReadSpan) == 16u, "ReadSpan must be 16 bytes");
_Static_assert(sizeof(ReadBatch) == 136u, "ReadBatch must be 136 bytes");

enum rb_rc { RB_BAD = -1, RB_OK = 0, RB_FULL = 1 };

static inline enum rb_rc rb_push(ReadBatch *b, uint64_t file_size, uint32_t cap, uint64_t off, uint64_t len,
                                 uint32_t end)
{
    if (b == NULL || b->n > RB_MAX || len == 0u || len > (uint64_t)cap || off > file_size || len > file_size - off ||
        off > (uint64_t)INT64_MAX || len > (uint64_t)INT64_MAX - off || end == 0u)
        return RB_BAD;
    if (b->n != 0u) {
        const ReadSpan *last = &b->v[b->n - 1u];
        if (end <= last->end || off < last->off + (uint64_t)last->len)
            return RB_BAD;
    }
    if (b->n == RB_MAX || b->used > cap || len > (uint64_t)(cap - b->used))
        return RB_FULL;
    b->v[b->n++] = (ReadSpan){off, (uint32_t)len, end};
    b->used += (uint32_t)len;
    return RB_OK;
}

/* Copies a validated span from a borrowed memory buffer without 64->32-bit pointer truncation on wasm32. */
static inline int rb_copy_buf(const unsigned char *buf, uint64_t buf_size, const ReadSpan *s, unsigned char *dst)
{
    if (buf == NULL || s == NULL || dst == NULL || s->len == 0u || s->off > buf_size ||
        (uint64_t)s->len > buf_size - s->off || s->off > (uint64_t)SIZE_MAX ||
        (uint64_t)s->len > (uint64_t)SIZE_MAX - s->off)
        return -1;
    memcpy(dst, buf + (size_t)s->off, (size_t)s->len);
    return 0;
}

#endif /* READ_BATCH_H */
