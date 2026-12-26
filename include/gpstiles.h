/* gpstiles.h: exact questions to .gpt2 and .gpsm files, inside your own program (libgpstiles, ABI 1).
 *
 *     gpstiles_dataset *ships;
 *     gpstiles_error err;
 *     if (gpstiles_open("ships.gpsm", NULL, &ships, &err) != GPSTILES_OK)
 *         return fprintf(stderr, "%s\n", err.message), 1;
 *     gpstiles_where where = {.struct_size = sizeof where, .use = GPSTILES_WHERE_BBOX | GPSTILES_WHERE_TIME};
 *     where.west = -74.3, where.south = 40.4, where.east = -73.7, where.north = 40.9;
 *     where.t0 = 1672531200, where.t1 = 1672617599;
 *     uint64_t n;
 *     if (gpstiles_count(ships, &where, &n, &err) == GPSTILES_OK)
 *         printf("%" PRIu64 " positions\n", n);
 *     gpstiles_close(ships);
 *
 * What holds for every function
 *   Exact     The answers about a file that passes gpstiles_verify() are exact. A question that needs more work than allowed
 *             gets GPSTILES_ERR_LIMIT, never an estimate or a part of the answer.
 *   Checked   Every block an answer is made from has had its CRC-32 checked. A damaged one gives GPSTILES_ERR_CORRUPT.
 *   Snapshot  A dataset shows the files as they were when it was opened, also while a .gpsm gets new segments or another file
 *             is renamed over it. Open it again to see the new data: gpstiles_options.known.
 *   Threads   Any number of threads can use a dataset or a cache at once. A scan handle is used by one thread at a time; each
 *             further thread gets its own with gpstiles_scan_fork(). Close or release a handle, of any kind, when no other
 *             call with it is running or still to come. A thread that may cancel a scan at any time therefore has its own
 *             handle, too.
 *   Guest     The library starts no threads, installs no signal or exit handlers, prints nothing, and never calls exit() or
 *             abort(). When everything is closed, and every batch and schema of an Arrow stream released, it has left nothing
 *             behind in your threads, and dlclose() is safe. 128 KiB of stack are enough. Don't pthread_cancel() a thread while
 *             it is in here. A child process after fork() doesn't use what its parent opened, but opens it again; if the parent
 *             had several threads, POSIX allows that only after exec().
 *   Errors    Functions return GPSTILES_OK (0) or a positive code if they succeed. If not, they return a negative one, and fill
 *             *err if err isn't NULL. Later versions may have more codes: every negative number is a failure. Results are
 *             written only on success (but a batch's columns may hold anything after a failure), and a handle that would have
 *             been created is NULL. err->message is for people: UTF-8 without control characters, in words that may change.
 *             errno means nothing here.
 *   Structs   Set struct_size to sizeof the struct and the rest to 0 ({.struct_size = sizeof x} does both). Programs built with
 *             this header work with every later library of ABI 1. A wish that the library doesn't know (a bit of `use`, a
 *             reserved field, a longer struct with something in it) gives GPSTILES_ERR_UNSUPPORTED. No struct has a gap
 *             between or after its fields, or ever will; none will have more than 4,096 bytes; and gpstiles_error, which has
 *             no struct_size, stays as it is.
 *   Pointers  Your strings, structs and arrays are read during the call only.
 *
 * Places are WGS84 degrees. A point is stored as a pair of 32-bit world units, squares of the Web Mercator map about 1 cm wide:
 * x = floor((lon + 180) / 360 * 2^32) and y = floor((1 - asinh(tan(lat * pi / 180)) / pi) / 2 * 2^32), which grows to the
 * south; both are at most 2^32 - 1. The map ends at the latitudes +-GPSTILES_MAX_LAT, which belong to its first and last row of
 * units: a box or polygon beyond them, also one to the pole, is refused. Longitude 180 is the last unit for a box or a polygon;
 * a point there is stored as -180, the first.
 * Times are Unix seconds (UTC). A file made with --seconds keeps them as they are; any other one has them rounded down to its
 * time step. "time" below always means the stored time. Every one of them is time_min + k * time_step (gpstiles_info).
 * For 64-bit POSIX systems. */
#ifndef GPSTILES_H
#define GPSTILES_H

#include <stddef.h>
#include <stdint.h>

#if UINTPTR_MAX != UINT64_MAX
#error "libgpstiles needs a 64-bit system"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#ifndef GPSTILES_API
#define GPSTILES_API
#endif

