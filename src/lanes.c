/* lanes.c: writes the points' values (lanes.h). A page says where up to 170 blocks of one column lie; their bytes are kept until the page is full, so that
 * they lie one after the other in the file. */
#define _POSIX_C_SOURCE 200809L /* fseeko */
#include "lanes.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "seconds.h"
#include "sys.h"
#include "values.h"

struct lanes {
    FILE *out;
    const struct columns *cs;
    uint32_t words;           /* of a record: one point's numbers */
    uint64_t at, pages_at;    /* where the section begins, and its first page */
    uint64_t end;             /* of the blocks so far */
    uint64_t left[2], sum[2]; /* blocks that are still to come, and what the points' numbers so far add up to: by place, and by time */
    int by_time;
    uint32_t in_page; /* blocks that the pages have so far */
    uint64_t chunks;  /* written so far: the list of columns, and pages */
    uint32_t *crcs;   /* [all chunks] */
    unsigned char *pages, *bytes[COLUMNS_ROOM]; /* each column's, and its blocks */
    size_t used[COLUMNS_ROOM];
    uint32_t v[VALUES_BLOCK];
};

static void store32(unsigned char *p, uint32_t v)
{
    for (unsigned i = 0u; i < 4u; i++)
        p[i] = (unsigned char)(v >> 8u * i);
}

static void store64(unsigned char *p, uint64_t v)
{
    store32(p, (uint32_t)v);
    store32(p + 4, (uint32_t)(v >> 32));
}

/* So much room a page's blocks need: values_pack() makes a byte for each of 64 frames, its smallest number, and 64 numbers, none with more bits than the
 * column has. */
static size_t room_for(const struct column *c)
{
    return VALUES_PAGE_BLOCKS * (64u + 520u * (size_t)c->bits);
}

static uint64_t chunks_for(const struct columns *cs, const uint64_t blocks[2])
{
    return 1u + values_pages(blocks[0], cs->n) + values_pages(blocks[1], cs->n);
}

static size_t buffers(const struct columns *cs)
{
    size_t size = cs->n * VALUES_PAGE;
    for (uint32_t c = 0u; c < cs->n; c++)
        size += room_for(&cs->c[c]);
    return size;
}

uint64_t lanes_bytes(const struct columns *cs, const uint64_t blocks[2])
{
    return sizeof(struct lanes) + buffers(cs) + chunks_for(cs, blocks) * sizeof(uint32_t);
}

enum build_status lanes_begin(FILE *out, uint64_t at, const struct columns *cs, const uint64_t blocks[2], struct lanes **lanes)
{
    size_t list = 0u;
    unsigned char *const bytes = columns_encode(cs, &list);
    const enum build_status st = bytes == NULL ? (list > COLUMNS_LARGEST ? BUILD_TOO_MANY_NAMES : BUILD_NO_MEMORY) : lanes_begin_behind(out, at, bytes, list, 0u, cs, 1u, blocks, lanes);
    free(bytes);
    return st;
}

enum build_status lanes_begin_behind(FILE *out, uint64_t at, const unsigned char *bytes, size_t list, uint64_t own, const struct columns *cs, unsigned words, const uint64_t blocks[2],
                                     struct lanes **lanes)
{
    struct lanes *const l = sys_calloc(1u, sizeof *l);
    const uint64_t chunks = own + chunks_for(cs, blocks);
    *lanes = l;
    if (l != NULL && chunks <= SIZE_MAX / sizeof *l->crcs) {
        l->crcs = sys_malloc((size_t)chunks * sizeof *l->crcs);
        l->pages = sys_calloc(1u, buffers(cs));
    }
    if (l == NULL || l->crcs == NULL || l->pages == NULL)
        return BUILD_NO_MEMORY;
    l->out = out;
    l->cs = cs;
    l->words = words;
    l->at = at;
    l->pages_at = at + list;
    l->end = l->pages_at + (chunks - 1u) * VALUES_PAGE;
    l->left[0] = blocks[0];
    l->left[1] = blocks[1];
    l->by_time = blocks[1] != 0u;
    l->bytes[0] = l->pages + cs->n * VALUES_PAGE;
    for (uint32_t c = 1u; c < cs->n; c++)
        l->bytes[c] = l->bytes[c - 1u] + room_for(&cs->c[c - 1u]);
    l->crcs[0] = (uint32_t)crc32(0u, bytes + 4, (uInt)(list - 4u));
    l->chunks = 1u + own;
    /* The pages are written into the gap behind the list. */
    return sys_fwrite(bytes, 1u, list, out) == list && sys_fseeko(out, (off_t)l->end, SEEK_SET) == 0 ? BUILD_OK : BUILD_WRITE_ERROR;
}

