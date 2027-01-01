/* seconds.c: writes the points' seconds (seconds.h). They come by place, and go into the order of the time index's last level: the buckets by their
 * numbers with the bits reversed, and in each bucket the points by place. */
#define _POSIX_C_SOURCE 200809L /* fseeko */
#include "seconds.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "sys.h"

#define CHUNK 4096u
#define NUMBERS (CHUNK - 4u) /* the bytes of a chunk in front of its CRC-32 */
#ifndef SECONDS_AT_ONCE
#define SECONDS_AT_ONCE 32768u /* so many points are read at a time; the fault tests have too few to need two goes */
#endif
#define AT_ONCE SECONDS_AT_ONCE

struct packer {
    FILE *out;
    uint32_t bits, per_chunk; /* so many numbers of so many bits */
    uint32_t n;               /* in the chunk that is being filled */
    uint32_t *crcs;           /* of the numbers in each chunk so far */
    uint64_t chunks;
    unsigned char chunk[CHUNK];
};

static void store_le32(unsigned char *p, uint32_t v)
{
    for (unsigned i = 0u; i < 4u; i++)
        p[i] = (unsigned char)(v >> 8u * i);
}

static int end_chunk(struct packer *p)
{
    p->crcs[p->chunks++] = (uint32_t)crc32(0u, p->chunk, NUMBERS);
    const size_t written = sys_fwrite(p->chunk, 1u, CHUNK, p->out);
    memset(p->chunk, 0, CHUNK);
    p->n = 0u;
    return written == CHUNK ? 0 : -1;
}

static int pack(struct packer *p, const uint16_t *v, uint64_t n)
{
    for (uint64_t i = 0u; i < n; i++) {
        const uint32_t bit = p->n * p->bits, x = (uint32_t)v[i] << bit % 8u;
        unsigned char *to = p->chunk + bit / 8u;
        to[0] |= (unsigned char)x;
        to[1] |= (unsigned char)(x >> 8);
        to[2] |= (unsigned char)(x >> 16);
        if (++p->n == p->per_chunk && end_chunk(p) != 0)
            return -1;
    }
    return 0;
}

/* Where each bucket's points begin. */
static void lay_out(const struct seconds_in *in, uint64_t *start)
{
    uint64_t points = 0u;
    for (uint32_t i = 0u; i < UINT32_C(1) << in->time->wm_bits; i++) {
        uint32_t bucket = 0u;
        for (uint32_t b = 0u; b < in->time->wm_bits; b++)
            bucket = bucket << 1 | (i >> b & 1u);
        if (bucket > in->time->max_bucket)
            continue;
        start[bucket] = points;
        points += in->each[bucket];
    }
}

/* Goes through all points, and puts the seconds of those with the places from..from+n-1 into v[]. next[]: where each bucket begins; it becomes where it
 * ends. Returns -1 if the files don't have what was written to them. */
static int gather(const struct seconds_in *in, uint64_t *next, uint64_t from, uint64_t n, uint16_t *v, unsigned char *buf)
{
    unsigned char *const second = buf + 2u * AT_ONCE;
    uint64_t sum = 0u;
    if (sys_fseeko(in->buckets, 0, SEEK_SET) != 0 || sys_fseeko(in->seconds, 0, SEEK_SET) != 0)
        return -1;
    errno = 0;
    for (uint64_t left = in->points; left > 0u;) {
        const size_t m = left < AT_ONCE ? (size_t)left : AT_ONCE;
        if (sys_fread(buf, 2u, m, in->buckets) != m || sys_fread(second, 2u, m, in->seconds) != m)
            return -1;
        for (size_t i = 0u; i < m; i++) {
            const uint32_t bucket = buf[2u * i] | (uint32_t)buf[2u * i + 1u] << 8, s = second[2u * i] | (uint32_t)second[2u * i + 1u] << 8;
            if (bucket > in->time->max_bucket || s >= in->time->t_step)
                return -1;
            const uint64_t at = next[bucket]++ - from;
            if (at < n)
                v[at] = (uint16_t)s;
            sum += s;
        }
        left -= m;
    }
    return sum == in->sum ? 0 : -1;
}

int seal_chunks(FILE *out, uint64_t first, uint64_t rest, const uint32_t *crcs, uint64_t n, uint32_t *crc)
{
    unsigned char four[4];
    *crc = 0u;
    for (uint64_t c = 0u; c < n; c++) {
        store_le32(four, crcs[c]);
        *crc = (uint32_t)crc32(*crc, four, sizeof four);
    }
    for (uint64_t c = 0u; c < n; c++) {
        store_le32(four, wm_seconds_crc(crcs[c], *crc, c));
        if (sys_fseeko(out, (off_t)(c == 0u ? first : rest + (c - 1u) * CHUNK), SEEK_SET) != 0 || sys_fwrite(four, 1u, sizeof four, out) != sizeof four)
            return -1;
    }
    return 0;
}

enum build_status seconds_write(FILE *out, uint64_t at, const struct seconds_in *in, uint64_t room, uint32_t *crc)
{
    struct packer p = {.out = out};
    while ((in->time->t_step - 1u) >> p.bits != 0u)
        p.bits++;
    p.per_chunk = NUMBERS * 8u / p.bits;
    const uint64_t chunks = wm_seconds_bytes(in->points, in->time->t_step) / CHUNK;
    const size_t buckets = (size_t)in->time->max_bucket + 1u;
    /* Little memory would mean reading the files thousands of times: so it is at least enough for a 256th of the points. */
    const uint64_t lists = chunks * sizeof *p.crcs + 2u * buckets * sizeof(uint64_t) + 4u * AT_ONCE, least = in->points / 256u + AT_ONCE;
    uint64_t most = room > lists ? (room - lists) / sizeof(uint16_t) : 0u;
    most = most < least ? least : most;
    most = most < in->points ? most : in->points;

    enum build_status st = BUILD_NO_MEMORY;
    uint64_t *start = sys_malloc(buckets * sizeof *start), *next = sys_malloc(buckets * sizeof *next);
    uint16_t *v = sys_malloc((size_t)most * sizeof *v);
    unsigned char *buf = sys_malloc(4u * AT_ONCE);
    p.crcs = sys_malloc((size_t)chunks * sizeof *p.crcs);
    if (start == NULL || next == NULL || v == NULL || buf == NULL || p.crcs == NULL)
        goto done;
    lay_out(in, start);
    for (uint64_t from = 0u, n; from < in->points; from += n) {
        n = in->points - from < most ? in->points - from : most;
        memcpy(next, start, buckets * sizeof *next);
        int good = gather(in, next, from, n, v, buf) == 0;
        for (size_t k = 0u; good && k < buckets; k++)
            good = next[k] - start[k] == in->each[k];
        if (!good) {
            errno = errno != 0 ? errno : EIO;
            st = BUILD_TEMP_ERROR;
            goto done;
        }
        st = BUILD_WRITE_ERROR;
        if (pack(&p, v, n) != 0)
            goto done;
    }
    if ((p.n == 0u || end_chunk(&p) == 0) && seal_chunks(out, at + NUMBERS, at + CHUNK + NUMBERS, p.crcs, chunks, crc) == 0)
        st = BUILD_OK; /* and `out` stands at its end again */
done:;
    const int why = errno;
    free(p.crcs);
    free(buf);
    free(v);
    free(next);
    free(start);
    errno = why;
    return st;
}