#define GPSTILES_ABI_VERSION 1
#define GPSTILES_MAX_LAT 85.05112877980659

enum {
    GPSTILES_OK = 0,
    GPSTILES_DONE = 1,             /* gpstiles_scan_next: no more rows */
    GPSTILES_ERR_ARGUMENT = -1,    /* the call is wrong: err->message says what */
    GPSTILES_ERR_IO = -2,          /* can't open or read a file: err->system_error is its errno */
    GPSTILES_ERR_CORRUPT = -3,     /* not a gpstiles file, cut short, or a wrong checksum */
    GPSTILES_ERR_UNSUPPORTED = -4, /* the file has, or the call asks for, something that this library doesn't know */
    GPSTILES_ERR_MEMORY = -5,
    /* The exact answer needs more work than allowed. A polygon gets more with gpstiles_where.effort. A box is refused only by
     * histograms, quantiles and scans, and only if its edges cut the points into more than 4,194,304 runs: ask for its
     * parts. */
    GPSTILES_ERR_LIMIT = -6,
    GPSTILES_ERR_NO_TIME = -7,     /* a question about time, and the points have none */
    GPSTILES_ERR_CANCELLED = -8    /* gpstiles_scan_cancel() */
};

typedef struct gpstiles_error {
    int32_t code;
    int32_t system_error;
    char message[248];
} gpstiles_error;

typedef struct gpstiles_cache gpstiles_cache;
typedef struct gpstiles_dataset gpstiles_dataset;
typedef struct gpstiles_scan gpstiles_scan;

/* The library's version, such as "3.1.0" (a text that is there as long as the library is loaded), and its ABI: the
 * GPSTILES_ABI_VERSION it was built with. */
GPSTILES_API const char *gpstiles_version(void);
GPSTILES_API uint32_t gpstiles_abi_version(void);

/* ---- Opening ---- */

/* A cache of checked blocks that several datasets share, so that together they stay within one limit (1 MiB to 4 GiB). It
 * lives until it is released and every dataset that uses it is closed. */
GPSTILES_API int gpstiles_cache_create(uint64_t bytes, gpstiles_cache **out, gpstiles_error *err);
GPSTILES_API void gpstiles_cache_release(gpstiles_cache *cache); /* NULL does nothing */

typedef struct gpstiles_options {
    uint32_t struct_size;
    uint32_t reserved;
    /* Of the dataset's own cache; 0 = 64 MiB. Reading the times of many rows is up to ten times faster if it has 4 KiB for each
     * step of the time index from time_min to time_max; 256 MiB are always enough. */
    uint64_t cache_bytes;
    gpstiles_cache *cache; /* or this shared one; then cache_bytes must be 0 */
    /* To look for new data: a dataset that is open. If `path` still leads to its file, nothing is read, and *out is the same
     * dataset, which then has to be closed once more. Costs a few microseconds. */
    gpstiles_dataset *known;
} gpstiles_options;

/* Opens a .gpt2 or .gpsm file. Checks its directory, not its points: see gpstiles_verify(). `options` may be NULL. The files
 * of a .gpsm lie beside it, so it can't be opened by the name of a symbolic link. */
GPSTILES_API int gpstiles_open(const char *path, const gpstiles_options *options, gpstiles_dataset **out, gpstiles_error *err);
/* Scans of the dataset may still be open: the files close with the last of them. NULL does nothing. */
GPSTILES_API void gpstiles_close(gpstiles_dataset *ds);
/* Reads the dataset from end to end and checks everything: each checksum, the order of the points, all statistics. Takes about
 * a second for ten million points. */
GPSTILES_API int gpstiles_verify(gpstiles_dataset *ds, gpstiles_error *err);

typedef struct gpstiles_info {
    uint32_t struct_size;  /* out: how much of the struct this library has filled */
    uint32_t has_time;     /* 1 if the points have times; without points, 0 */
    uint64_t points;
    uint64_t bytes;        /* of its .gpt2 files together, also of a .gpsm's rollup */
    double west, south, east, north; /* the outermost points, as a scan gives them; all 0 without any */
    int64_t time_min, time_max;      /* the first and the last time; 0 without times */
    uint32_t time_step;    /* seconds; 1 if the file keeps every second, 0 without times */
    uint32_t segments;     /* of a .gpsm; 1 for a .gpt2 */
    uint64_t generation;   /* of a .gpsm: it grows with every change; 0 for a .gpt2 */
    /* 32 hexadecimal digits: other data has other ones. The only thing here that takes time, 5 ms for a billion points. You can
     * do without: set struct_size to offsetof(gpstiles_info, fingerprint). */
    char fingerprint[40];
} gpstiles_info;