enum build_status lanes_page(struct lanes *l, uint64_t k, const unsigned char page[VALUES_PAGE])
{
    l->crcs[1u + k] = (uint32_t)crc32(0u, page, VALUES_PAGE - 4u);
    return sys_fseeko(l->out, (off_t)(l->pages_at + k * VALUES_PAGE), SEEK_SET) == 0 && sys_fwrite(page, 1u, VALUES_PAGE, l->out) == VALUES_PAGE &&
                   sys_fseeko(l->out, (off_t)l->end, SEEK_SET) == 0
               ? BUILD_OK
               : BUILD_WRITE_ERROR;
}

/* Writes the blocks that wait, and the pages that say where they are. */
static int end_pages(struct lanes *l)
{
    const size_t size = l->cs->n * VALUES_PAGE;
    const uint64_t at = l->pages_at + (l->chunks - 1u) * VALUES_PAGE;
    for (uint32_t c = 0u; c < l->cs->n; c++) {
        unsigned char *const p = l->pages + c * VALUES_PAGE;
        store64(p, l->end);
        l->crcs[l->chunks++] = (uint32_t)crc32(0u, p, VALUES_PAGE - 4u);
        if (sys_fwrite(l->bytes[c], 1u, l->used[c], l->out) != l->used[c])
            return -1;
        l->end += l->used[c];
        l->used[c] = 0u;
    }
    if (sys_fseeko(l->out, (off_t)at, SEEK_SET) != 0 || sys_fwrite(l->pages, 1u, size, l->out) != size ||
        sys_fseeko(l->out, (off_t)l->end, SEEK_SET) != 0)
        return -1;
    memset(l->pages, 0, size);
    l->in_page = 0u;
    return 0;
}

enum build_status lanes_block(struct lanes *l, const uint64_t *values, size_t n)
{
    const unsigned order = l->left[0] == 0u;
    if (l->left[order] == 0u || n == 0u || n > VALUES_BLOCK)
        return BUILD_WRITE_ERROR;
    for (size_t i = 0u; i < n * l->words; i++)
        l->sum[order] += values[i];
    for (uint32_t c = 0u; c < l->cs->n; c++) {
        const struct column *const column = &l->cs->c[c];
        unsigned char *const r = l->pages + c * VALUES_PAGE + 8u + l->in_page * VALUES_ENTRY;
        struct values_entry e;
        for (size_t i = 0u; i < n; i++) {
            l->v[i] = column_number(column, values[i * l->words + column->word]);
            if (l->v[i] > column_most(column))
                return BUILD_BAD_VALUE;
        }
        values_pack(l->v, n, column->category, l->bytes[c] + l->used[c], &e);
        l->used[c] += e.size;
        store32(r, e.size | e.none << 16);
        store32(r + 4, e.crc);
        store32(r + 8, e.least);
        store32(r + 12, e.most);
        store64(r + 16, e.sum);
    }
    l->left[order]--;
    return (++l->in_page == VALUES_PAGE_BLOCKS || l->left[order] == 0u) && end_pages(l) != 0 ? BUILD_WRITE_ERROR : BUILD_OK;
}

enum build_status lanes_end(struct lanes *l, uint64_t sum, uint64_t *size, uint32_t *crc)
{
    if (l->left[0] != 0u || l->left[1] != 0u)
        return BUILD_WRITE_ERROR;
    if (l->sum[0] != sum || (l->by_time && l->sum[1] != sum)) {
        errno = EIO;
        return BUILD_TEMP_ERROR;
    }
    *size = l->end - l->at;
    return seal_chunks(l->out, l->at, l->pages_at + VALUES_PAGE - 4u, l->crcs, l->chunks, crc) == 0 && sys_fseeko(l->out, (off_t)l->end, SEEK_SET) == 0
               ? BUILD_OK
               : BUILD_WRITE_ERROR;
}

void lanes_free(struct lanes *l)
{
    const int why = errno; /* of a failure before this */
    if (l != NULL) {
        free(l->crcs);
        free(l->pages);
    }
    free(l);
    errno = why;
}
