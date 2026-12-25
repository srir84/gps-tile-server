/* mapstats.h: what the map needs to know about several .gpt2 files seen as one: how many points, their bounds, the view box
 * (the middle 90% of x and of y) and the most points in one pixel at each zoom. Notes kept with these numbers let them stay
 * exact when files come or go, as a rule without reading the other files again (step 41). */
#ifndef MAPSTATS_H
#define MAPSTATS_H

#include <stddef.h>
#include <stdint.h>

#include "build.h"
#include "geo.h"
#include "tilefile.h"

#define MAPSTATS_MAX_FILES 64u
#define MAPSTATS_BUCKETS 65536u /* the view box is exact to 1/65,536 of the world */
#define MAPSTATS_PEAKS 64u      /* pixels noted per zoom */
#define MAPSTATS_NEAR 256u      /* buckets noted around each edge of the view box */

/* The densest pixels of one zoom when every point was last read, with their points now. */
struct mapstats_zoom {
    uint64_t rest;                  /* no other pixel has more points than this */
    uint64_t pixel[MAPSTATS_PEAKS]; /* ascending; a pixel is the first 2 * (zoom + 8) bits of its points' codes */
    uint64_t count[MAPSTATS_PEAKS]; /* 0: no more pixels */
};

/* Points per bucket near one edge of the view box. */
struct mapstats_edge {
    uint64_t first;  /* the first bucket noted */
    uint64_t before; /* points in all buckets before it */
    uint64_t near[MAPSTATS_NEAR];
};

/* In a file: these numbers one after the other, each 8 bytes. */
struct mapstats_notes {
    struct mapstats_zoom zoom[GEO_MAX_ZOOM + 1];
    struct mapstats_edge edge[4]; /* left, top, right, bottom */
};
#define MAPSTATS_NOTES_WORDS (sizeof(struct mapstats_notes) / sizeof(uint64_t))
#define MAPSTATS_NOTES_SIZE 34056u

/* What a file's header says about its points, counted one by one in the order of their codes. */
struct mapstats_count {
    uint64_t last;                    /* the code before */
    uint64_t since[GEO_MAX_ZOOM + 1]; /* per zoom: the points before the pixel it is in */
    uint64_t *hist;                   /* points per bucket in x, and after these in y */
};
int mapstats_count_start(struct mapstats_count *c); /* -1: no memory */
void mapstats_count_point(struct mapstats_count *c, struct build_header *h, uint64_t code);
void mapstats_count_end(struct mapstats_count *c, struct build_header *h); /* with the view box */

/* Fills in h's view box and densest pixels from notes about h->count points. Returns 0, or 1 if the notes don't settle
 * them: too much has changed since every point was read, or they are damaged. */
int mapstats_from_notes(const struct mapstats_notes *notes, struct build_header *h);

/* Reads every point of all files. `rollup` (or NULL) must hold the same points as the files whose bits are set in `covers`,
 * and `check` (or NULL) must be true notes about all files. Returns 0, -1 (a file is damaged), -2 (no memory), -3 (another
 * rollup, or untrue notes) or MAPSTATS_UNREADABLE minus the errno (a file can't be read), with the reason in err. */
#define MAPSTATS_UNREADABLE (-1000)
int mapstats_read_all(const struct tilefile *const *files, uint32_t n, const struct tilefile *rollup, uint64_t covers,
                      const struct mapstats_notes *check, struct mapstats_notes *notes, struct build_header *h, char *err,
                      size_t err_cap);

/* The same from notes about `known_count` points: those of the files that aren't `fresh` and of the `gone` ones. Reads only
 * the fresh files and the gone ones. Returns 0, or 1 if that isn't enough: use mapstats_read_all. */
int mapstats_change(const struct tilefile *const *files, const unsigned char *fresh, uint32_t n,
                    const struct tilefile *const *gone, uint32_t gone_n, const struct mapstats_notes *known,
                    uint64_t known_count, struct mapstats_notes *notes, struct build_header *h);

/* Into how many parts the curve is cut to read all points, one thread each: 0 = as many as pay off. Only tests set it. */
extern unsigned mapstats_parts;

#endif