GPSTILES_API int gpstiles_get_info(gpstiles_dataset *ds, gpstiles_info *info, gpstiles_error *err);

/* ---- Questions ---- */

/* Which points. `use` says which of the fields count; with none, or with NULL for the whole struct, it is all points. */
enum {
    /* West..east and south..north, in world units with both ends included. west <= east, south <= north. The middle of a unit
     * on the edge, which is what a scan returns, can lie half a unit outside. */
    GPSTILES_WHERE_BBOX = 1,
    /* 3 to 64 corners, joined by straight lines on the map; the first may be repeated at the end. The corners are taken to
     * their world units, and a point counts if it is inside or exactly on a side. Sides must not cross or touch, three corners
     * in a row not lie on one line, and the whole not be wider than 180 degrees. Not with BBOX. */
    GPSTILES_WHERE_POLYGON = 2,
    /* t0 <= time <= t1. If t0 > t1, that is no point. */
    GPSTILES_WHERE_TIME = 4
};

typedef struct gpstiles_where {
    uint32_t struct_size;
    uint32_t use;
    double west, south, east, north;
    const double *corners; /* lon, lat, lon, lat, ... */
    uint32_t corner_count;
    uint32_t effort;       /* for a polygon. 0 or 1: the limits of `gpstiles serve`. n up to 1,000: n times as much work */
    int64_t t0, t1;
} gpstiles_where;

GPSTILES_API int gpstiles_count(gpstiles_dataset *ds, const gpstiles_where *where, uint64_t *count, gpstiles_error *err);

/* counts[i] = the points with edges[i] <= time < edges[i + 1], for i < edge_count - 1. The edges are 2 to 4,097 times of your
 * choice, each later than the one before: hours, days, months, shifts. */
GPSTILES_API int gpstiles_time_histogram(gpstiles_dataset *ds, const gpstiles_where *where, const int64_t *edges,
                                         uint32_t edge_count, uint64_t *counts, gpstiles_error *err);

/* times[i] = the k-th earliest time of the *count points, with k = max(1, ceil(n * (q[i] - 2^-50))) for n points: the first time
 * that at least a share q[i] of them has reached. SQL calls it percentile_disc, DuckDB quantile_disc. (A double can't hold 0.55
 * exactly; thanks to the 2^-50 it is the 55th of 100 points, not the 56th.) 1 to 256 shares from 0 to 1, in any order. If
 * *count is 0, the times aren't written. */
GPSTILES_API int gpstiles_time_quantiles(gpstiles_dataset *ds, const gpstiles_where *where, const double *q, uint32_t q_count,
                                         int64_t *times, uint64_t *count, gpstiles_error *err);

/* The 256 x 256 cells of map tile zoom/x/y (zoom 0 to 24; x, y < 2^zoom, y from the north), row by row, into counts[65536],
 * and their sum. `where` may only use the time. */
GPSTILES_API int gpstiles_tile_counts(gpstiles_dataset *ds, uint32_t zoom, uint32_t x, uint32_t y, const gpstiles_where *where,
                                      uint64_t *counts, uint64_t *total, gpstiles_error *err);

/* ---- Rows ---- */

/* Your arrays for `capacity` rows each; NULL for a column you don't need. They may be others at every call. */
typedef struct gpstiles_batch {
    uint32_t struct_size;
    uint32_t capacity;     /* at least 1; from 2,048 on it is fast. A batch can be shorter, also in the middle of a scan */
    double *lon, *lat;     /* the middle of the point's world unit */
    uint32_t *x, *y;       /* the world unit itself */
    int64_t *time;
    uint64_t *row;         /* the point's number in the dataset, 0 to points - 1: the same in every scan of a dataset */
    uint32_t rows;         /* out: rows written */
    uint32_t reserved;
    uint64_t first_row;    /* out: the first one's number. A handle's numbers grow from row to row, and no other batch has any
                            * between those of this one: sorted by first_row, all batches are in the dataset's order */
} gpstiles_batch;

