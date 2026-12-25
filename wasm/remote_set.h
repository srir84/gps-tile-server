/* remote_set.h: the sidecar of a dataset that lies on a server, as the browser reader opens it (step 45, DESIGN §9.7).
 *
 *   header  512 bytes  GPSSIDE1, what it belongs to, where its sections are
 *   MANI               a copy of the .gpsm, if it belongs to one
 *   ROOT               for each file: its fingerprint, its header, and a CRC-32 and a first key for each page
 *   HIST               three histograms of all points over time: the page's timeline
 *   ZSET               only if there are any: the sets of zones for which each of the files has a table beside it (step 48)
 *   PAGE               the pages: entries of the files' directories, pyramid indexes and time indexes */
#ifndef REMOTE_SET_H
#define REMOTE_SET_H

#include <stddef.h>
#include <stdint.h>

#include "remote.h"

#define REMOTE_MAGIC "GPSSIDE1"
#define REMOTE_VERSION 1u
#define REMOTE_HEADER_BYTES 512u
#define REMOTE_FILE_BYTES 64u          /* one file's record in the root */
#define REMOTE_ROOT_BYTES 12u          /* one page's record in the root */
#define REMOTE_MAX_ROOT (4u << 20)     /* all that is before the pages */
#define REMOTE_MAX_PAGE (1u << 20)
#define REMOTE_MAX_FILES 65u
#define REMOTE_HIST_BYTES (8u * (64u + 128u + 256u)) /* a count for each bin of the three */
#define REMOTE_ZONES_BYTES 64u         /* one set of zones */
#define REMOTE_MAX_ZONES 64u

struct remote_section {
    uint64_t off, bytes;
    uint32_t crc;
};

struct remote_header {
    uint64_t fp1, fp2, count, parent_size, size;
    int is_manifest;
    struct remote_section mani, root, hist, zset, page;
};

struct remote_zones { /* a set of zones */
    char name[33];
    uint64_t fp1, fp2;
    uint32_t count, bytes; /* how many zones, and their .gpzone's size */
};

struct remote_set {
    struct remote_set *next;
    unsigned char *root, *here; /* root: ROOT, then HIST and ZSET */
    const unsigned char *hist;  /* NULL: the points have no times, or there is no sidecar */
    const unsigned char *zones;
    uint32_t zone_sets;
    uint32_t files;
    int handles[REMOTE_MAX_FILES];
    struct remote_index index[REMOTE_MAX_FILES];
};

int remote_parse_header(const unsigned char *buf, size_t len, struct remote_header *h, char *err, size_t cap);
/* buf: the sidecar from its start to its pages. head: the first 512 bytes of the .gpt2 or .gpsm that it is to belong to. From here
 * on remote_index_of(handles[i]) finds file i's index. side: -1 if the pages are of no use: then only the histograms and the zones
 * come from the sidecar, and the files' whole indexes are read when they are opened. */
struct remote_set *remote_set_new(const unsigned char *buf, size_t len, int side, const unsigned char *head, const int *handles,
                                  uint32_t files, char *err, size_t cap);
/* Files without a sidecar: their whole indexes are read when they are opened. */
struct remote_set *remote_set_plain(const int *handles, uint32_t files);
/* How many points are in each of the 64, 128 or 256 bins. Returns their sum: all of the dataset's points. */
uint64_t remote_hist(const struct remote_set *s, uint32_t bins, uint64_t *counts);
/* What the sidecar says about the i-th of its zone_sets, which are in the order of their names. */
struct remote_zones remote_zones_of(const struct remote_set *s, uint32_t i);
void remote_set_free(struct remote_set *s);

#endif
