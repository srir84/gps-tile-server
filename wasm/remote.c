/* remote.c: files that lie on a web server (step 45, src/remote.h), and their sidecar: GPSSIDE1 with a GPRI index (DESIGN §9.7).
 * The sidecar's start says for every page of the files' indexes where it begins; the pages come when a question needs them. */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "gpt2.h"
#include "remote_set.h"
#include "sys.h"
#include "wm.h"
#include "ztable.h"

uint64_t remote_run = 1u;
uint32_t remote_missing;
uint32_t remote_damaged;
int remote_enough;

/* From the host (wasm/io_library.js): 1 if these bytes of the file are here. If not, it notes that they are wanted (ask 1) or
 * doesn't (ask 0), and returns 0, or -1 if it has enough to fetch for now. */
extern int32_t gps_have(int32_t handle, uint64_t off, uint64_t len, int32_t ask);
/* To the host: these bytes are wrong. */
extern void gps_wrong(int32_t handle, uint64_t off, uint64_t len);

static unsigned char *page_buf; /* one page: the reader has only one thread */
static size_t page_cap;
static struct remote_set *sets; /* all that are open, for remote_index_of() */

static uint32_t le32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const unsigned char *p)
{
    return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32;
}

int remote_have(const struct remote_index *ix, int handle, uint64_t off, uint64_t len, int sure)
{
    const int32_t here = gps_have(handle, off, len, sure || ix->lost != remote_run);
    if (here > 0)
        return 1;
    remote_missing++;
    remote_enough |= here < 0;
    return 0;
}

uint64_t remote_page_start(const struct remote_table *t, uint32_t page)
{
    return le64(t->root + (size_t)page * REMOTE_ROOT_BYTES + 4u);
}

uint32_t remote_find(const struct remote_table *t, uint32_t first, uint32_t n, uint64_t key)
{
    uint32_t lo = first, hi = first + n;
    while (hi - lo > 1u) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (remote_page_start(t, mid) <= key)
            lo = mid;
        else
            hi = mid;
    }
    return lo;
}

uint64_t remote_noted(void)
{
    return (uint64_t)remote_missing << 32 | remote_damaged;
}

void remote_bad_page(struct remote_index *ix, const struct remote_table *t, uint32_t page)
{
    remote_damaged++;
    remote_missing++;
    ix->lost = remote_run;
    gps_wrong(ix->side, t->off + (uint64_t)page * t->page_bytes, t->page_bytes);
}

void remote_wrong(int handle, uint64_t off, uint64_t len)
{
    if (remote_index_of(handle) == NULL)
        return;
    remote_damaged++;
    gps_wrong(handle, off, len);
}

const unsigned char *remote_page(struct remote_index *ix, const struct remote_table *t, uint32_t page)
{
    const uint64_t off = t->off + (uint64_t)page * t->page_bytes;
    if (!remote_have(ix, ix->side, off, t->page_bytes, 1)) {
        ix->lost = remote_run;
        return NULL;
    }
    if (sys_pread(ix->side, page_buf, t->page_bytes, (off_t)off) != (ssize_t)t->page_bytes ||
        crc32(0u, page_buf, (uInt)t->page_bytes) != le32(t->root + (size_t)page * REMOTE_ROOT_BYTES)) {
        remote_bad_page(ix, t, page);
        return NULL;
    }
    return page_buf;
}

struct remote_index *remote_index_of(int handle)
{
    for (struct remote_set *s = sets; s != NULL; s = s->next)
        for (uint32_t i = 0u; i < s->files; i++)
            if (s->handles[i] == handle)
                return &s->index[i];
    return NULL;
}

struct remote_set *remote_set_plain(const int *handles, uint32_t files)
{
    struct remote_set *s = files <= REMOTE_MAX_FILES ? calloc(1, sizeof *s) : NULL;
    if (s == NULL)
        return NULL;
    s->files = files;
    memcpy(s->handles, handles, files * sizeof *handles);
    s->next = sets;
    sets = s;
    return s;
}