/* Starts a scan of all points of `where`; *rows_at_most (if not NULL): no more rows than this will come. If the question needs
 * too much work, this call says so (GPSTILES_ERR_LIMIT): a scan that has started gives every row, however many. It remembers
 * 16 bytes for each 4,096 points, and for each run of points that the edges of the place cut out. */
GPSTILES_API int gpstiles_scan_open(gpstiles_dataset *ds, const gpstiles_where *where, gpstiles_scan **out,
                                    uint64_t *rows_at_most, gpstiles_error *err);
/* Another handle of the same scan, for another thread: together they give every row exactly once. Any thread may call it, also
 * while the handle is in use. */
GPSTILES_API int gpstiles_scan_fork(gpstiles_scan *scan, gpstiles_scan **out, gpstiles_error *err);
/* Writes the next rows. GPSTILES_OK: at least one. GPSTILES_DONE: this handle has no more (rows = 0); the scan is complete when
 * every handle that was asked for rows has said so. A wrong call (GPSTILES_ERR_ARGUMENT, _UNSUPPORTED, _NO_TIME) changes
 * nothing. Any other error ends the scan: every right call with one of its handles gives that error from then on. The rows that
 * they have given are a part of the answer, nobody knows which: throw them away. */
GPSTILES_API int gpstiles_scan_next(gpstiles_scan *scan, gpstiles_batch *batch, gpstiles_error *err);
/* Ends the scan for all its handles: they give GPSTILES_ERR_CANCELLED, soon also in a call that is running. Any thread, also
 * while the handle is in use, but not a signal handler: that only sets a flag of yours. Nothing else can be cancelled. */
GPSTILES_API void gpstiles_scan_cancel(gpstiles_scan *scan);
/* Closes one handle. Before its first rows or after GPSTILES_DONE, that is all. In between, it may have taken rows that no
 * other handle can give: then the scan is cancelled. NULL does nothing. */
GPSTILES_API void gpstiles_scan_close(gpstiles_scan *scan);

/* ---- Rows for Apache Arrow ---- */

/* The columns of a stream, in this order. None has nulls. */
enum {
    GPSTILES_COLUMN_LON = 1,      /* lon: float64 */
    GPSTILES_COLUMN_LAT = 2,      /* lat: float64 */
    GPSTILES_COLUMN_TIME = 4,     /* time: timestamp[s, UTC]. The field's metadata "gpstiles:time_step" is gpstiles_info's
                                   * time_step */
    GPSTILES_COLUMN_X = 8,        /* x: uint32 */
    GPSTILES_COLUMN_Y = 16,       /* y: uint32 */
    GPSTILES_COLUMN_ROW = 32,     /* row: uint64 */
    GPSTILES_COLUMN_GEOMETRY = 64 /* geometry: geoarrow.point in OGC:CRS84, a struct of x (lon) and y (lat), both float64 */
};

struct ArrowArrayStream; /* as in https://arrow.apache.org/docs/format/CStreamInterface.html */

/* Makes a scan handle a stream of record batches, for everything that reads Arrow's C interface: pyarrow, Polars, DuckDB, R and
 * others. From then on the handle is the stream's: don't use or close it, out->release() does that, and like
 * gpstiles_scan_close() it cancels the scan for the other handles if it comes in the middle. To cancel the scan yourself, fork
 * another handle first. If this call fails, the handle is still yours, and out->release is NULL.
 * rows_per_batch is up to 16,777,216, or 0 for 65,536. All batches but a stream's last one have so many rows, and a batch has
 * memory for as many while it is filled, or for all that are left. Handles of one scan can be streams at the same time, in
 * several threads: together they give every row once, and each one's numbers (row) grow. The answer is complete when all of them
 * have come to their end without an error: one alone doesn't know what happens to the others.
 * get_next() gives an errno, such as ENOMEM, EIO or ECANCELED, and get_last_error() the text. As with gpstiles_scan_next(), that
 * is the end of the scan for all its handles, and the rows that came before are a part of the answer: throw them away.
 * A batch has its own memory, one piece for all its columns, which stays as long as somebody keeps one of them. It and the
 * schema live on when the stream and the dataset are closed. But they are released by the library's code, so it must stay
 * loaded until then. Any thread may do that. */
GPSTILES_API int gpstiles_scan_to_arrow(gpstiles_scan *scan, uint32_t columns, uint32_t rows_per_batch,
                                        struct ArrowArrayStream *out, gpstiles_error *err);

#ifdef __cplusplus
}
#endif
#endif
