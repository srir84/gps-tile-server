/* pts.c: the head of a .pts with values, and its list of columns (pts.h). */
#define _POSIX_C_SOURCE 200809L /* fseeko */
#include "pts.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "import.h"
#include "sys.h"

#define VERSION 2u

static void store_le(unsigned char *p, uint64_t v, unsigned bytes)
{
    for (unsigned i = 0u; i < bytes; i++)
        p[i] = (unsigned char)(v >> 8u * i);
}

static uint64_t load_le(const unsigned char *p, unsigned bytes)
{
    uint64_t v = 0u;
    for (unsigned i = bytes; i-- > 0u;)
        v = v << 8 | p[i];
    return v;
}

void pts_encode_head(const struct pts_head *h, unsigned char out[PTS_HEAD])
{
    memset(out, 0, PTS_HEAD);
    memcpy(out, IMPORT_TIMED_MAGIC, 8u);
    store_le(out + 8, VERSION, 4u);
    store_le(out + 12, PTS_RECORD, 4u);
    store_le(out + 16, h->points, 8u);
    store_le(out + 24, (uint64_t)h->first, 8u);
    store_le(out + 32, (uint64_t)h->last, 8u);
    store_le(out + 40, h->list, 8u);
    store_le(out + 56, crc32(0u, out, 56u), 4u);
}

int pts_has_values(const unsigned char *in, size_t n)
{
    return n >= PTS_HEAD && memcmp(in, IMPORT_TIMED_MAGIC, 8u) == 0 && load_le(in + 8, 4u) == VERSION && load_le(in + 12, 4u) == PTS_RECORD && load_le(in + 48, 8u) == 0u &&
           load_le(in + 56, 4u) == crc32(0u, in, 56u);
}

int pts_decode_head(const unsigned char in[PTS_HEAD], uint64_t size, struct pts_head *h)
{
    if (!pts_has_values(in, PTS_HEAD))
        return -1;
    *h = (struct pts_head){load_le(in + 16, 8u), (int64_t)load_le(in + 24, 8u), (int64_t)load_le(in + 32, 8u), load_le(in + 40, 8u)};
    if (h->list < COLUMNS_HEAD + COLUMNS_RECORD || h->list > COLUMNS_LARGEST || h->list % 8u != 0u || size < PTS_HEAD + h->list || (size - PTS_HEAD - h->list) % PTS_RECORD != 0u ||
        (size - PTS_HEAD - h->list) / PTS_RECORD != h->points)
        return -1;
    return h->points == 0u ? (h->first == 0 && h->last == 0 ? 0 : -1)
                           : (h->first >= IMPORT_TIME_MIN && h->first <= h->last && h->last <= IMPORT_TIME_MAX ? 0 : -1);
}

int pts_finish(FILE *out, struct pts_head *h, const struct columns *cs)
{
    size_t size = 0u;
    unsigned char head[PTS_HEAD], *const list = columns_encode(cs, &size);
    if (list == NULL)
        return size > COLUMNS_LARGEST ? -3 : -2;
    store_le(list, crc32(0u, list + 4, (uInt)(size - 4u)), 4u);
    h->list = size;
    pts_encode_head(h, head);
    const int ok = sys_fwrite(list, 1u, size, out) == size && sys_fflush(out) == 0 && sys_fseeko(out, 0, SEEK_SET) == 0 &&
                   sys_fwrite(head, 1u, sizeof head, out) == sizeof head;
    free(list);
    return ok ? 0 : -1;
}

int pts_read_columns(int fd, const struct pts_head *h, struct columns *cs)
{
    const size_t size = (size_t)h->list;
    unsigned char *const list = size >= COLUMNS_HEAD ? sys_malloc(size) : NULL;
    memset(cs, 0, sizeof *cs);
    if (list == NULL)
        return size >= COLUMNS_HEAD ? -2 : -3;
    int rc = 0;
    for (size_t got = 0u; rc == 0 && got < size;) {
        const ssize_t n = sys_pread(fd, list + got, size - got, (off_t)(PTS_HEAD + h->points * PTS_RECORD + got));
        if (n > 0)
            got += (size_t)n;
        else if (n == 0 || errno != EINTR)
            rc = n == 0 ? (errno = EIO, -1) : -1;
    }
    if (rc == 0) {
        rc = load_le(list, 4u) == crc32(0u, list + 4, (uInt)(size - 4u)) ? columns_decode(list, size, 0, cs) : -1;
        rc = rc == -1 ? -3 : rc;
    }
    if (rc == 0)
        cs->bytes = list;
    else
        free(list);
    return rc;
}
