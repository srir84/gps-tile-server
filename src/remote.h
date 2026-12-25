/* remote.h: files that lie on a web server and are read piece by piece (step 45; only in the browser reader, wasm/remote.c).
 * A question can't wait for a piece that isn't here yet. The piece is noted, something plausible is made up in its place, and the
 * question goes on: one run notes nearly all the pieces it needs. Its answer is thrown away. Only a run that had every piece,
 * each checked against its CRC-32, gives an answer. In the native program all of this is constant and costs nothing. */
#ifndef REMOTE_H
#define REMOTE_H

#include <stddef.h>
#include <stdint.h>

/* One table of a file's index, cut into pages (DESIGN §9.7). `root` has 12 bytes for each page: its CRC-32, and the first key in
 * it (time index: the 1-bits before it on its level). */
struct remote_table {
    const unsigned char *root;
    unsigned char *here; /* per page: 1 once its entries are real, 0 while they are estimates */
    uint64_t off;        /* where its first page lies in the sidecar */
    uint32_t pages, per_page, page_bytes; /* no pages: the whole table was read when the file was opened */
};

/* What is known about one file on a server. */
struct remote_index {
    int side;                  /* the sidecar's handle */
    uint64_t lost;             /* the run in which a page was missing: from there on, positions in this file are estimates */
    uint64_t fp1, fp2;         /* the file's fingerprint */
    const unsigned char *head;      /* the file's first 512 bytes. NULL: it has no sidecar */
    const unsigned char *time_head; /* the first 192 of its time index, if it has one */
    struct remote_table dir, tiles, time;
};

#ifdef GPSTILES_WASM
extern uint64_t remote_run;     /* the number of this run, from 1 */
extern uint32_t remote_missing; /* pieces that weren't here in this run: if there are any, its answer doesn't count */
extern uint32_t remote_damaged; /* the same for what isn't what the file or its index says */
extern int remote_enough;       /* the host wants no more pieces for now: the run ends at the next one that isn't here */

struct remote_index *remote_index_of(int handle); /* NULL: this file doesn't lie on a server */
/* Are these bytes here? If not, they are asked for: always if `sure`, else unless positions in this file are only estimates. */
int remote_have(const struct remote_index *ix, int handle, uint64_t off, uint64_t len, int sure);
uint64_t remote_page_start(const struct remote_table *t, uint32_t page);
/* The last of the pages first..first+n-1 that starts at `key` or before; `first` if none does. */
uint32_t remote_find(const struct remote_table *t, uint32_t first, uint32_t n, uint64_t key);
/* A page's bytes, checked, until the next call. NULL: they aren't here yet, or are damaged. */
const unsigned char *remote_page(struct remote_index *ix, const struct remote_table *t, uint32_t page);
void remote_bad_page(struct remote_index *ix, const struct remote_table *t, uint32_t page);
/* These bytes came, but aren't what the index says. If the file lies on a server, they are fetched again. */
void remote_wrong(int handle, uint64_t off, uint64_t len);
/* Changes with each piece that is missing or wrong. What is found meanwhile is no verdict about the file. */
uint64_t remote_noted(void);
#else
#define remote_missing 0u
#define remote_noted() 0u
#define remote_index_of(handle) ((struct remote_index *)NULL)
#define remote_wrong(handle, off, len) ((void)(handle), (void)(off), (void)(len))
#endif

#endif