uint64_t remote_hist(const struct remote_set *s, uint32_t bins, uint64_t *counts)
{
    const unsigned char *at = s->hist + 8u * (bins == 64u ? 0u : bins == 128u ? 64u : 64u + 128u);
    uint64_t sum = 0u;
    for (uint32_t i = 0u; i < bins; i++)
        sum += counts[i] = le64(at + 8u * i);
    return sum;
}

/* Each of them has all points in it. */
static int hist_sums_up(const unsigned char *hist, uint64_t count)
{
    uint64_t sum[3] = {0u, 0u, 0u};
    for (uint32_t i = 0u; i < REMOTE_HIST_BYTES / 8u; i++) {
        const size_t k = i < 64u ? 0u : i < 64u + 128u ? 1u : 2u;
        const uint64_t n = le64(hist + 8u * i);
        if (n > count - sum[k])
            return 0;
        sum[k] += n;
    }
    return sum[0] == count && sum[1] == count && sum[2] == count;
}

static int refuse(char *err, size_t cap, const char *why)
{
    snprintf(err, cap, "%s", why);
    return -1;
}

static int all_zero(const unsigned char *p, size_t n)
{
    for (size_t i = 0u; i < n; i++)
        if (p[i] != 0u)
            return 0;
    return 1;
}

struct remote_zones remote_zones_of(const struct remote_set *s, uint32_t i)
{
    const unsigned char *p = s->zones + (size_t)i * REMOTE_ZONES_BYTES;
    struct remote_zones z = {.fp1 = le64(p + 32), .fp2 = le64(p + 40), .count = le32(p + 48), .bytes = le32(p + 52)};
    memcpy(z.name, p, 32);
    return z;
}

/* Each of them once, in the order of their names. */
static int zones_make_sense(const struct remote_set *s)
{
    for (uint32_t i = 0u; i < s->zone_sets; i++) {
        const unsigned char *p = s->zones + (size_t)i * REMOTE_ZONES_BYTES;
        const struct remote_zones z = remote_zones_of(s, i);
        const size_t n = strspn(z.name, "abcdefghijklmnopqrstuvwxyz0123456789-_");
        if (n == 0u || !all_zero(p + n, 32u - n) || (i > 0u && memcmp(p - REMOTE_ZONES_BYTES, p, 32) >= 0) || z.count == 0u || z.count > ZONES_MOST ||
            z.bytes <= ZONES_HEADER || z.bytes > ZONES_MOST_BYTES || !all_zero(p + 56, 8u))
            return 0;
    }
    return 1;
}

int remote_parse_header(const unsigned char *buf, size_t len, struct remote_header *h, char *err, size_t cap)
{
    if (len < REMOTE_HEADER_BYTES || memcmp(buf, REMOTE_MAGIC, 8) != 0)
        return refuse(err, cap, "not a gpstiles sidecar");
    if (crc32(0u, buf, REMOTE_HEADER_BYTES - 4u) != le32(buf + REMOTE_HEADER_BYTES - 4u))
        return refuse(err, cap, "the sidecar's header is damaged");
    const uint32_t zones = le32(buf + 56) == 5u, records = 64u + 24u * (4u + zones);
    if (le32(buf + 8) != REMOTE_VERSION || memcmp(buf + 12, "GPRI", 4) != 0 || !all_zero(buf + 60, 4u) ||
        !all_zero(buf + records, REMOTE_HEADER_BYTES - 4u - records))
        return refuse(err, cap, "the sidecar is of a newer version");
    *h = (struct remote_header){.fp1 = le64(buf + 16), .fp2 = le64(buf + 24), .count = le64(buf + 32), .parent_size = le64(buf + 40),
                                .size = le64(buf + 48)};
    struct remote_section *const to[5] = {&h->mani, &h->root, &h->hist, &h->zset, &h->page};
    uint64_t at = REMOTE_HEADER_BYTES;
    const unsigned char *s = buf + 64;
    for (uint32_t i = 0u; i < 5u; i++) { /* one after the other, without gaps */
        if (i == 3u && !zones)
            continue;
        *to[i] = (struct remote_section){.off = le64(s + 8), .bytes = le64(s + 16), .crc = le32(s + 4)};
        if (memcmp(s, &"MANIROOTHISTZSETPAGE"[4u * i], 4) != 0 || to[i]->off != at || at > h->size || to[i]->bytes > h->size - at)
            return refuse(err, cap, "the sidecar's sections make no sense");
        at += to[i]->bytes;
        s += 24;
    }
    h->is_manifest = h->mani.bytes != 0u;
    if (le32(buf + 56) != 4u + zones || at != h->size || h->page.off > REMOTE_MAX_ROOT || (zones && h->zset.bytes == 0u) ||
        h->zset.bytes % REMOTE_ZONES_BYTES != 0u || h->zset.bytes > REMOTE_MAX_ZONES * REMOTE_ZONES_BYTES)
        return refuse(err, cap, "the sidecar's sections make no sense");
    return 0;
}

/* One of a file's three tables. Whether it has as many pages as the file needs is for the file's reader to say, and whether they
 * lie in PAGE for tables_fill(). */
static int read_table(struct remote_table *t, const unsigned char *p, uint32_t entry, uint32_t extra, uint64_t *pages, uint64_t *bytes,
                      size_t *largest)
{
    t->per_page = le32(p);
    t->pages = le32(p + 4);
    t->off = le64(p + 8);
    if (t->per_page > (REMOTE_MAX_PAGE - extra) / entry || (t->per_page == 0u) != (t->pages == 0u))
        return -1;
    if (t->pages == 0u)
        return t->off == 0u ? 0 : -1;
    t->page_bytes = t->per_page * entry + extra;
    *pages += t->pages;
    *bytes += (uint64_t)t->pages * t->page_bytes;
    *largest = t->page_bytes > *largest ? t->page_bytes : *largest;
    return 0;
}

/* The tables fill PAGE, one after the other, whatever their order is. bytes: what all of them have together. */
static int tables_fill(const struct remote_set *s, uint32_t files, const struct remote_section *page, uint64_t bytes)
{
    uint64_t at = page->off;
    for (uint32_t turn = 0u; turn < 3u * files; turn++) {
        for (uint32_t i = 0u; i < files; i++) {
            const struct remote_table *const t[3] = {&s->index[i].dir, &s->index[i].tiles, &s->index[i].time};
            for (uint32_t k = 0u; k < 3u; k++)
                if (t[k]->pages != 0u && t[k]->off == at)
                    at += (uint64_t)t[k]->pages * t[k]->page_bytes;
        }
    }
    return at == page->off + page->bytes && bytes == page->bytes;
}

struct remote_set *remote_set_new(const unsigned char *buf, size_t len, int side, const unsigned char *head, const int *handles,
                                  uint32_t files, char *err, size_t cap)
{
    struct remote_header h;
    if (remote_parse_header(buf, len, &h, err, cap) != 0)
        return NULL;
    if (h.page.off > len || crc32(0u, buf + h.mani.off, (uInt)h.mani.bytes) != h.mani.crc ||
        crc32(0u, buf + h.root.off, (uInt)h.root.bytes) != h.root.crc ||
        crc32(0u, buf + h.hist.off, (uInt)h.hist.bytes) != h.hist.crc ||
        crc32(0u, buf + h.zset.off, (uInt)h.zset.bytes) != h.zset.crc) {
        refuse(err, cap, "the sidecar's root is damaged");
        return NULL;
    }
    /* A header has the checksums of all of its file's indexes in it, or of all of a manifest's entries: so if it is the same, all of
     * the file is what it was when the sidecar was made. */
    const struct remote_section copy = h.is_manifest ? h.mani : h.root;
    const uint64_t skip = h.is_manifest ? 0u : 8u + REMOTE_FILE_BYTES;
    if (copy.bytes < skip + REMOTE_HEADER_BYTES || memcmp(head, buf + copy.off + skip, REMOTE_HEADER_BYTES) != 0) {
        refuse(err, cap, "it belongs to another version of the data");
        return NULL;
    }
    struct remote_set *s = calloc(1, sizeof *s);
    unsigned char *root = malloc((size_t)(h.root.bytes + h.hist.bytes + h.zset.bytes) + 1u); /* less than REMOTE_MAX_ROOT */
    if (s == NULL || root == NULL) {
        free(s);
        free(root);
        refuse(err, cap, "out of memory");
        return NULL;
    }
    memcpy(root, buf + h.root.off, (size_t)h.root.bytes);
    memcpy(root + h.root.bytes, buf + h.hist.off, (size_t)h.hist.bytes);
    memcpy(root + h.root.bytes + h.hist.bytes, buf + h.zset.off, (size_t)h.zset.bytes);
    s->root = root;
    s->hist = h.hist.bytes != 0u ? root + h.root.bytes : NULL;
    s->zones = root + h.root.bytes + h.hist.bytes;
    s->zone_sets = (uint32_t)(h.zset.bytes / REMOTE_ZONES_BYTES);

    uint64_t at = 8u + (uint64_t)files * REMOTE_FILE_BYTES, pages = 0u, bytes = 0u;
    size_t largest = 0u;
    int timed = 0;
    int ok = files != 0u && files <= REMOTE_MAX_FILES && at <= h.root.bytes && le32(root) == files && le32(root + 4) == 0u;
    for (uint32_t i = 0u; ok && i < files; i++) {
        struct remote_index *ix = &s->index[i];
        const unsigned char *f = root + 8u + (size_t)i * REMOTE_FILE_BYTES;
        s->handles[i] = handles[i];
        ix->side = side;
        ix->fp1 = le64(f);
        ix->fp2 = le64(f + 8);
        ix->head = root + at;
        at += GPT2_HEADER_SIZE;
        ok = at <= h.root.bytes;
        if (ok && (le32(ix->head + 20) & GPT2_FLAG_WM_TIME) != 0u) {
            ix->time_head = root + at;
            at += WM_HEADER_SIZE;
            timed = 1;
        }
        ok = ok && read_table(&ix->dir, f + 16, 20u, 8u, &pages, &bytes, &largest) == 0 &&
             read_table(&ix->tiles, f + 32, 32u, 0u, &pages, &bytes, &largest) == 0 &&
             read_table(&ix->time, f + 48, 6u, 0u, &pages, &bytes, &largest) == 0 && (ix->time_head != NULL || ix->time.pages == 0u);
    }
    if (!ok || at + pages * REMOTE_ROOT_BYTES != h.root.bytes || !tables_fill(s, files, &h.page, bytes)) {
        remote_set_free(s);
        refuse(err, cap, "the sidecar's root makes no sense");
        return NULL;
    }
    if (h.hist.bytes != (timed ? REMOTE_HIST_BYTES : 0u) || (timed && !hist_sums_up(s->hist, h.count))) {
        remote_set_free(s);
        refuse(err, cap, "the sidecar's histograms don't have all points");
        return NULL;
    }
    if (!zones_make_sense(s)) {
        remote_set_free(s);
        refuse(err, cap, "the sidecar's zones make no sense");
        return NULL;
    }
    s->files = files;
    s->here = calloc((size_t)pages + 1u, 1u);
    if (largest > page_cap) {
        unsigned char *grown = realloc(page_buf, largest);
        page_buf = grown != NULL ? grown : page_buf;
        page_cap = grown != NULL ? largest : page_cap;
    }
    if (s->here == NULL || largest > page_cap) {
        remote_set_free(s);
        refuse(err, cap, "out of memory");
        return NULL;
    }
    const unsigned char *rec = root + at;
    unsigned char *here = s->here;
    for (uint32_t i = 0u; i < files; i++) {
        struct remote_table *const t[3] = {&s->index[i].dir, &s->index[i].tiles, &s->index[i].time};
        for (uint32_t k = 0u; k < 3u; k++) {
            t[k]->root = rec;
            t[k]->here = here;
            rec += (size_t)t[k]->pages * REMOTE_ROOT_BYTES;
            here += t[k]->pages;
        }
    }
    if (side < 0)
        memset(s->index, 0, sizeof s->index); /* as in remote_set_plain() */
    s->next = sets;
    sets = s;
    return s;
}

void remote_set_free(struct remote_set *s)
{
    if (s == NULL)
        return;
    for (struct remote_set **at = &sets; *at != NULL; at = &(*at)->next) {
        if (*at == s) {
            *at = s->next;
            break;
        }
    }
    free(s->here);
    free(s->root);
    free(s);
}
