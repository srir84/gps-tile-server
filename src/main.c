/* gpstiles: command-line entry point. Commands are added step by step (DESIGN §9.1).
 * Exit codes: 0 = ok, 1 = a file can't be read or written, 2 = usage error (unknown command,
 * bad arguments). Errors are one line on stderr. */
#define _POSIX_C_SOURCE 200809L /* stat, openat, fdopen with -std=c11 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "area.h"
#include "build.h"
#include "cache.h"
#include "cli.h"
#include "demo.h"
#include "geo.h"
#include "import.h"
#include "manifest.h"
#include "measure.h"
#include "pts.h"
#include "render.h"
#include "server.h"
#include "tempfile.h"
#include "threadctx.h"
#include "tilefile.h"
#include "tracks.h"
#include "values.h"
#include "verify.h"
#include "version.h"
#include "sys.h"
#include "zones.h"
#include "ztable.h"

#ifndef GPSTILES_VERSION
#define GPSTILES_VERSION "2.3.1-dev"
#endif

/* gpstiles where LON LAT --zoom Z: prints the tile zoom/x/y containing the place (DESIGN §9.1). */
static int cmd_where(struct options *o)
{
    const char *const lon_text = o->args[0], *const lat_text = o->args[1];
    double lon, lat;
    if (import_parse_number(lon_text, strlen(lon_text), &lon) != 0 || !geo_valid_lon(lon))
        return bad_argument("longitude", lon_text, "want a number from -180 to 180");
    if (import_parse_number(lat_text, strlen(lat_text), &lat) != 0 || !geo_valid_lat(lat))
        return bad_argument("latitude", lat_text, "want a number from -85.05112877980659 to 85.05112877980659");
    const struct geo_tile tile = geo_tile_of(geo_code(geo_world_x(lon), geo_world_y(lat)), (unsigned)o->number[OPT_ZOOM]);
    printf("%u/%" PRIu32 "/%" PRIu32 "\n", tile.zoom, tile.x, tile.y);
    return 0;
}

static int ascii_eq_ci(const char *a, const char *b)
{
    for (; *a != '\0' && *b != '\0'; a++, b++) {
        unsigned char ca = (unsigned char)*a, cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z')
            ca = (unsigned char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z')
            cb = (unsigned char)(cb + ('a' - 'A'));
        if (ca != cb)
            return 0;
    }
    return *a == *b;
}

/* Reads one '\n'-terminated header line (up to cap - 1 bytes) from an open stream.
 * Returns 0 on success with *len_out set, 1 on EOF (empty), -1 on oversized header, or -2 on I/O error. */
static int read_header_line(FILE *in, char *buf, size_t cap, size_t *len_out)
{
    size_t n = 0;
    errno = 0;
    for (;;) {
        int c = fgetc(in);
        if (c == EOF) {
            if (sys_ferror(in))
                return -2;
            if (n == 0)
                return 1;
            break;
        }
        if (c == '\n')
            break;
        if (n >= cap - 1u)
            return -1;
        buf[n++] = (char)c;
    }
    buf[n] = '\0';
    *len_out = n;
    return 0;
}

struct import_names {
    const char *lon_name;
    const char *lat_name;
    const char *time_name;
    const char *value_name[COLUMNS_MOST]; /* of struct import_values */
};

struct tty_progress {
    int enabled;
    int shown;
    struct timespec start;
    struct timespec last;
};

static double mono_elapsed_sec(const struct timespec *a, const struct timespec *b)
{
    return (double)(b->tv_sec - a->tv_sec) + (double)(b->tv_nsec - a->tv_nsec) * 1e-9;
}

static void tty_progress_init(struct tty_progress *p)
{
    memset(p, 0, sizeof *p);
    p->enabled = isatty(STDERR_FILENO) != 0;
    if (p->enabled) {
        clock_gettime(CLOCK_MONOTONIC, &p->start);
        p->last = p->start;
    }
}

static void on_import_progress(uint64_t rows, uint64_t imported, void *uctx)
{
    struct tty_progress *p = uctx;
    if (!p->enabled)
        return;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (mono_elapsed_sec(&p->last, &now) < 0.25)
        return;
    p->last = now;
    p->shown = 1;
    fprintf(stderr, "\rgpstiles import: %" PRIu64 " rows (%" PRIu64 " kept, %.1fs)...",
            rows, imported, mono_elapsed_sec(&p->start, &now));
}

static void tty_progress_clear(struct tty_progress *p)
{
    if (p->shown) {
        fputs("\r\033[K", stderr);
        p->shown = 0;
    }
}

/* 1 if both paths name the same existing file, so writing one would wipe out the other. */
static int same_file(const char *a, const char *b)
{
    struct stat sa, sb;
    return stat(a, &sa) == 0 && stat(b, &sb) == 0 && sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

/* 1 if input `a` and `out_name` inside pinned directory `dir_fd` name the same existing file. */
static int same_file_at(const char *a, int dir_fd, const char *out_name)
{
    struct stat sa, sb;
    return stat(a, &sa) == 0 && fstatat(dir_fd, out_name, &sb, 0) == 0 && sa.st_dev == sb.st_dev &&
           sa.st_ino == sb.st_ino;
}

/* The name of the column that option k tells, or NULL: it is a number, or nothing. */
static const char *column_name(const struct options *o, enum option k)
{
    return o->number[k] == 0u ? o->text[k] : NULL;
}

/* 1 if a column is to be found by its name in the header row. */
static int any_name(const struct import_names *names)
{
    int any = names->lon_name != NULL || names->lat_name != NULL || names->time_name != NULL;
    for (unsigned k = 0u; k < COLUMNS_MOST; k++)
        any |= names->value_name[k] != NULL;
    return any;
}

/* Imports every file into `out`. Returns 0, 1 on file I/O error, or 2 on header column mismatch. */
static int import_files(char **files, int count, const char *out_path, FILE *out,
                        const struct import_options *options, const struct import_names *names, struct import_values *values,
                        struct import_counts *counts, struct import_diag *diag, const char **first_malformed_file)
{
    int any_named = any_name(names);
    char *hdr_buf = any_named ? sys_malloc(IMPORT_MAX_LINE + 1u) : NULL;
    if (any_named && hdr_buf == NULL) {
        return say(1, "out of memory");
    }
    int rc = 0;
    for (int i = 0; i < count; i++) {
        FILE *in = fopen(files[i], "rb");
        if (in == NULL) {
            rc = file_error(files[i], strerror(errno));
            break;
        }
        int is_reg = 0;
        struct stat ist;
        if (fstat(fileno(in), &ist) == 0 && S_ISREG(ist.st_mode))
            is_reg = 1;
        struct import_options fopt = *options;
        uint64_t line_offset = 0;
        if (any_named) {
            struct {
                const char *opt;
                const char *name;
                unsigned *dst;
            } lookups[3u + COLUMNS_MOST] = {
                {"--lon-col", names->lon_name, &fopt.lon_col},
                {"--lat-col", names->lat_name, &fopt.lat_col},
                {"--time-col", names->time_name, &fopt.time_col},
            };
            const unsigned all = 3u + (values != NULL ? values->columns.n : 0u);
            for (unsigned k = 3u; k < all; k++) {
                lookups[k].opt = values->columns.c[k - 3u].category ? "--category" : "--value";
                lookups[k].name = names->value_name[k - 3u];
                lookups[k].dst = &values->col[k - 3u];
            }
            size_t hlen = 0;
            int hrc = read_header_line(in, hdr_buf, IMPORT_MAX_LINE + 1u, &hlen);
            if (hrc != 0) {
                int herr = errno != 0 ? errno : EIO;
                unsigned k = 0u;
                while (lookups[k].name == NULL)
                    k++;
                sys_fclose(in);
                rc = hrc == -2 ? file_error(files[i], strerror(herr))
                               : bad_argument(lookups[k].opt, lookups[k].name,
                                              hrc < 0 ? "header row exceeds maximum line length" : "empty file has no header row");
                break;
            }
            for (unsigned k = 0u; k < all; k++) {
                if (lookups[k].name == NULL)
                    continue;
                int col = import_find_header_col(hdr_buf, hlen, fopt.delim, lookups[k].name);
                if (col <= 0) {
                    sys_fclose(in);
                    rc = bad_argument(lookups[k].opt, lookups[k].name,
                                      col < 0 ? "duplicate or malformed header column" : "not found in header");
                    goto out_loop;
                }
                *lookups[k].dst = (unsigned)col;
            }
            if (fopt.lon_col == fopt.lat_col) {
                sys_fclose(in);
                rc = say(2, "--lon-col and --lat-col resolved to the same header column");
                break;
            }
            if (fopt.time_col != 0 && (fopt.time_col == fopt.lon_col || fopt.time_col == fopt.lat_col)) {
                sys_fclose(in);
                rc = say(2, "--time-col resolved to the same header column as coordinates");
                break;
            }
            fopt.skip = fopt.skip > 1 ? fopt.skip - 1 : 0;
            line_offset = 1;
        }
        struct import_diag fdiag = {0, diag != NULL ? diag->on_progress : NULL,
                                    diag != NULL ? diag->progress_ctx : NULL};
        errno = 0;
        int status = import_stream_values(in, out, &fopt, values, counts, &fdiag);
        int error = errno != 0 ? errno : EIO;
        int read_failed = sys_ferror(in);
        int size_mismatch = 0;
        if (status == 0 && is_reg) {
            /* Guard against premature EOF or concurrent truncation silently publishing an
             * empty/partial .pts over an existing destination (matching cmd_build, step 32). */
            off_t consumed = ftello(in);
            struct stat ist_after;
            if (consumed < 0 || consumed != ist.st_size || fstat(fileno(in), &ist_after) != 0 ||
                ist_after.st_size != ist.st_size) {
                status = -1;
                read_failed = 1;
                size_mismatch = 1;
            }
        }
        sys_fclose(in);
        if (diag != NULL && diag->first_malformed_line == 0 && fdiag.first_malformed_line > 0) {
            diag->first_malformed_line = fdiag.first_malformed_line + line_offset;
            if (first_malformed_file != NULL)
                *first_malformed_file = files[i];
        }
        if (status != 0 && values != NULL && values->full != NULL) {
            char reason[200];
            snprintf(reason, sizeof reason, "column %s has more than %u different names: --category NAME=COLUMN:MOST allows up to %u",
                     values->full->name, (unsigned)values->full->most, COLUMN_NAMES);
            rc = file_error(files[i], reason);
            break;
        }
        if (status != 0) {
            rc = file_error(read_failed ? files[i] : out_path,
                            size_mismatch ? "premature EOF or input changed size while reading" : strerror(error));
            break;
        }
    }
out_loop:
    free(hdr_buf);
    return rc;
}

/* Reads the names of raw records' categories. Returns 0, or 1 after telling what is wrong. */
static int read_names(const char *path, struct import_values *values)
{
    char why[200];
    FILE *const in = fopen(path, "rb");
    if (in == NULL)
        return file_error(path, strerror(errno));
    const int rc = import_read_names(in, values, why, sizeof why);
    sys_fclose(in);
    return rc != 0 ? file_error(path, why) : 0;
}

/* The folder part of a path ("." if it has none), to free. NULL if out of memory. */
static char *folder_of(const char *path)
{
    const char *slash = strrchr(path, '/');
    if (slash == NULL)
        return sys_strdup(".");
    size_t length = slash == path ? 1 : (size_t)(slash - path);
    char *folder = sys_malloc(length + 1);
    if (folder != NULL) {
        memcpy(folder, path, length);
        folder[length] = '\0';
    }
    return folder;
}

/* Prints that a temp file couldn't be removed and must be deleted by hand. */
static void left_behind(const char *path, int error)
{
    char reason[160];
    snprintf(reason, sizeof reason, "left behind, delete it by hand (%s)", strerror(error));
    file_error(path, reason);
}

/* Syncs fd to storage with POSIX fsync(2), retrying only on EINTR (never on a real I/O error:
 * Linux clears write-back errors after reporting them once). */
static int sync_fd(int fd)
{
    int status;
    while ((status = sys_fsync(fd)) != 0 && errno == EINTR)
        ;
    return status;
}

/* 1 if errno from fsync on a directory means the filesystem doesn't support syncing directories.
 * EROFS (forced read-only remount on journal abort) and EBADF are treated as real errors. */
static int dir_sync_unsupported(int error)
{
#if defined(EOPNOTSUPP) && EOPNOTSUPP != ENOTSUP
    return error == EINVAL || error == ENOTSUP || error == EOPNOTSUPP;
#else
    return error == EINVAL || error == ENOTSUP;
#endif
}

struct temp_output {
    FILE *fp;
    int dir_fd;
    char *tmp_path;       /* full PATH.tmp-XXXXXX, owned (to free), used in left_behind() diagnostics */
    const char *tmp_name; /* basename inside dir_fd (points into tmp_path) */
    const char *out_name; /* basename of out_path inside dir_fd (points into out_path) */
};

/* Opens the parent directory of `path` upfront and creates a new temp file inside it via openat
 * (PATH.tmp-XXXXXX) with the permissions of the existing file it will replace (following symlinks
 * through the pinned parent so replacing a symlink to a private file preserves its mode), or the
 * usual permissions for a new file. Refuses folders (including symlinks to folders) and the files of
 * a manifest upfront before any work starts. Returns 0 and fills *out, or returns -1 after printing why. */
static int open_temp_beside(const char *path, struct temp_output *out)
{
    static const char suffix[] = ".tmp-XXXXXX";
    memset(out, 0, sizeof *out);
    out->dir_fd = -1;

    size_t length = strlen(path);
    const char *slash = strrchr(path, '/');
    const char *base = slash != NULL ? slash + 1 : path;
    if (length == 0 || path[length - 1] == '/' || strcmp(base, ".") == 0 || strcmp(base, "..") == 0) {
        file_error(path, "is a folder (-o wants a file name)");
        return -1;
    }
    char *dir = folder_of(path);
    if (dir == NULL) {
        file_error(path, strerror(ENOMEM));
        return -1;
    }
    int dir_fd;
    while ((dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0 && errno == EINTR)
        ;
    if (dir_fd < 0) {
        char reason[160];
        snprintf(reason, sizeof reason, "can't open output folder (%s)", strerror(errno));
        free(dir);
        file_error(path, reason);
        return -1;
    }
    free(dir);

    struct stat old;
    int have_old = 0;
    if (fstatat(dir_fd, base, &old, 0) == 0) {
        if (S_ISDIR(old.st_mode)) {
            close(dir_fd);
            file_error(path, "is a folder (-o wants a file name)");
            return -1;
        }
        have_old = 1;
    } else if (errno != ENOENT) {
        int err = errno;
        close(dir_fd);
        file_error(path, strerror(err));
        return -1;
    }
    char why[192] = "";
    if (manifest_refuses_output(dir_fd, base, why, sizeof why) != 0) {
        close(dir_fd);
        file_error(path, why);
        return -1;
    }
    mode_t mask = umask(0);
    umask(mask);
    mode_t mode = have_old ? old.st_mode & 07777 : 0666 & ~mask; /* never widen access */

    char *tmp_path = sys_malloc(length + sizeof suffix);
    if (tmp_path == NULL) {
        close(dir_fd);
        file_error(path, strerror(ENOMEM));
        return -1;
    }
    memcpy(tmp_path, path, length);
    memcpy(tmp_path + length, suffix, sizeof suffix);
    const char *tmp_name = tmp_path + (size_t)(base - path);
    char *xs = tmp_path + length + 5; /* points at "XXXXXX" */

    temp_handle_signals();
    int fd = temp_create(dir_fd, tmp_name, xs);

    FILE *f = NULL;
    int error = errno;
    if (fd >= 0) {
        if (fchmod(fd, mode) == 0)
            f = sys_fdopen(fd, "w+b");
        if (f == NULL)
            error = errno;
    }
    if (f == NULL) {
        int unlink_err = 0;
        if (fd >= 0) {
            close(fd);
            if (unlinkat(dir_fd, tmp_name, 0) != 0)
                unlink_err = errno;
        }
        close(dir_fd);
        file_error(path, strerror(error));
        if (unlink_err != 0)
            left_behind(tmp_path, unlink_err);
        free(tmp_path);
        return -1;
    }
    out->fp = f;
    out->dir_fd = dir_fd;
    out->tmp_path = tmp_path;
    out->tmp_name = tmp_name;
    out->out_name = base;
    return 0;
}

/* Flushes, fsyncs and closes the temp output `tmp->fp`. On a prior error (status != 0), skips
 * flush/sync and only closes `tmp->fp`. Always closes `tmp->fp` exactly once. Returns the status. */
static int close_temp(struct temp_output *tmp, const char *out_path, int status)
{
    if (status == 0) {
        errno = 0;
        if (sys_fflush(tmp->fp) != 0 || sync_fd(fileno(tmp->fp)) != 0)
            status = file_error(out_path, strerror(errno != 0 ? errno : EIO));
    }
    errno = 0;
    if (sys_fclose(tmp->fp) != 0 && status == 0)
        status = file_error(out_path, strerror(errno != 0 ? errno : EIO));
    tmp->fp = NULL;
    return status;
}

/* Atomically renames the temp output into place via renameat if status is 0 and syncs its parent
 * directory fd, else removes it via unlinkat. Doesn't replace a file that a manifest needs by now.
 * Always closes tmp->dir_fd and frees tmp->tmp_path. Returns the final status. */
static int finish_temp(struct temp_output *tmp, const char *out_path, int status)
{
    int renamed = 0;
    char why[192] = "";
    if (status == 0 && manifest_refuses_output(tmp->dir_fd, tmp->out_name, why, sizeof why) != 0) {
        status = file_error(out_path, why);
    } else if (status == 0) {
        renamed = sys_renameat(tmp->dir_fd, tmp->tmp_name, tmp->dir_fd, tmp->out_name) == 0;
        if (!renamed)
            status = file_error(out_path, strerror(errno));
    }
    if (!renamed && unlinkat(tmp->dir_fd, tmp->tmp_name, 0) != 0)
        left_behind(tmp->tmp_path, errno);
    if (renamed) {
        errno = 0;
        if (sync_fd(tmp->dir_fd) != 0) {
            int error = errno != 0 ? errno : EIO;
            if (!dir_sync_unsupported(error)) {
                char reason[160];
                snprintf(reason, sizeof reason, "written, but directory sync failed (%s)", strerror(error));
                status = file_error(out_path, reason);
            }
        }
    }
    close(tmp->dir_fd);
    tmp->dir_fd = -1;
    free(tmp->tmp_path);
    tmp->tmp_path = NULL;
    tmp->tmp_name = NULL;
    tmp->out_name = NULL;
    return status;
}

/* gpstiles import ...: text rows → .pts, then one line of counts (DESIGN §8, §9.1). The .pts is
 * written to a temp file, fsynced and renamed into place via renameat only on success (so a pre-rename
 * error leaves an existing output unchanged; a post-rename directory fsync failure still exits 1). */
static int import_points(const struct options *o, struct import_values *values)
{
    static const uint64_t columns = OPT(LON_COL) | OPT(LAT_COL) | OPT(POLYLINE) | OPT(TIME_COL);
    const int has_lon = HAS(o, LON_COL), has_lat = HAS(o, LAT_COL), has_time_col = HAS(o, TIME_COL), strict = HAS(o, STRICT);
    const char *const out_path = o->text[OPT_OUT], *const raw = o->text[OPT_RAW], *const delim = o->text[OPT_DELIM];
    struct import_options options = {(unsigned)o->number[OPT_LON_COL], (unsigned)o->number[OPT_LAT_COL], ',', (unsigned long)o->number[OPT_SKIP], (unsigned)o->number[OPT_POLYLINE], HAS(o, GPX),
                                     (unsigned)o->number[OPT_TIME_COL], 0};
    struct import_names names = {.lon_name = column_name(o, OPT_LON_COL), .lat_name = column_name(o, OPT_LAT_COL), .time_name = column_name(o, OPT_TIME_COL)};
    for (unsigned m = 0u; m < o->many; m++) {
        const int category = o->each[m].option == OPT_CATEGORY;
        const uint32_t k = values->columns.n;
        const char *source = NULL;
        size_t size = 0u;
        uint64_t number = 0u;
        char want[200] = "want a column number (1..10000) or header name";
        int wrong = column_read_option(&values->columns, category, o->each[m].value, &source, &size, want, sizeof want);
        if (wrong == 0) { /* the column's number, or a name */
            o->each[m].value[(size_t)(source - o->each[m].value) + size] = '\0';
            wrong = size > 128u || source[0] == '-' || (strspn(source, "0123456789") == size && (text_to_number(source, size, 10000u, &number) != 0 || number == 0u));
            snprintf(want, sizeof want, "want a column number (1..10000) or header name behind the =");
        }
        if (wrong)
            return bad_argument(category ? "--category" : "--value", o->each[m].value, want);
        values->col[k] = (unsigned)number;
        names.value_name[k] = number == 0u ? source : NULL;
    }
    const int has_values = values->columns.n != 0u;
    if (raw != NULL) {
        uint64_t bytes = 0u;
        if (text_to_number(raw, strlen(raw), 512u, &bytes) != 0 || (has_values ? bytes < 32u || bytes % 8u != 0u : bytes != 16u && bytes != 24u))
            return bad_argument("--raw", raw, has_values ? "with --value or --category want 24 and 8 more for each field behind the time, up to 512" : "want 16 or 24");
        options.raw_bytes = (unsigned)bytes;
    }
    int lists = 0; /* categories whose names come from a file */
    for (uint32_t k = 0u; k < values->columns.n && raw != NULL; k++) {
        const struct column *const c = &values->columns.c[k];
        lists += c->category;
        if (names.value_name[k] != NULL || values->col[k] < 4u || values->col[k] > options.raw_bytes / 8u)
            return say(2, "column %s: with --raw %s a value is one of the fields 4 to %u behind longitude, latitude and time", c->name, raw, options.raw_bytes / 8u);
        if (c->lowest < -COLUMN_UNITS_OF_DOUBLES || c->lowest + (int64_t)(c->most - 1u) > COLUMN_UNITS_OF_DOUBLES)
            return say(2, "column %s: a double can't tell such large numbers with %u decimals apart", c->name, (unsigned)c->decimals);
    }
    if ((lists != 0) != HAS(o, NAMES))
        return say(2, "--names has the names of the categories (--category) of raw records (--raw): all of these, or none");
    if (delim != NULL) {
        const int tab = strcmp(delim, "tab") == 0;
        options.delim = tab ? '\t' : delim[0];
        if ((!tab && strlen(delim) != 1u) || !import_delim_ok(options.delim))
            return bad_argument("--delim", delim, "want one character that can't be in a number, or 'tab'");
    }
    char **const files = o->args;
    const int file_count = o->n;
    int has_time = (has_time_col || options.raw_bytes >= 24u);
    int any_named = any_name(&names);
    if (has_values && raw == NULL && (!has_lon || !has_lat || !has_time_col)) {
        return say(2, "--value and --category want points with times from rows: --lon-col, --lat-col and --time-col");
    }
    const uint32_t value_bits = columns_lay_out(&values->columns);
    if (value_bits > 64u) {
        return say(2, "the values of a point take %u bits, and there is room for 64: give numbers a range (--value NAME=COLUMN:DECIMALS:LOW..HIGH), and categories fewer names (--category NAME=COLUMN:MOST)", (unsigned)value_bits);
    }
    if (raw != NULL && (o->given & (columns | OPT(GPX) | OPT(DELIM) | OPT(SKIP))) != 0u) {
        return say(2, "--raw reads binary records: not with column, --gpx, --time-col, --delim or --skip options");
    }
    if (options.gpx && (o->given & (columns | OPT(DELIM) | OPT(SKIP))) != 0u) {
        return say(2, "--gpx reads <trkpt> tags: not with column, --time-col, --delim or --skip options");
    }
    if (options.polyline_col != 0 && (has_lon || has_lat)) {
        return say(2, "--polyline reads both places from one column: not with --lon-col or --lat-col");
    }
    if (options.polyline_col != 0 && names.time_name != NULL) {
        return say(2, "--polyline requires a numeric --time-col");
    }
    if (options.polyline_col != 0 && strchr("\"[]", options.delim) != NULL)
        return bad_argument("--delim", options.delim == '"' ? "\"" : options.delim == '[' ? "[" : "]",
                            "with --polyline, want a character that isn't a quote or a bracket");
    if ((!has_lon || !has_lat) && options.polyline_col == 0 && !options.gpx && raw == NULL)
        return missing("arguments");
    if (options.polyline_col == 0 && !options.gpx && options.raw_bytes == 0u) {
        if ((options.lon_col != 0 && options.lon_col == options.lat_col) ||
            (names.lon_name != NULL && names.lat_name != NULL && ascii_eq_ci(names.lon_name, names.lat_name))) {
            return say(2, "--lon-col and --lat-col are the same column");
        }
    }
    if (has_time_col) {
        if ((options.time_col != 0 &&
             (options.time_col == options.lon_col || options.time_col == options.lat_col ||
              options.time_col == options.polyline_col)) ||
            (names.time_name != NULL &&
             ((names.lon_name != NULL && ascii_eq_ci(names.time_name, names.lon_name)) ||
              (names.lat_name != NULL && ascii_eq_ci(names.time_name, names.lat_name))))) {
            return say(2, "--time-col must differ from coordinate columns");
        }
    }
    if (any_named && HAS(o, SKIP) && options.skip == 0) {
        return say(2, "--skip cannot be 0 when selecting columns by header name");
    }
    const char *const list = o->text[OPT_NAMES];
    for (int f = -1; f < file_count; f++) {
        const char *const in = f < 0 ? list : files[f];
        if (in != NULL && same_file(in, out_path))
            return bad_argument("-o", out_path, "it is also an input file");
    }

    struct temp_output tmp;
    if (open_temp_beside(out_path, &tmp) != 0)
        return 1;
    for (int f = -1; f < file_count; f++) {
        const char *const in = f < 0 ? list : files[f];
        if (in != NULL && same_file_at(in, tmp.dir_fd, tmp.out_name)) {
            int st = close_temp(&tmp, out_path, 2);
            finish_temp(&tmp, out_path, st);
            return bad_argument("-o", out_path, "it is also an input file");
        }
    }
    struct import_counts counts = {0, 0, 0, 0, 0, 0};
    struct tty_progress prog;
    tty_progress_init(&prog);
    struct import_diag diag = {0, on_import_progress, &prog};
    const char *first_malformed_file = NULL;
    int status = 0;
    if (has_time) {
        unsigned char room[PTS_HEAD] = {0}; /* for the header: it is written at the end */
        const size_t size = has_values ? PTS_HEAD : IMPORT_TIMED_HEADER_SIZE;
        errno = 0;
        if (sys_fwrite(room, 1, size, tmp.fp) != size)
            status = file_error(out_path, strerror(errno != 0 ? errno : EIO));
    }
    if (status == 0)
        status = import_files(files, file_count, out_path, tmp.fp, &options, &names, has_values ? values : NULL, &counts, &diag,
                              &first_malformed_file);
    if (status == 0 && lists != 0)
        status = read_names(list, values);
    tty_progress_clear(&prog);
    if (status == 0 && strict && counts.skipped_malformed > 0) {
        const char *unit = options.raw_bytes != 0u ? "record" : "line";
        if (diag.first_malformed_line > 0 && first_malformed_file != NULL && file_count > 1) {
            if (options.raw_bytes != 0u)
                say(0, "--strict: %" PRIu64 " malformed row(s) (first at %s record %" PRIu64 ")", counts.skipped_malformed, first_malformed_file, diag.first_malformed_line);
            else
                say(0, "--strict: %" PRIu64 " malformed row(s) (first at %s:%" PRIu64 ")", counts.skipped_malformed, first_malformed_file, diag.first_malformed_line);
        } else if (diag.first_malformed_line > 0)
            say(0, "--strict: %" PRIu64 " malformed row(s) (first at %s %" PRIu64 ")", counts.skipped_malformed, unit, diag.first_malformed_line);
        else
            say(0, "--strict: %" PRIu64 " malformed row(s)", counts.skipped_malformed);
        status = 1;
    }
    for (uint32_t k = 0u; status == 0 && strict && k < values->columns.n; k++) {
        if (values->counts[k].unreadable != 0u) {
            say(0, "--strict: %" PRIu64 " point(s) with a %s that can't be read", values->counts[k].unreadable, values->columns.c[k].name);
            status = 1;
        }
    }
    if (status == 0 && has_values) {
        struct pts_head h = {.points = counts.imported, .first = values->first, .last = values->last};
        import_values_end(values);
        errno = 0;
        const int rc = pts_finish(tmp.fp, &h, &values->columns);
        if (rc != 0)
            status = file_error(out_path, rc == -3 ? "the names of all categories together take more than 16 MiB" : strerror(rc == -2 ? ENOMEM : errno != 0 ? errno : EIO));
    } else if (status == 0 && has_time) {
        unsigned char thdr[IMPORT_TIMED_HEADER_SIZE];
        import_encode_timed_header(thdr, counts.imported);
        errno = 0;
        if (sys_fflush(tmp.fp) != 0 || sys_fseeko(tmp.fp, 0, SEEK_SET) != 0 ||
            sys_fwrite(thdr, 1, sizeof thdr, tmp.fp) != sizeof thdr)
            status = file_error(out_path, strerror(errno != 0 ? errno : EIO));
    }
    status = close_temp(&tmp, out_path, status);
    status = finish_temp(&tmp, out_path, status);
    if (status != 0)
        return status;
    if (options.polyline_col != 0) /* a row is a list of points: how many points the lists held */
        printf("rows=%" PRIu64 " points=%" PRIu64 " ", counts.rows, counts.points);
    else
        printf("rows=%" PRIu64 " ", counts.rows);
    printf("imported=%" PRIu64 " skipped_zero=%" PRIu64 " skipped_out_of_range=%" PRIu64 " skipped_malformed=%" PRIu64 "\n",
           counts.imported, counts.skipped_zero, counts.skipped_out_of_range, counts.skipped_malformed);
    for (uint32_t k = 0u; k < values->columns.n; k++) {
        const struct column *const c = &values->columns.c[k];
        const struct import_value_counts *const n = &values->counts[k];
        printf("column=%s none=%" PRIu64 " unreadable=%" PRIu64, c->name, n->none, n->unreadable);
        if (c->category)
            printf(" names=%" PRIu32 "\n", c->names);
        else
            printf(" outside=%" PRIu64 " rounded=%" PRIu64 "\n", n->outside, n->rounded);
    }
    return 0;
}

static int cmd_import(struct options *o)
{
    struct import_values values = {.first = 0};
    const int status = import_points(o, &values);
    import_values_free(&values);
    return status;
}

#define MIB (1024ull * 1024ull)

/* 1 if the path has this ending, and something before it. */
static int ends_with(const char *path, const char *ending)
{
    const size_t length = strlen(path), end = strlen(ending);
    return length >= end && strcmp(path + length - end, ending) == 0;
}

static int is_gpsm_path(const char *path)
{
    return ends_with(path, ".gpsm");
}

/* Opens an empty temp file inside pinned `dir_fd` (when dir_fd >= 0) or `folder` (when dir_fd < 0)
 * and removes its name at once, so it is never left behind, even if the program is killed. When
 * `quiet` is 0, prints an error on failure; when `quiet` is 1, preserves errno for the caller to
 * print once. If unlink fails, nothing is written and the leftover file is named on stderr. */
static FILE *open_run_file_mode(int dir_fd, const char *folder, int quiet)
{
    static const char name[] = "/gpstiles-runs-XXXXXX";
    size_t length = strlen(folder);
    char *path = sys_malloc(length + sizeof name);
    if (path == NULL) {
        if (!quiet)
            file_error(folder, strerror(ENOMEM));
        errno = ENOMEM;
        return NULL;
    }
    memcpy(path, folder, length);
    memcpy(path + length, name, sizeof name);
    FILE *f = NULL;
    const char *rel = dir_fd >= 0 ? path + length + 1 : path; /* "gpstiles-runs-XXXXXX", or all of it */
    const int at = dir_fd >= 0 ? dir_fd : AT_FDCWD;
    int fd = temp_create(at, rel, path + length + sizeof name - 7);
    int error = errno;
    if (fd >= 0 && unlinkat(at, rel, 0) != 0) {
        error = errno;
        left_behind(path, error);
        close(fd);
        free(path);
        errno = error;
        return NULL;
    }
    if (fd >= 0) {
        f = sys_fdopen(fd, "w+b");
        error = errno;
        if (f == NULL)
            close(fd);
    }
    if (f == NULL) {
        if (!quiet)
            file_error(folder, strerror(error));
        free(path);
        errno = error != 0 ? error : EIO;
        return NULL;
    }
    free(path);
    return f;
}

static FILE *open_run_file(int dir_fd, const char *folder)
{
    return open_run_file_mode(dir_fd, folder, 0);
}

/* Prints why a build failed. `file` is the input being read, if any. Returns the exit code. */
static int build_failed(enum build_status status, int error, const char *file, const char *out_path,
                        const char *tmp_folder, uint32_t min_time_step)
{
    const char *reason = strerror(error != 0 ? error : EIO);
    const char *in_name = file != NULL ? file : (tmp_folder != NULL ? tmp_folder : (out_path != NULL ? out_path : "input"));
    const char *tmp_name = tmp_folder != NULL ? tmp_folder : (out_path != NULL ? out_path : "tmp");
    const char *out_name = out_path != NULL ? out_path : "output";
    switch (status) {
    case BUILD_READ_ERROR:
        return file_error(in_name, reason);
    case BUILD_BAD_INPUT:
        return file_error(in_name, "not a .pts file (its size is not a multiple of 8 bytes)");
    case BUILD_GPT_INPUT:
        return file_error(in_name, "is a .gpt file (or a killed build's leftover), not a .pts (build reads the output of import)");
    case BUILD_TOO_MANY_RUNS:
        return say(2, "--mem is too small for this input (more than 256 sorted runs); raise --mem");
    case BUILD_TEMP_ERROR:
        return file_error(tmp_name, reason);
    case BUILD_WRITE_ERROR:
        return file_error(out_name, reason);
    case BUILD_MIXED_INPUT:
        return file_error(in_name, "cannot mix timed and untimed .pts inputs in one build");
    case BUILD_BAD_TIME:
        return file_error(in_name, "broken timed .pts (bad header, count mismatch, or timestamp out of range)");
    case BUILD_TIME_NEEDS_V2:
        return say(2, "timed .pts inputs require v2 .gpt2 format (use -o OUT.gpt2 or --format v2)");
    case BUILD_TIME_STEP_TOO_SMALL:
        return say(2, "--time-step is too small for this time span (need at least %" PRIu32 " s)", min_time_step);
    case BUILD_BAD_GRID_SLOT:
        return say(2, "--grid input must be non-empty timed .pts falling inside one 65536-bucket slot (matching --slot if given)");
    case BUILD_STEP_TOO_LONG:
        return say(2, "--seconds wants a time step of at most 65536 s");
    case BUILD_BAD_VALUE:
        return file_error(in_name, "broken .pts: a point has a value that its column can't have");
    case BUILD_TOO_MANY_NAMES:
        return file_error(out_name, "the names of all categories together take more than 16 MiB");
    case BUILD_SUMS_TOO_LARGE:
        return file_error(out_name, "the values of so many points could add up to more than 64 bits hold: give the columns a smaller range (import --value NAME=C:DECIMALS:LOW..HIGH)");
    case BUILD_VALUES_NEED_FILE:
        return file_error(in_name, "points with values must come from a file, not from a pipe");
    case BUILD_SPAN_TOO_LONG:
        return say(2, "--tracks: there are more than %u seconds between the first and the last point", TRACKS_LONGEST);
    case BUILD_NO_MEMORY:
    case BUILD_OK:
        break;
    }
    return say(1, "out of memory (lower --mem)");
}

static int no_times(void)
{
    return say(2, "--time-step / --grid / --by-time / --seconds / --tracks requires timed .pts input from import --time-col");
}

/* What the inputs say about the values of their points: either all of them have the same columns, or none has any. */
struct value_inputs {
    int files;               /* so many have values */
    struct columns *its;     /* [all inputs] the columns of each, */
    struct columns_map *map; /* and what its names are in */
    struct columns all;
    uint64_t points;
    int64_t first, last; /* the times of the earliest and the latest of these points */
};

static void value_inputs_free(struct value_inputs *v, int count)
{
    for (int f = 0; f < count; f++) {
        if (v->its != NULL)
            columns_free(&v->its[f]);
        if (v->map != NULL)
            columns_map_free(&v->map[f]);
    }
    free(v->its);
    free(v->map);
    columns_free(&v->all);
}

/* Reads the columns of input f, an open file that begins with head[0..got). Returns 0 or the exit code. */
static int add_value_input(struct value_inputs *v, int f, int count, const char *path, int fd, uint64_t size, const unsigned char *head)
{
    struct pts_head h;
    if (v->its == NULL) {
        v->its = sys_calloc((size_t)count, sizeof *v->its);
        v->map = sys_calloc((size_t)count, sizeof *v->map);
    }
    if (v->its == NULL || v->map == NULL)
        return build_failed(BUILD_NO_MEMORY, 0, path, NULL, NULL, 0);
    if (pts_decode_head(head, size, &h) != 0)
        return build_failed(BUILD_BAD_TIME, 0, path, NULL, NULL, 0);
    errno = 0;
    const int rc = pts_read_columns(fd, &h, &v->its[f]);
    if (rc != 0)
        return rc == -2 ? build_failed(BUILD_NO_MEMORY, 0, path, NULL, NULL, 0)
                        : file_error(path, rc == -1 ? strerror(errno != 0 ? errno : EIO) : "broken .pts: the list of its columns of values");
    if (h.points != 0u) {
        v->first = v->points == 0u || h.first < v->first ? h.first : v->first;
        v->last = v->points == 0u || h.last > v->last ? h.last : v->last;
    }
    v->points += h.points;
    v->files++;
    return 0;
}

/* Puts the inputs' columns together. Returns 0 or the exit code. */
static int join_value_inputs(struct value_inputs *v, char **files, int count)
{
    if (v->files != count) {
        return say(1, "some inputs have points with values and others don't: import all of them with the same --value and --category");
    }
    const struct columns **const each = sys_malloc((size_t)count * sizeof *each);
    size_t wrong = 0u;
    for (int f = 0; each != NULL && f < count; f++)
        each[f] = &v->its[f];
    const int rc = each != NULL ? columns_join(each, (size_t)count, &v->all, v->map, &wrong) : -2;
    free(each);
    if (rc == -1)
        return file_error(files[wrong], "its columns of values aren't those of the first input: import all of them with the same --value and --category");
    if (rc == -3) {
        return say(1, "column %s has more than %u different names in all inputs together: import them with a larger --category NAME=COLUMN:MOST", v->its[0].c[wrong].name, (unsigned)v->its[0].c[wrong].most);
    }
    return rc == -2 ? build_failed(BUILD_NO_MEMORY, 0, NULL, NULL, NULL, 0) : 0;
}

/* Checks what can be checked before any work, so a long sort never ends in an error that was there
 * from the start. Sets *input_bytes to payload bytes (excluding 36-byte timed headers), or
 * UINT64_MAX if one input is a pipe. */
static int check_build_files(char **files, int count, const char *out_path, enum build_format format,
                             int needs_times, int tracks, uint64_t mem, uint64_t *input_bytes, struct value_inputs *values)
{
    struct stat st;
    *input_bytes = UINT64_MAX;
    if (stat(out_path, &st) == 0 && S_ISDIR(st.st_mode))
        return file_error(out_path, "is a folder (-o wants the .gpt file to write)");
    uint64_t total = 0;
    int sized = 1, seen_untimed = 0, seen_timed = 0;
    for (int f = 0; f < count; f++) {
        if (stat(files[f], &st) != 0)
            return file_error(files[f], strerror(errno));
        if (S_ISDIR(st.st_mode))
            return file_error(files[f], "is a folder, not a .pts file");
        if (!S_ISREG(st.st_mode)) {
            sized = 0;
            continue; /* a pipe can be read only once: build_add checks it */
        }
        /* pread, not fread: /dev/stdin redirected from a file shares its offset (macOS). Retry
         * EINTR and accumulate short reads so transient interruptions never mimic corrupt headers. */
        int fd;
        do {
            fd = open(files[f], O_RDONLY);
        } while (fd < 0 && errno == EINTR);
        unsigned char head[PTS_HEAD];
        if (fd < 0)
            return file_error(files[f], strerror(errno));
        size_t got_u = 0;
        int read_err = 0;
        while (got_u < sizeof head) {
            ssize_t r = sys_pread(fd, head + got_u, sizeof head - got_u, (off_t)got_u);
            if (r < 0) {
                if (errno == EINTR)
                    continue;
                read_err = errno != 0 ? errno : EIO;
                break;
            }
            if (r == 0)
                break;
            got_u += (size_t)r;
        }
        const int with_values = read_err == 0 && st.st_size % 8 == 4 && pts_has_values(head, got_u);
        const int wrong = with_values ? add_value_input(values, f, count, files[f], fd, (uint64_t)st.st_size, head) : 0;
        close(fd);
        if (wrong != 0)
            return wrong;
        if (read_err != 0)
            return file_error(files[f], strerror(read_err));
        ssize_t got = (ssize_t)got_u;
        if (got >= 16 && build_is_gpt(head))
            return build_failed(BUILD_GPT_INPUT, 0, files[f], NULL, NULL, 0);
        if (st.st_size % 8 == 4) {
            /* Length ≡ 4 (mod 8) is uniquely reserved for 36-byte-framed timed .pts inputs. */
            uint64_t expected_count = 0;
            if (!with_values && (got < (ssize_t)IMPORT_TIMED_HEADER_SIZE || import_decode_timed_header(head, &expected_count) != 0 ||
                expected_count > (UINT64_MAX - IMPORT_TIMED_HEADER_SIZE) / IMPORT_TIMED_RECORD_SIZE ||
                (uint64_t)st.st_size != IMPORT_TIMED_HEADER_SIZE + expected_count * IMPORT_TIMED_RECORD_SIZE))
                return build_failed(BUILD_BAD_TIME, 0, files[f], NULL, NULL, 0);
            if (seen_untimed)
                return build_failed(BUILD_MIXED_INPUT, 0, files[f], NULL, NULL, 0);
            seen_timed = 1;
            if (format != BUILD_FORMAT_V2)
                return build_failed(BUILD_TIME_NEEDS_V2, 0, files[f], NULL, NULL, 0);
            total += expected_count * IMPORT_TIMED_RECORD_SIZE;
        } else if (st.st_size % 8 == 0) {
            if (st.st_size > 0) {
                if (seen_timed)
                    return build_failed(BUILD_MIXED_INPUT, 0, files[f], NULL, NULL, 0);
                seen_untimed = 1;
            }
            total += (uint64_t)st.st_size;
        } else {
            return file_error(files[f], "not a .pts file (its size is not a multiple of 8 bytes)");
        }
    }
    if (needs_times && sized && !seen_timed)
        return no_times();
    if (values->files != 0) {
        const int wrong = join_value_inputs(values, files, count);
        if (wrong != 0)
            return wrong;
        total = values->points * PTS_RECORD;
    }
    uint64_t rec_size = values->files != 0 ? PTS_RECORD : seen_timed ? IMPORT_TIMED_RECORD_SIZE : sizeof(uint64_t);
    uint64_t chunk = (mem >> tracks) / rec_size * rec_size; /* bytes sorted per run. Tracks are sorted in three quarters of the memory, or a little less */
    if (chunk == 0 || (total + chunk - 1) / chunk > BUILD_MAX_RUNS) {
        const uint64_t each = (total / rec_size + BUILD_MAX_RUNS - 1) / BUILD_MAX_RUNS; /* so many records at least have to be sorted at once */
        uint64_t least = ((each * rec_size << tracks) + MIB - 1) / MIB;
        return say(2, "--mem is too small for %" PRIu64 " bytes of input (more than 256 sorted runs); use --mem %" PRIu64 "M or more", total, least);
    }
    if (sized)
        *input_bytes = total;
    return 0;
}

struct build_tmp_ctx {
    int dir_fd;
    const char *folder;
};

static FILE *open_build_tmp(void *uctx)
{
    struct build_tmp_ctx *ctx = uctx;
    return open_run_file_mode(ctx->dir_fd, ctx->folder, 1);
}

/* gpstiles build ...: .pts files → one sorted .gpt or .gpt2 (DESIGN §5.3, §9.1). */
static int cmd_build(struct options *o)
{
    const uint64_t mem = o->number[OPT_MEM];
    const char *tmp_folder = o->text[OPT_TMP], *const out_path = o->text[OPT_OUT], *const wanted = o->text[OPT_FORMAT];
    const char *const tracks = o->text[OPT_TRACKS];
    const int has_grid = HAS(o, GRID), by_time = HAS(o, BY_TIME), seconds = HAS(o, SECONDS) || tracks != NULL;
    enum build_format format = wanted != NULL && strcmp(wanted, "v2") == 0 ? BUILD_FORMAT_V2 : BUILD_FORMAT_V1;
    char **const files = o->args;
    const int file_count = o->n;
    if (wanted != NULL && format != BUILD_FORMAT_V2 && strcmp(wanted, "v1") != 0)
        return bad_argument("--format", wanted, "want v1 or v2");
    if (HAS(o, SLOT) && !has_grid)
        return say(2, "--slot requires --grid A:S");
    if (has_grid && HAS(o, TIME_STEP))
        return say(2, "--grid cannot be combined with --time-step");
    const uint32_t step = (uint32_t)o->number[has_grid ? OPT_GRID : OPT_TIME_STEP];
    const int needs_times = step != 0u || by_time || seconds;
    if (seconds && step > WM_SECONDS_MOST_STEP)
        return build_failed(BUILD_STEP_TOO_LONG, 0, NULL, NULL, NULL, 0);
    if (has_grid || by_time || seconds) {
        if (wanted != NULL && format != BUILD_FORMAT_V2)
            return say(2, "%s requires v2 .gpt2 format", has_grid ? "--grid" : by_time ? "--by-time" : tracks != NULL ? "--tracks" : "--seconds");
        format = BUILD_FORMAT_V2;
    } else if (wanted == NULL && ends_with(out_path, ".gpt2")) {
        format = BUILD_FORMAT_V2;
    }
    for (int f = 0; f < file_count; f++) {
        if (same_file(files[f], out_path))
            return bad_argument("-o", out_path, "it is also an input file");
    }
    uint64_t input_bytes;
    int status = 1;
    char *default_tmp = NULL;
    FILE *runs = NULL;
    struct build *b = NULL;
    struct build_header header;
    size_t runs_used = 0;
    struct value_inputs values = {.files = 0};
    struct temp_output tmp = {0};
    tmp.dir_fd = -1;
    /* Pin and validate the output directory before reading regular inputs, and check aliases against it. */
    if (open_temp_beside(out_path, &tmp) != 0)
        goto done;
    for (int f = 0; f < file_count; f++) {
        if (same_file_at(files[f], tmp.dir_fd, tmp.out_name)) {
            status = bad_argument("-o", out_path, "it is also an input file");
            goto done;
        }
    }
    status = check_build_files(files, file_count, out_path, format, needs_times, tracks != NULL, mem, &input_bytes, &values);
    const struct column *const who = status == 0 && tracks != NULL ? columns_named(&values.all, tracks, strlen(tracks)) : NULL;
    char shown[COLUMN_SHOWN];
    if (status == 0 && tracks != NULL && (who == NULL || !who->category))
        status = say(2, "--tracks: the points have no column of names '%s'", column_shown(tracks, strlen(tracks), shown));
    if (status != 0)
        goto done;
    status = 1;
    int run_dir_fd = -1;
    if (tmp_folder == NULL) {
        tmp_folder = default_tmp = folder_of(out_path);
        if (default_tmp == NULL) {
            status = build_failed(BUILD_NO_MEMORY, 0, NULL, out_path, NULL, 0);
            goto done;
        }
        run_dir_fd = tmp.dir_fd; /* keep default sort scratch pinned to the same directory as the output */
    }
    runs = open_run_file(run_dir_fd, tmp_folder);
    if (runs == NULL)
        goto done;
    /* No bigger than the input: Linux refuses to reserve a --mem beyond the memory it has, even if unused. */
    uint64_t sort_bytes = input_bytes < mem ? (input_bytes < 16 ? 16 : input_bytes) : mem;
    b = build_start((size_t)(sort_bytes / sizeof(uint64_t)), runs);
    if (b == NULL) {
        status = build_failed(BUILD_NO_MEMORY, 0, NULL, out_path, tmp_folder, 0);
        goto done;
    }
    uint32_t min_step = 0u;
    struct build_tmp_ctx tctx = {.dir_fd = run_dir_fd, .folder = tmp_folder};
    struct build_finish_opts fopts = {
        .format = format,
        .pyr_thresh = 0,
        .time_step = step,
        .min_time_step_out = &min_step,
        .open_tmp = open_build_tmp,
        .tmp_ctx = &tctx,
        .has_grid = has_grid,
        .grid_anchor = o->whole[OPT_GRID],
        .has_slot = HAS(o, SLOT),
        .want_slot = o->whole[OPT_SLOT],
        .by_time = by_time,
        .seconds = seconds,
        .tracks = who != NULL ? (uint32_t)(who - values.all.c) + 1u : 0u,
    };
    if (values.files != 0) {
        const enum build_status result = build_set_values(b, &values.all, values.first, values.last, &fopts);
        if (result != BUILD_OK) {
            status = build_failed(result, 0, NULL, out_path, tmp_folder, min_step);
            goto done;
        }
    }
    for (int f = 0; f < file_count; f++) {
        FILE *in = fopen(files[f], "rb");
        if (in == NULL) {
            status = file_error(files[f], strerror(errno));
            goto done;
        }
        int add_mode = 0, is_reg = 0;
        struct stat ist;
        if (fstat(fileno(in), &ist) == 0 && S_ISREG(ist.st_mode)) {
            is_reg = 1;
            add_mode = (ist.st_size % 8 == 4) ? 2 : 1;
        }
        errno = 0;
        enum build_status result = values.files == 0 ? build_add_mode(b, in, add_mode)
                                   : !is_reg         ? BUILD_VALUES_NEED_FILE /* a moment ago it was a file */
                                                     : build_add_values(b, in, (uint64_t)ist.st_size, &values.its[f], &values.map[f]);
        int error = errno;
        if (result == BUILD_OK && is_reg) {
            /* Guard against premature record-aligned EOF or concurrent truncation silently publishing
             * an empty/partial dataset over an existing destination (step 29). */
            off_t consumed = ftello(in);
            struct stat ist_after;
            if (consumed < 0 || consumed != ist.st_size || fstat(fileno(in), &ist_after) != 0 ||
                ist_after.st_size != ist.st_size) {
                result = BUILD_READ_ERROR;
                error = error != 0 ? error : EIO;
            }
        }
        sys_fclose(in);
        if (result != BUILD_OK) {
            status = build_failed(result, error, files[f], out_path, tmp_folder, 0);
            goto done;
        }
    }
    if (needs_times && !build_is_timed(b)) {
        status = no_times();
        goto done;
    }
    errno = 0;
    enum build_status result = build_finish_opts(b, tmp.fp, &fopts, &header, &runs_used);
    status = result == BUILD_OK ? 0 : build_failed(result, errno, NULL, out_path, tmp_folder, min_step);
done:
    build_free(b);
    value_inputs_free(&values, file_count);
    if (runs != NULL)
        sys_fclose(runs);
    if (tmp.fp != NULL) {
        status = close_temp(&tmp, out_path, status);
        status = finish_temp(&tmp, out_path, status);
    }
    free(default_tmp);
    if (status == 0)
        printf("points=%" PRIu64 " runs=%zu\n", header.count, runs_used);
    return status;
}

/* Opens a .gpt. Returns 0, or 1 after printing why the file can't be used. */
static int open_gpt(const char *path, struct tilefile *tf)
{
    const enum tilefile_status status = tilefile_open(path, tf);
    return status == TILEFILE_OK ? 0 : file_error(path, tilefile_reason(status));
}

/* What questions go to: one file, or the segments of a manifest. */
struct data {
    struct tilefile tf;
    struct manifest *m; /* NULL: it is one file */
    struct blkcache *cache;
};

static void close_data(struct data *d)
{
    manifest_close(d->m);
    tilefile_close(&d->tf);
    blkcache_free(d->cache);
}

/* Opens a command's first argument, with a cache if it has --cache-mib. Returns 0, or the exit code after printing why it can't be used. */
static int open_data(struct data *d, const struct options *o, int manifest)
{
    const char *const path = o->args[0];
    const unsigned mib = (unsigned)o->number[OPT_CACHE_MIB];
    char err[192];
    int status = 0;
    memset(d, 0, sizeof *d);
    if (mib != 0u && (d->cache = blkcache_new(mib)) == NULL) {
        status = file_error(path, "out of memory");
    } else if (manifest) {
        status = manifest_open(path, d->cache, &d->m, err, sizeof err) == 0 ? 0 : file_error(path, err);
    } else if (open_gpt(path, &d->tf) != 0) {
        status = 1;
    } else if (o->has_time && !tilefile_has_time(&d->tf)) {
        file_error(path, "has no time index");
        status = 2;
    }
    tilefile_set_cache(&d->tf, d->cache);
    if (status != 0)
        close_data(d);
    return status;
}

/* Prints why a question to the dataset at `path` has no answer (measure.h), and where the file is damaged or can't be read. Returns the exit code. */
static int no_answer(const char *path, int status, const char *why)
{
    if (status == AREA_DATA_ERROR || status == AREA_IO_ERROR) {
        const char *const where = tilefile_last_error();
        char text[320];
        snprintf(text, sizeof text, "%s%s%s", status == AREA_IO_ERROR ? "read error" : "broken .gpt: checksum mismatch or read error", where[0] != '\0' ? ": " : "", where);
        return file_error(path, text);
    }
    return status == MEASURE_WRONG ? say(2, "%s", why) : file_error(path, status == AREA_NO_MEMORY ? "out of memory" : why);
}

/* A dataset's name in an answer: its file's name up to the first dot. */
static void name_in_answer(const char *file, char id[SERVER_MAX_ID + 1u])
{
    snprintf(id, SERVER_MAX_ID + 1u, "%.*s", (int)strcspn(file, "."), file);
    if (!text_is_plain(id, strlen(id)))
        snprintf(id, SERVER_MAX_ID + 1u, "?");
}

/* Prints NAME=west,south,east,north in degrees for a box in world units (y grows to the south). */
static void print_box(const char *name, uint64_t count, uint32_t min_x, uint32_t min_y, uint32_t max_x,
                      uint32_t max_y)
{
    if (count == 0)
        printf("%s=none\n", name);
    else
        printf("%s=%.6f,%.6f,%.6f,%.6f\n", name, geo_lon(min_x), geo_lat(max_y), geo_lon(max_x), geo_lat(min_y));
}

/* The values that the points have: a line for each column. */
static void print_columns(const struct columns *cs, uint64_t bytes)
{
    printf("values_bytes=%" PRIu64 "\n", bytes);
    for (const struct column *c = cs->c; c < cs->c + cs->n; c++) {
        char lowest[DECIMAL_TEXT], highest[DECIMAL_TEXT];
        if (c->category) {
            printf("column=%s names=%" PRIu32 " most_names=%" PRIu32 "\n", c->name, c->names, c->most);
            continue;
        }
        const int low = (int)decimal_text(c->lowest, c->decimals, lowest), high = (int)decimal_text(c->lowest + (int64_t)c->most - 1, c->decimals, highest);
        printf("column=%s decimals=%" PRIu32 " range=%.*s..%.*s\n", c->name, c->decimals, low, lowest, high, highest);
    }
}

/* gpstiles info FILE.gpt|.gpt2|.gpsm: prints the header (DESIGN §9.1, §9.3), one key=value per line. */
static int cmd_info(struct options *o)
{
    struct data d;
    if (open_data(&d, o, is_gpsm_path(o->args[0])) != 0)
        return 1;
    const struct manifest *const m = d.m;
    const struct build_header *const h = m != NULL ? &m->header : &d.tf.header;
    const struct gpt2_file *const v2 = d.tf.v2;
    const struct columns *const columns = measure_columns(&d.tf, m);
    struct gpt2_epoch_slot slot;
    struct shown_times t;
    const int timed = manifest_shown_times(m, &d.tf, &t) == 0;
    uint64_t values = v2 != NULL ? gpt2_section_bytes(v2, GPT2_VALUES) : 0u;
    for (uint32_t i = 0u; m != NULL && i < m->seg_count; i++)
        values += gpt2_section_bytes(m->segs[i].tf.v2, GPT2_VALUES);
    printf("points=%" PRIu64 "\nbytes=%" PRIu64 "\n", h->count, m != NULL ? m->total_bytes : d.tf.size);
    print_box("bounds", h->count, h->min_x, h->min_y, h->max_x, h->max_y);
    print_box("view", h->count, h->view_min_x, h->view_min_y, h->view_max_x, h->view_max_y);
    fputs("max_pixel=", stdout);
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++)
        printf("%" PRIu64 "%s", h->max_pixel_count[z], z < GEO_MAX_ZOOM ? "," : "\n");
    if (m != NULL)
        printf("format=manifest\ngeneration=%" PRIu64 "\nsegments=%" PRIu32 "\ngrid_anchor=%" PRId64 "\ngrid_step=%" PRIu32 "\n", m->generation, m->seg_count,
               m->grid_anchor, m->grid_step);
    else if (v2 != NULL)
        printf("format=2\nsuperblocks=%" PRIu64 "\npyramid_tiles=%" PRIu64 "\n", tilefile_superblocks(&d.tf), tilefile_pyramid_tiles(&d.tf));
    if (timed)
        printf("time_min=%" PRId64 "\ntime_max=%" PRId64 "\ntime_step=%" PRIu32 "\ntime_bits=%" PRIu32 "\n", t.min, t.max, t.step, t.bits);
    if (v2 != NULL && tilefile_epoch_slot_info(&d.tf, &slot))
        printf("grid_anchor=%" PRId64 "\nslot_index=%" PRId64 "\nt_data_min=%" PRId64 "\n", slot.grid_anchor, slot.slot_index, slot.t_data_min);
    if (v2 != NULL && gpt2_time_order_bytes(v2) != 0u)
        printf("by_time_bytes=%" PRIu64 "\n", gpt2_time_order_bytes(v2));
    if (t.seconds)
        printf("seconds_bytes=%" PRIu64 "\n", t.seconds_bytes);
    if (columns != NULL)
        print_columns(columns, values);
    uint64_t tracks;
    const struct column *const who = measure_tracks(&d.tf, m, &tracks);
    if (who != NULL)
        printf("tracks_by=%s\n", who->name);
    if (tracks != 0u)
        printf("tracks_bytes=%" PRIu64 "\n", tracks);
    uint32_t covered = 0u;
    const struct manifest_seg *const rollup = m != NULL ? manifest_rollup(m, &covered) : NULL;
    if (rollup != NULL)
        printf("rollup_segments=%" PRIu32 "\nrollup_points=%" PRIu64 "\nrollup_bytes=%" PRIu64 "\n", covered, rollup->count, rollup->file_size);
    close_data(&d);
    return 0;
}

/* Ends a line about a manifest. */
static void print_rollup(uint32_t segments, int removed)
{
    if (segments > 0u)
        printf(" rollup_segments=%" PRIu32, segments);
    puts(removed ? " rollup=removed" : "");
}

static const char *verify_word(enum verify_status st)
{
    switch (st) {
    case VERIFY_UNFINISHED:
        return "unfinished";
    case VERIFY_IO_ERROR:
    case VERIFY_NOT_REGULAR:
        return "I/O error";
    case VERIFY_NO_MEMORY:
        return "out of memory";
    case VERIFY_UNKNOWN:
        return "can't be checked";
    default:
        return "corrupt";
    }
}

/* gpstiles verify FILE.gpt2.SET.gpzt: counts the points in the zones once more, and compares. */
static int verify_table(const char *path)
{
    char *data = sys_strdup(path), err[256] = "a table of zones has a name like FILE.gpt2.SET.gpzt, and lies beside FILE.gpt2";
    if (data == NULL)
        return file_error(path, "out of memory");
    data[strlen(path) - 5u] = '\0'; /* without .gpzt */
    char *dot = strrchr(data, '.');
    struct tilefile tf;
    int status = 1;
    if (dot == NULL || !server_valid_id(dot + 1)) {
        file_error(path, err);
    } else if (*dot = '\0', open_gpt(data, &tf) == 0) {
        struct zones_file file = {.tf = &tf};
        struct zones_set *set = NULL;
        struct zones *z = NULL;
        struct zones_result r;
        struct text shapes = {0};
        int dir_fd = -1, http;
        (void)tilefile_header_fingerprint(&tf, &file.fp1, &file.fp2);
        if (manifest_open_folder(data, &dir_fd, &file.name, err, sizeof err) == 0 &&
            (set = zones_open_set(dir_fd, dot + 1, 1, &file, 1u, &http, err, sizeof err)) != NULL) {
            const enum zonal_status read = ztable_zones(set->table[0], &shapes);
            const char *why = zonal_reason(read, NULL);
            if (read != ZONAL_OK || (z = zones_read((const unsigned char *)shapes.data, shapes.length, ZONES_OR_MORE, &why)) == NULL)
                snprintf(err, sizeof err, "%s", why);
            else
                status = zones_count(z, &file, 1024 * MIB | ZONES_OR_MORE, NULL, set->table[0]->fd, &r, err, sizeof err) != 0;
        }
        if (status == 0)
            printf("ok format=zones zones=%" PRIu32 " points=%" PRIu64 " in_any_zone=%" PRIu64 " in_several_zones=%" PRIu64 " bytes=%" PRIu64
                   " fp=%016" PRIx64 "%016" PRIx64 " zv=%016" PRIx64 "%016" PRIx64 " checksums=verified\n",
                   set->table[0]->zones.zones, r.points, r.in_any, r.in_several, r.bytes, file.fp1, file.fp2, set->table[0]->zones.fp1,
                   set->table[0]->zones.fp2);
        else
            file_error(path, err);
        zones_free(z);
        zones_close_set(set);
        free(shapes.data);
        if (dir_fd >= 0)
            close(dir_fd);
        tilefile_close(&tf);
    }
    free(data);
    return status;
}

/* gpstiles verify FILE: full streaming integrity check (DESIGN §12.9, step 29/38). */
static int cmd_verify(struct options *o)
{
    const char *const path = o->args[0];
    if (ends_with(path, ".gpzt"))
        return verify_table(path);
    if (is_gpsm_path(path)) {
        struct manifest_verify_result mr;
        enum verify_status mst = manifest_verify_path(path, &mr);
        if (mst == VERIFY_OK) {
            printf("ok format=manifest generation=%" PRIu64 " segments=%" PRIu32 " points=%" PRIu64 " bytes=%" PRIu64
                   " fp=%016" PRIx64 "%016" PRIx64 " checksums=verified",
                   mr.generation, mr.seg_count, mr.total_points, mr.total_bytes, mr.fp1, mr.fp2);
            print_rollup(mr.rollup_segments, 0);
            return 0;
        }
        char detail[256];
        snprintf(detail, sizeof detail, "%s (%s): %s", verify_word(mst), mr.section[0] != '\0' ? mr.section : "manifest", mr.message);
        return file_error(path, detail);
    }
    struct verify_result r;
    enum verify_status st = tilefile_verify_path(path, &r);
    if (st == VERIFY_OK) {
        if (r.format == 1) {
            printf("ok format=1 points=%" PRIu64 " bytes=%" PRIu64 " order=sorted stats=exact%s checksums=none\n",
                   r.count, r.file_size, r.legacy_1pct ? " view=legacy-1pct" : "");
        } else if (r.has_time) {
            printf("ok format=2 points=%" PRIu64 " bytes=%" PRIu64 " superblocks=%" PRIu64 " pyramid_tiles=%" PRIu64
                   " time=yes wm_bits=%" PRIu32 " wm_chunks=%" PRIu64,
                   r.count, r.file_size, r.superblocks, r.pyramid_tiles, r.wm_bits, r.wm_chunks);
            if (r.time_blocks != 0u)
                printf(" by_time_superblocks=%" PRIu64, r.time_blocks);
            if (r.has_seconds)
                fputs(" seconds=yes", stdout);
            if (r.columns != 0u)
                printf(" values=%" PRIu32, r.columns);
            if (r.has_tracks)
                fputs(" tracks=yes", stdout);
            printf(" fp=%016" PRIx64 "%016" PRIx64 " checksums=verified\n", r.fp1, r.fp2);
        } else {
            printf("ok format=2 points=%" PRIu64 " bytes=%" PRIu64 " superblocks=%" PRIu64 " pyramid_tiles=%" PRIu64
                   " time=no fp=%016" PRIx64 "%016" PRIx64 " checksums=verified\n",
                   r.count, r.file_size, r.superblocks, r.pyramid_tiles, r.fp1, r.fp2);
        }
        return 0;
    }
    char detail[256];
    if (st == VERIFY_CORRUPT)
        snprintf(detail, sizeof detail, "corrupt (%s): %s", r.section[0] != '\0' ? r.section : "file", r.message);
    else
        snprintf(detail, sizeof detail, "%s: %s", verify_word(st), r.message);
    return file_error(path, detail);
}

/* Reads Z X Y: zoom 0 to 24, x and y below 2^zoom. Returns 0, or 2 after printing why. */
static int parse_tile(char **text, struct measure *ask)
{
    uint64_t number[3], most = GEO_MAX_ZOOM;
    char want[64] = "want a whole number from 0 to 24";
    for (int i = 0; i < 3; i++) {
        if (text_to_number(text[i], strlen(text[i]), most, &number[i]) != 0)
            return bad_argument(i == 0 ? "zoom" : i == 1 ? "x" : "y", text[i], want);
        most = (UINT64_C(1) << number[0]) - 1u;
        snprintf(want, sizeof want, "want a whole number from 0 to %" PRIu64 " at zoom %" PRIu64, most, number[0]);
    }
    ask->zoom = (uint32_t)number[0];
    ask->x = (uint32_t)number[1];
    ask->y = (uint32_t)number[2];
    return 0;
}

static void print_explain(const struct tilefile_explain *ex)
{
    printf("explain: chunk_reads=%" PRIu64 " cache_hits=%" PRIu64 " bytes_crc=%" PRIu64 " ranks=%" PRIu64
           " K=%" PRIu64 " edges=%" PRIu64 " wm_extracts=%" PRIu64,
           ex->chunk_reads, ex->cache_hits, ex->bytes_crc, ex->ranks, ex->intervals, ex->edges, ex->wm_extracts);
    if (ex->by_time != 0u)
        printf(" by_time=%" PRIu64, ex->by_time);
    if (ex->by_track != 0u)
        printf(" by_track=%" PRIu64, ex->by_track);
    puts("");
}

/* Which points a question means, from the options --bbox or --poly, --t0 and --t1, --where. Returns 0, or the exit code after saying what is wrong with them. */
static int read_points(const struct options *o, struct area_box *box, struct area_polygon *poly, struct measure *ask)
{
    const char *const bbox = o->text[OPT_BBOX], *const ring = o->text[OPT_POLY], *why = NULL;
    *box = route_world;
    *ask = (struct measure){.box = ring == NULL ? box : NULL, .poly = ring != NULL ? poly : NULL, .has_time = o->has_time, .t0 = o->whole[OPT_T0], .t1 = o->whole[OPT_T1], .where = o->text[OPT_WHERE],
                            .of = o->text[OPT_OF], .by = o->text[OPT_BY], .largest = (uint32_t)o->number[OPT_LIMIT], .every = o->number[OPT_EVERY], .most = UINT64_MAX};
    if (bbox != NULL && ring != NULL)
        return say(2, "cannot combine --bbox with --poly");
    if (bbox != NULL && area_parse_bbox(bbox, box, &why) != 0)
        return bad_argument("--bbox", bbox, why);
    const enum area_status read = ring != NULL ? area_parse_poly_msg(ring, poly, &why) : AREA_OK;
    return read == AREA_OK ? 0 : read == AREA_LIMIT ? file_error(o->args[0], why) : bad_argument("--poly", ring, why);
}

/* gpstiles count: how many points are in a tile, a box, a polygon or everywhere; or what their values say (measure.h). */
static int cmd_count(struct options *o)
{
    static const uint64_t answers = OPT(OF) | OPT(BY) | OPT(EVERY) | OPT(CSV);
    const char *const path = o->args[0];
    struct area_box box;
    struct area_polygon poly;
    struct measure ask;
    if (o->n > 1 && (HAS(o, BBOX) || HAS(o, POLY)))
        return bad_argument("argument", o->args[1], HAS(o, BBOX) ? "cannot combine --bbox with Z X Y" : "cannot combine --poly with Z X Y");
    if (o->n != 4 && (o->n != 1 || (o->given & (answers | OPT(WHERE) | OPT(BBOX) | OPT(POLY))) == 0u))
        return missing("arguments");
    if (HAS(o, LIMIT) && !HAS(o, BY))
        return say(2, "--limit needs --by");
    int status = read_points(o, &box, &poly, &ask);
    if (status != 0)
        return status;
    if (o->n == 4) {
        if (parse_tile(o->args + 1, &ask) != 0)
            return 2;
        const uint64_t side = UINT64_C(1) << (32u - ask.zoom);
        box = (struct area_box){.x0 = (uint32_t)(ask.x * side), .y0 = (uint32_t)(ask.y * side), .x1 = (uint32_t)(ask.x * side + side - 1u), .y1 = (uint32_t)(ask.y * side + side - 1u)};
    }
    struct data d;
    struct tilefile_explain ex = {0};
    struct text out = {0};
    char reason[256], id[SERVER_MAX_ID + 1u];
    uint64_t points = 0u;
    int rc = AREA_OK;
    if ((status = open_data(&d, o, is_gpsm_path(path))) != 0)
        return status;
    name_in_answer(strrchr(path, '/') != NULL ? strrchr(path, '/') + 1 : path, id);
    for (uint64_t rep = 0u; rc == AREA_OK && rep < o->number[OPT_REPEAT]; rep++) {
        tilefile_explain_reset();
        out.length = 0u;
        rc = (o->given & answers) != 0u ? measure_answer(&d.tf, d.m, id, &ask, HAS(o, CSV), &out, reason, sizeof reason)
                                        : measure_points(&d.tf, d.m, &ask, &points, reason, sizeof reason);
        tilefile_explain_get(&ex);
    }
    close_data(&d);
    if (rc != AREA_OK)
        status = no_answer(path, rc, reason);
    else if ((o->given & answers) != 0u)
        (void)sys_fwrite(out.data, 1u, out.length, stdout); /* the end of main() looks whether it went out */
    else
        printf("points=%" PRIu64 "\n", points);
    if (status == 0 && HAS(o, EXPLAIN))
        print_explain(&ex);
    free(out.data);
    return status;
}

struct csv_out {
    struct csv_form form;
    size_t used;
    char data[65536];
};

static int print_row(const struct area_row *row, void *ctx)
{
    struct csv_out *const out = ctx;
    size_t n;
    while ((n = csv_line(&out->form, row, out->data + out->used, sizeof out->data - out->used)) == 0u) {
        const size_t used = out->used;
        out->used = 0u;
        if (sys_fwrite(out->data, 1u, used, stdout) != used)
            return 1; /* the end of main() says why */
    }
    out->used += n;
    return 0;
}

/* gpstiles export FILE [--by-track [--every SEC]] [--bbox ... | --poly ...] [--t0 SEC --t1 SEC] [--where TEXT] [--limit N]: the points themselves as rows. */
static int cmd_export(struct options *o)
{
    const char *const path = o->args[0];
    struct area_box box;
    struct area_polygon poly;
    struct measure ask;
    struct data d;
    struct shown_times t;
    char why[256];
    uint64_t rows;
    int rc = AREA_NO_MEMORY, status = HAS(o, EVERY) && !HAS(o, BY_TRACK) ? say(2, "--every needs --by-track") : read_points(o, &box, &poly, &ask);
    if (status != 0 || (status = open_data(&d, o, is_gpsm_path(path))) != 0)
        return status;
    struct csv_out *const out = sys_calloc(1u, sizeof *out);
    if (out != NULL) {
        out->form = (struct csv_form){.box = &box, .times = manifest_shown_times(d.m, &d.tf, &t) == 0, .values = measure_columns(&d.tf, d.m)};
        const struct measure_list list = {.times = out->form.times, .values = out->form.values != NULL, .tracks = HAS(o, BY_TRACK), .every = ask.every,
                                          .limit = HAS(o, LIMIT) ? o->number[OPT_LIMIT] : UINT64_MAX, .row = print_row, .ctx = out};
        (void)print_row(NULL, out);
        rc = measure_rows(&d.tf, d.m, &ask, &list, &rows, why, sizeof why);
        if (rc == AREA_OK)
            (void)sys_fwrite(out->data, 1u, out->used, stdout);
        free(out);
    }
    close_data(&d);
    return rc != AREA_OK ? no_answer(path, rc, why) : 0;
}

/* Reads all of a zones file. NULL after printing why not. */
static unsigned char *read_zones_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    struct stat st;
    /* one more than there may be: then it is too large; and of a file whose size is known no more than that, as it counts for --mem */
    const size_t room = f != NULL && fstat(fileno(f), &st) == 0 && S_ISREG(st.st_mode) && st.st_size < (off_t)ZONES_MOST_BYTES ? (size_t)st.st_size + 1u
                                                                                                                            : ZONES_MOST_BYTES + 1u;
    unsigned char *data = f == NULL ? NULL : sys_malloc(room);
    *size = data == NULL ? 0u : sys_fread(data, 1u, room, f);
    if (data == NULL || sys_ferror(f)) {
        file_error(path, strerror(errno));
        free(data);
        data = NULL;
    }
    if (f != NULL)
        sys_fclose(f);
    return data;
}

/* gpstiles zones FILE.gpt2|.gpsm ZONES.gpzone [--mem SIZE]: counts the points in each zone at each time, into tables beside the data.
 * gpstiles zones FILE.gpt2|.gpsm ZONES [--t0 SEC --t1 SEC] [--every SEC] [--zone ID] [--csv]: answers from them. */
static int cmd_zones(struct options *o)
{
    const uint64_t mem = o->number[OPT_MEM];
    struct zonal_ask ask = {.has_time = o->has_time, .t0 = o->whole[OPT_T0], .t1 = o->whole[OPT_T1], .every = o->number[OPT_EVERY], .zone = o->text[OPT_ZONE], .csv = HAS(o, CSV)};
    char **const args = o->args;

    /* SET is the name of ZONES.gpzone without its folder and ending. */
    const char *path = args[0], *slash = strrchr(args[1], '/'), *base = slash != NULL ? slash + 1 : args[1], *dot = strrchr(base, '.');
    const int make = dot != NULL && strcmp(dot, ".gpzone") == 0;
    const size_t length = make ? (size_t)(dot - base) : strlen(base);
    char set[ZONES_MOST_SET + 1u] = "", err[256] = "";
    if (length <= ZONES_MOST_SET)
        memcpy(set, base, length);
    if (!server_valid_id(set))
        return bad_argument("zones", args[1], "want ZONES.gpzone to count, or ZONES to ask, with a name of 1 to 32 of a-z 0-9 - _");
    if (make && (o->given & ~OPT(MEM)) != 0u)
        return bad_argument("zones", args[1], "to count, only --mem can be given");
    if (!make && HAS(o, MEM))
        return bad_argument("--mem", set, "only for counting, with ZONES.gpzone");

    struct tilefile tf = {0};
    struct manifest *m = NULL;
    struct zones_file files[MANIFEST_MAX_SEGMENTS];
    struct zones *zones = NULL;
    struct zones_set *tables = NULL;
    struct text out = {0};
    unsigned char *data = NULL;
    size_t count = 1u, size = 0u;
    int status = 1, dir_fd = -1, lock = -1;
    const int is_manifest = is_gpsm_path(path);
    if (make) { /* before anything else is opened: a wrong file of zones is found at once */
        const char *why = NULL;
        data = read_zones_file(args[1], &size);
        zones = data != NULL ? zones_read(data, size, mem, &why) : NULL;
        if (zones == NULL) {
            if (data != NULL)
                file_error(args[1], why);
            free(data);
            return 1;
        }
    }
    /* The folder's lock before a manifest or its segment is opened: or gc takes a segment away that is just being counted, or its new table. */
    int here = manifest_open_folder(path, &dir_fd, &base, err, sizeof err) == 0;
    if (here && make && (is_manifest || manifest_is_segment(base)))
        here = (lock = manifest_lock_folder(dir_fd, err, sizeof err)) >= 0;
    if (here && is_manifest) {
        count = manifest_open_at(dir_fd, base, MANIFEST_UNASKED, &m, err, sizeof err) == 0 ? manifest_zones_files(m, files) : 0u;
    } else if (here) {
        const enum tilefile_status opened = tilefile_open(path, &tf);
        files[0] = (struct zones_file){.name = base, .tf = &tf};
        if (opened != TILEFILE_OK)
            snprintf(err, sizeof err, "%s", tilefile_reason(opened));
        else
            (void)tilefile_header_fingerprint(&tf, &files[0].fp1, &files[0].fp2); /* a .gpt has none, and no tables */
        count = opened == TILEFILE_OK;
    }
    if (!here || count == 0u) {
        file_error(path, err);
    } else if (make) {
        struct zones_result sum;
        struct text made = {0};
        sigset_t before;
        temp_handle_signals();
        const size_t done = zones_make(zones, set, dir_fd, files, count, mem, &made, &sum, err, sizeof err);
        status = done < count ? file_error(files[done].name, err) : 0;
        temp_hold_signals(&before);
        if (status == 0 && zones_place(dir_fd, &made, err, sizeof err) != 0)
            status = file_error(path, err);
        zones_end(dir_fd, &made, status == 0);
        pthread_sigmask(SIG_SETMASK, &before, NULL);
        if (status == 0)
            printf("tables=%zu points=%" PRIu64 " in_any_zone=%" PRIu64 " in_several_zones=%" PRIu64 " bytes=%" PRIu64 "\n", count, sum.points,
                   sum.in_any, sum.in_several, sum.bytes);
    } else if ((tables = zones_open_set(dir_fd, set, 1, files, count, &status, err, sizeof err)) == NULL) {
        status = 1;
        file_error(path, err);
    } else {
        char id[SERVER_MAX_ID + 1u];
        struct shown_times times;
        name_in_answer(base, id);
        (void)manifest_shown_times(m, &tf, &times);
        ask.seconds = times.seconds;
        ask.first = times.min;
        ask.last = times.max;
        const enum zonal_status answer = zonal_answer((const struct ztable *const *)tables->table, count, id, set, &ask, &out);
        status = answer != ZONAL_OK ? file_error(path, zonal_reason(answer, NULL)) : 0;
        if (status == 0)
            (void)sys_fwrite(out.data, 1u, out.length, stdout); /* the end of main() looks whether it went out */
    }
    free(out.data);
    zones_close_set(tables);
    zones_free(zones);
    free(data);
    if (is_manifest)
        manifest_close(m);
    else
        tilefile_close(&tf);
    if (lock >= 0)
        close(lock);
    if (dir_fd >= 0)
        close(dir_fd);
    return status;
}

/* Draws a map tile as the server does. Returns 0, or the exit code after printing why not. */
static int draw_tile(const struct data *d, const char *path, const struct measure *ask, unsigned char **png, size_t *size, uint64_t *points)
{
    const struct build_header *const h = d->m != NULL ? &d->m->header : &d->tf.header;
    struct measured none = {0}; /* there is no column to add up */
    char why[256];
    int owned = 0;
    uint64_t *const counts = tilefile_counts_acquire(&owned);
    int rc = counts == NULL ? AREA_NO_MEMORY : measure_tile(&d->tf, d->m, ask, counts, points, &none, why, sizeof why);
    if (rc == AREA_OK && render_png(counts, h->max_pixel_count[ask->zoom], png, size) != 0)
        rc = AREA_NO_MEMORY;
    measured_free(&none);
    tilefile_counts_release(counts, owned);
    return rc == AREA_OK ? 0 : no_answer(path, rc, why);
}

static int cmd_render(struct options *o)
{
    const char *const path = o->args[0], *const out_path = o->text[OPT_OUT];
    struct measure ask = {.has_time = o->has_time, .t0 = o->whole[OPT_T0], .t1 = o->whole[OPT_T1]};
    if (parse_tile(o->args + 1, &ask) != 0)
        return 2;
    if (same_file(path, out_path)) /* the rename would replace the dataset with a picture */
        return bad_argument("-o", out_path, "it is also the input file");
    /* Pin and validate the output destination before opening or drawing the input dataset. */
    struct temp_output tmp;
    if (open_temp_beside(out_path, &tmp) != 0)
        return 1;
    struct data d;
    struct tilefile_explain ex = {0};
    unsigned char *png = NULL;
    size_t size = 0;
    uint64_t points = 0;
    int status = same_file_at(path, tmp.dir_fd, tmp.out_name) ? bad_argument("-o", out_path, "it is also the input file") : open_data(&d, o, is_gpsm_path(path));
    if (status == 0) {
        for (uint64_t rep = 0u; status == 0 && rep < o->number[OPT_REPEAT]; rep++) {
            free(png);
            png = NULL;
            tilefile_explain_reset();
            status = draw_tile(&d, path, &ask, &png, &size, &points);
            tilefile_explain_get(&ex);
        }
        close_data(&d);
    }
    errno = 0;
    if (status == 0 && sys_fwrite(png, 1, size, tmp.fp) != size)
        status = file_error(out_path, strerror(errno != 0 ? errno : EIO));
    status = close_temp(&tmp, out_path, status);
    status = finish_temp(&tmp, out_path, status);
    free(png);
    if (status == 0) {
        printf("points=%" PRIu64 " bytes=%zu\n", points, size);
        if (HAS(o, EXPLAIN))
            print_explain(&ex);
    }
    return status;
}

#define BENCH_TILES 100 /* renders timed per zoom */

static int compare_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static int cmd_bench(struct options *o)
{
    const char *const path = o->args[0];
    struct measure ask = {.has_time = o->has_time, .t0 = o->whole[OPT_T0], .t1 = o->whole[OPT_T1]};
    struct data d;
    int status = open_data(&d, o, 0);
    if (status != 0)
        return status;
    const uint64_t count = d.tf.header.count;
    if (count == 0u)
        status = file_error(path, "has no points to time");
    else
        puts("zoom renders tiles p50_ms p99_ms max_ms points_per_render");
    for (ask.zoom = 0u; status == 0 && ask.zoom <= GEO_MAX_ZOOM; ask.zoom++) {
        double ms[BENCH_TILES];
        struct geo_tile timed[BENCH_TILES];
        uint64_t points_total = 0;
        int distinct = 0;
        for (unsigned k = 0; status == 0 && k < BENCH_TILES; k++) {
            uint64_t code = 0;
            const int read = tilefile_read_code(&d.tf, count / BENCH_TILES * k + count % BENCH_TILES * k / BENCH_TILES, &code);
            if (read != 0) {
                status = no_answer(path, read == -2 ? AREA_NO_MEMORY : AREA_DATA_ERROR, NULL);
                break;
            }
            timed[k] = geo_tile_of(code, ask.zoom);
            ask.x = timed[k].x;
            ask.y = timed[k].y;
            unsigned j = 0u;
            while (timed[j].x != ask.x || timed[j].y != ask.y)
                j++;
            distinct += j == k;
            struct timespec start, end;
            unsigned char *png = NULL;
            size_t size;
            uint64_t points = 0u;
            clock_gettime(CLOCK_MONOTONIC, &start);
            status = draw_tile(&d, path, &ask, &png, &size, &points);
            clock_gettime(CLOCK_MONOTONIC, &end);
            free(png);
            ms[k] = mono_elapsed_sec(&start, &end) * 1e3;
            points_total += points;
        }
        if (status == 0) {
            qsort(ms, BENCH_TILES, sizeof ms[0], compare_double);
            printf("%" PRIu32 " %d %d %.2f %.2f %.2f %" PRIu64 "\n", ask.zoom, BENCH_TILES, distinct, ms[BENCH_TILES / 2 - 1], ms[(BENCH_TILES * 99 + 99) / 100 - 1],
                   ms[BENCH_TILES - 1], points_total / BENCH_TILES);
        }
    }
    close_data(&d);
    return status;
}

/* Prints what has become of a manifest, or why nothing has. Returns the exit code. */
static int told_commit(const char *path, int failed, const char *err, const struct manifest_commit_info *info)
{
    if (failed)
        return file_error(path, err[0] != '\0' ? err : "failed");
    printf("generation=%" PRIu64 " segments=%" PRIu32 " points=%" PRIu64 " bytes=%" PRIu64, info->generation, info->seg_count, info->total_points, info->total_bytes);
    print_rollup(info->rollup_segments, info->rollup_removed);
    return 0;
}

/* Begins a command that changes a manifest. Returns 0, or 2 after printing why its first argument can't be one. */
static int change_manifest(const struct options *o)
{
    temp_handle_signals();
    return is_gpsm_path(o->args[0]) ? 0 : bad_argument("manifest", o->args[0], "want a NAME.gpsm path");
}

static int cmd_manifest_add(struct options *o)
{
    struct manifest_commit_info info;
    char err[192] = "";
    return change_manifest(o) != 0
               ? 2
               : told_commit(o->args[0], manifest_cmd_add(o->args[0], (const char *const *)o->args + 1, (size_t)o->n - 1u, &info, err, sizeof err) != 0, err, &info);
}

static int cmd_manifest_drop(struct options *o)
{
    const enum option by = HAS(o, BEFORE) ? OPT_BEFORE : HAS(o, SLOT) ? OPT_SLOT : OPT_FILE;
    const enum manifest_drop_kind kind = by == OPT_BEFORE ? MANIFEST_DROP_BEFORE : by == OPT_SLOT ? MANIFEST_DROP_SLOT : MANIFEST_DROP_FILE;
    struct manifest_commit_info info;
    uint32_t dropped = 0u;
    char err[192] = "";
    if (o->given == 0u)
        return missing("arguments");
    if (o->given != UINT64_C(1) << by)
        return say(2, "want only one of --before, --slot and --file");
    if (change_manifest(o) != 0)
        return 2;
    const int failed = manifest_cmd_drop(o->args[0], kind, o->whole[by], o->text[OPT_FILE], &info, &dropped, err, sizeof err) != 0;
    if (!failed)
        printf("dropped=%" PRIu32 " ", dropped);
    return told_commit(o->args[0], failed, err, &info);
}

static int cmd_manifest_gc(struct options *o)
{
    uint32_t removed = 0u, kept = 0u;
    char err[192] = "";
    if (change_manifest(o) != 0)
        return 2;
    if (manifest_cmd_gc(o->args[0], HAS(o, DRY_RUN), &removed, &kept, err, sizeof err) != 0)
        return told_commit(o->args[0], 1, err, NULL);
    printf("removed=%" PRIu32 " kept=%" PRIu32 "%s\n", removed, kept, HAS(o, DRY_RUN) ? " dry_run=1" : "");
    return 0;
}

/* None of the three above. */
static int cmd_manifest(struct options *o)
{
    return o->n == 0 ? missing("subcommand") : bad_argument("subcommand", o->args[0], "want add, drop, or gc");
}

static int cmd_merge(struct options *o)
{
    const struct manifest_merge_opts opts = {.mem_bytes = o->number[OPT_MEM], .mem_given = HAS(o, MEM), .tmp_dir = o->text[OPT_TMP], .has_grid = HAS(o, GRID),
                                             .grid_anchor = o->whole[OPT_GRID], .grid_step = (uint32_t)o->number[OPT_GRID], .by_time = HAS(o, BY_TIME),
                                             .tracks = o->text[OPT_TRACKS]};
    const char *const first = o->args[0], *const out_path = o->text[OPT_OUT];
    const int one = o->n == 1 && is_gpsm_path(first);
    struct manifest_commit_info info;
    char err[192] = "";
    temp_handle_signals();
    if (HAS(o, ROLLUP)) {
        if (!one || (o->given & (OPT(COMPACT) | OPT(GRID) | OPT(BY_TIME) | OPT(TRACKS) | OPT(OUT))) != 0u)
            return bad_argument("--rollup", first, "want one MANIFEST.gpsm, and no --compact, --grid, --by-time, --tracks or -o");
        const int failed = manifest_cmd_rollup(first, &opts, &info, err, sizeof err) != 0;
        info.rollup_removed = 0;
        return told_commit(first, failed, err, &info);
    }
    if (HAS(o, COMPACT)) {
        const char *const dst = out_path != NULL ? out_path : first;
        uint32_t before = 0u;
        if (!one)
            return bad_argument("--compact", first, "want one input MANIFEST.gpsm");
        if (HAS(o, GRID))
            return say(2, "--compact preserves the manifest grid and cannot be combined with --grid");
        if (!is_gpsm_path(dst))
            return bad_argument("-o", dst, "with --compact, want a NAME.gpsm output");
        if (manifest_cmd_merge_compact(first, dst, &opts, &info, &before, err, sizeof err) != 0)
            return told_commit(dst, 1, err, NULL);
        printf("before_segments=%" PRIu32 " segments=%" PRIu32 " generation=%" PRIu64 " points=%" PRIu64 " bytes=%" PRIu64, before, info.seg_count, info.generation,
               info.total_points, info.total_bytes);
        print_rollup(info.rollup_segments, info.rollup_removed);
        return 0;
    }
    if (out_path == NULL)
        return missing("-o OUT.gpt2");
    if (is_gpsm_path(out_path))
        return say(2, "use --compact to write a .gpsm manifest, or -o OUT.gpt2 to merge into one .gpt2");
    uint64_t points = 0u, bytes = 0u;
    if (manifest_cmd_merge_to_gpt2((const char *const *)o->args, (size_t)o->n, out_path, &opts, &points, &bytes, err, sizeof err) != 0)
        return told_commit(out_path, 1, err, NULL);
    printf("points=%" PRIu64 " bytes=%" PRIu64 "\n", points, bytes);
    return 0;
}

/* Why `url` can't be the value of --basemap, or NULL. Its origin goes into the page's Content-Security-Policy
 * header and the URL into JSON and Leaflet, so nothing in it may end a header, a directive or a string. */
static const char *basemap_problem(char *url)
{
    const char *want = "want none or http(s)://HOST[:PORT]/PATH, {z} {x} {y} once each, one host (no {s}), no #";
    if (strcmp(url, "none") == 0)
        return NULL;
    size_t braces = 0u;
    for (const char *p = url; *p != '\0'; p++) {
        if ((unsigned char)*p - 0x21u > 0x5du)
            return want;
        braces += *p == '{';
    }
    char *scheme_end = strstr(url, "://"), *path = scheme_end != NULL ? strchr(scheme_end + 3, '/') : NULL;
    if (strlen(url) > 512u || braces != 3u || strpbrk(url, "\"'<>;,\\#") != NULL || strstr(url, "{z}") == NULL ||
        strstr(url, "{x}") == NULL || strstr(url, "{y}") == NULL || path == NULL)
        return want;
    *path = '\0'; /* the origin alone, for a moment */
    int ok = server_valid_frame_origin(url);
    *path = '/';
    return ok ? NULL : want;
}

static int valid_cors_origin(const char *s)
{
    size_t len = strlen(s);
    if (len == 0u || len > SERVER_MAX_CORS_ORIGIN)
        return 0;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x20u || c >= 0x7fu || c == ',')
            return 0;
    }
    return 1;
}

static int valid_allow_host(const char *s)
{
    size_t len = strlen(s);
    if (len == 0u || len > 128u || s[0] == '.' || s[0] == '-' || s[len - 1u] == '.' || s[len - 1u] == '-')
        return 0;
    for (size_t i = 0u; i < len; i++) {
        char c = s[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
        if (!ok || (c == '.' && i > 0u && s[i - 1u] == '.'))
            return 0;
    }
    return 1;
}

/* The dataset's id: the name of its file without the ending. Returns 0, or -1: it can't be one. */
static int dataset_id(const char *path, char id[SERVER_MAX_ID + 1u])
{
    const char *const slash = strrchr(path, '/'), *const name = slash != NULL ? slash + 1 : path, *const dot = strrchr(name, '.');
    const size_t length = dot != NULL ? (size_t)(dot - name) : 0u;
    if (dot == NULL || length > SERVER_MAX_ID || (strcmp(dot, ".gpt") != 0 && strcmp(dot, ".gpt2") != 0 && strcmp(dot, ".gpsm") != 0))
        return -1;
    memcpy(id, name, length);
    id[length] = '\0';
    return server_valid_id(id) ? 0 : -1;
}

/* The address to listen at. */
static const char *host_of(const struct options *o)
{
    return HAS(o, HOST) ? o->text[OPT_HOST] : "127.0.0.1";
}

/* gpstiles serve ...: opens every dataset and serves them until killed (DESIGN §9.1, §9.2). */
static int cmd_serve(struct options *o)
{
    const char *const cors = o->text[OPT_CORS], *const frame = o->text[OPT_FRAME_ORIGIN], *const credit = o->text[OPT_CREDIT], *allow_hosts[OPTIONS_MANY];
    char *const basemap = o->text[OPT_BASEMAP], **const files = o->args;
    const char *const why = basemap != NULL ? basemap_problem(basemap) : NULL;
    const unsigned cache_mib = (unsigned)o->number[OPT_CACHE_MIB];
    const int count = o->n;
    if (cors != NULL && !valid_cors_origin(cors))
        return bad_argument("--cors", cors, "want '*' or an origin such as https://example.com (<= 128 chars)");
    for (unsigned h = 0u; h < o->many; h++) {
        allow_hosts[h] = o->each[h].value;
        if (!valid_allow_host(allow_hosts[h]))
            return bad_argument("--allow-host", allow_hosts[h], "want a hostname such as maps.example.com (no port)");
    }
    if (frame != NULL && !server_valid_frame_origin(frame))
        return bad_argument("--allow-frame-origin", frame, "want an http(s)://host[:port] origin (DNS or IPv4, no path/query/whitespace)");
    if (why != NULL)
        return bad_argument("--basemap", basemap, why);
    /* A URL starts with h; the only other value is none. */
    if (credit != NULL && (basemap == NULL || *basemap == 'n' || *credit == '\0' || strlen(credit) > 200u || !text_is_plain(credit, strlen(credit))))
        return bad_argument("--basemap-credit", credit, "want 1-200 bytes of UTF-8, no controls, and --basemap URL");
    if (count > SERVER_MAX_DATASETS)
        return bad_argument("argument", files[SERVER_MAX_DATASETS], "at most 32 dataset files");
    static struct dataset datasets[SERVER_MAX_DATASETS];
    size_t manifest_count = 0u, single_count = 0u;
    for (int d = 0; d < count; d++) {
        const char *const path = files[d];
        if (dataset_id(path, datasets[d].id) != 0)
            return bad_argument("file name", path, "want NAME.gpt, NAME.gpt2, or NAME.gpsm: its NAME, 1 to 32 of a-z 0-9 - _, is the dataset id");
        for (int e = 0; e < d; e++) {
            if (strcmp(datasets[e].id, datasets[d].id) == 0)
                return bad_argument("file name", path, "two files have the same dataset id");
        }
        if (is_gpsm_path(path)) {
            datasets[d].manifest_path = path;
            manifest_count++;
        } else {
            single_count++;
        }
    }
    if (manifest_count > 0u) {
        uint64_t need_fds = 64u + (uint64_t)SERVER_MAX_CONNECTIONS + (uint64_t)single_count +
                            (uint64_t)manifest_count +
                            2u * (1u + (uint64_t)MANIFEST_MAX_FILES) * (uint64_t)manifest_count;
        struct rlimit rl;
        if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
            rlim_t target = (rl.rlim_max != RLIM_INFINITY) ? rl.rlim_max : (rlim_t)need_fds;
            if (target > rl.rlim_cur && (uint64_t)rl.rlim_cur < need_fds * 2u) {
                if (target > (rlim_t)(need_fds * 2u))
                    target = (rlim_t)(need_fds * 2u);
                rl.rlim_cur = target;
                (void)setrlimit(RLIMIT_NOFILE, &rl);
            }
            if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY && (uint64_t)rl.rlim_cur < need_fds) {
                return say(1, "RLIMIT_NOFILE (%" PRIu64 ") is too low for %zu manifest dataset(s) (need at least %" PRIu64 " open files; raise ulimit -n)", (uint64_t)rl.rlim_cur, manifest_count, need_fds);
            }
        }
    }
    struct blkcache *cache = NULL;
    if (cache_mib > 0u) {
        cache = blkcache_new(cache_mib);
        if (cache == NULL) {
            return say(1, "out of memory allocating block cache");
        }
    }
    for (int d = 0; d < count; d++) {
        if (datasets[d].manifest_path != NULL)
            continue;
        datasets[d].path = files[d];
        if (open_gpt(files[d], &datasets[d].file) != 0) {
            for (int e = 0; e < d; e++) {
                if (datasets[e].manifest_path == NULL)
                    tilefile_close(&datasets[e].file);
            }
            blkcache_free(cache);
            return 1;
        }
        tilefile_set_cache(&datasets[d].file, cache);
    }
    struct server_opts sopts = {
        .cache = cache,
        .access_log = HAS(o, ACCESS_LOG),
        .cors_origin = cors,
        .allow_hosts = o->many > 0u ? allow_hosts : NULL,
        .allow_host_count = o->many,
        .public_cache = HAS(o, PUBLIC_CACHE),
        .frame_origin = frame,
        .basemap = basemap,
        .basemap_credit = credit,
    };
    int rc = server_run_opts(host_of(o), (unsigned)o->number[OPT_PORT], (unsigned)o->number[OPT_TIMEOUT], datasets, (size_t)count, &sopts);
    for (int d = 0; d < count; d++) {
        if (datasets[d].manifest_path == NULL)
            tilefile_close(&datasets[d].file);
    }
    blkcache_free(cache);
    return rc;
}

/* Returns 1 iff binding `host:port` currently fails with EADDRINUSE. */
static int port_is_busy(const char *host, unsigned port)
{
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1)
        return 0;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return 0;
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    int busy = (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0 && errno == EADDRINUSE);
    close(fd);
    return busy;
}

/* gpstiles demo: builds synthetic timed global flights (.gpt2) with zero downloads and serves them. */
static int cmd_demo(struct options *o)
{
    const uint64_t count = o->number[OPT_COUNT], seed = o->number[OPT_SEED];
    const char *const host = host_of(o), *const out_path = o->text[OPT_OUT];
    unsigned port = (unsigned)o->number[OPT_PORT];
    const unsigned cache_mib = (unsigned)o->number[OPT_CACHE_MIB];
    const int no_serve = HAS(o, NO_SERVE);
    if (no_serve && out_path == NULL)
        return missing("-o OUT.gpt2");

    struct timespec t_start, t_built;
    clock_gettime(CLOCK_MONOTONIC, &t_start);

    struct temp_output tmp = {0};
    tmp.dir_fd = -1;
    char *owned_dir = NULL;
    char *ephemeral_path = NULL;
    int ephemeral_dir_fd = -1;
    const char *ephemeral_name = NULL;
    const char *tmp_folder = NULL;
    int run_dir_fd = -1;

    if (out_path != NULL) {
        if (open_temp_beside(out_path, &tmp) != 0)
            return 1;
        owned_dir = folder_of(out_path);
        if (owned_dir == NULL) {
            int st = close_temp(&tmp, out_path, 1);
            finish_temp(&tmp, out_path, st);
            return file_error(out_path, strerror(ENOMEM));
        }
        tmp_folder = owned_dir;
        run_dir_fd = tmp.dir_fd;
    } else {
        const char *env_tmp = getenv("TMPDIR");
        const char *base_tmp = (env_tmp != NULL && env_tmp[0] != '\0') ? env_tmp : "/tmp";
        size_t blen = strlen(base_tmp);
        while (blen > 1 && base_tmp[blen - 1] == '/')
            blen--;
        owned_dir = sys_malloc(blen + 1u);
        if (owned_dir == NULL) {
            return say(1, "out of memory");
        }
        memcpy(owned_dir, base_tmp, blen);
        owned_dir[blen] = '\0';
        tmp_folder = owned_dir;

        int dfd;
        while ((dfd = open(tmp_folder, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0 && errno == EINTR)
            ;
        if (dfd < 0) {
            int err = errno;
            file_error(tmp_folder, strerror(err));
            free(owned_dir);
            return 1;
        }
        static const char pat[] = "/gpstiles-demo-XXXXXX.gpt2";
        ephemeral_path = sys_malloc(blen + sizeof pat);
        if (ephemeral_path == NULL) {
            close(dfd);
            free(owned_dir);
            return say(1, "out of memory");
        }
        memcpy(ephemeral_path, tmp_folder, blen);
        memcpy(ephemeral_path + blen, pat, sizeof pat);
        const char *rel = ephemeral_path + blen + 1u;
        char *xs = ephemeral_path + blen + 15u; /* points at "XXXXXX" */
        temp_handle_signals();
        int fd = temp_create(dfd, rel, xs);
        int open_err = errno;
        FILE *fp = NULL;
        if (fd >= 0) {
            fp = sys_fdopen(fd, "w+b");
            if (fp == NULL)
                open_err = errno;
        }
        if (fp == NULL) {
            if (fd >= 0) {
                close(fd);
                (void)unlinkat(dfd, rel, 0);
            }
            close(dfd);
            file_error(ephemeral_path, strerror(open_err != 0 ? open_err : EIO));
            free(ephemeral_path);
            free(owned_dir);
            return 1;
        }
        tmp.fp = fp;
        ephemeral_dir_fd = dfd;
        ephemeral_name = rel;
        run_dir_fd = dfd;
    }

    const char *out_display = out_path != NULL ? out_path : ephemeral_path;
    FILE *pts_fp = NULL, *runs_fp = NULL;
    struct build *b = NULL;
    struct build_header header;
    memset(&header, 0, sizeof header);
    size_t runs_used = 0;
    int status = 1;

    if (!no_serve) {
        say(0, "generating %" PRIu64 " synthetic timed global flights (.gpt2)...", count);
    }
    pts_fp = open_run_file(run_dir_fd, tmp_folder);
    if (pts_fp == NULL)
        goto build_cleanup;
    runs_fp = open_run_file(run_dir_fd, tmp_folder);
    if (runs_fp == NULL)
        goto build_cleanup;

    errno = 0;
    if (demo_write_timed_pts(pts_fp, count, seed) != 0 || sys_fflush(pts_fp) != 0 ||
        sys_fseeko(pts_fp, 0, SEEK_SET) != 0) {
        status = file_error(tmp_folder, strerror(errno != 0 ? errno : EIO));
        goto build_cleanup;
    }

    uint64_t sort_bytes = count * IMPORT_TIMED_RECORD_SIZE;
    if (sort_bytes < 64u * 1024u)
        sort_bytes = 64u * 1024u;
    if (sort_bytes > 512u * MIB)
        sort_bytes = 512u * MIB;
    b = build_start((size_t)(sort_bytes / sizeof(uint64_t)), runs_fp);
    if (b == NULL) {
        status = build_failed(BUILD_NO_MEMORY, 0, NULL, out_display, tmp_folder, 0);
        goto build_cleanup;
    }
    errno = 0;
    enum build_status br = build_add_mode(b, pts_fp, 2);
    if (br != BUILD_OK) {
        status = build_failed(br, errno, NULL, out_display, tmp_folder, 0);
        goto build_cleanup;
    }
    uint32_t min_step = 0u;
    struct build_tmp_ctx tctx = {.dir_fd = run_dir_fd, .folder = tmp_folder};
    struct build_finish_opts fopts = {
        .format = BUILD_FORMAT_V2,
        .pyr_thresh = 0,
        .time_step = 60u,
        .min_time_step_out = &min_step,
        .open_tmp = open_build_tmp,
        .tmp_ctx = &tctx,
    };
    errno = 0;
    br = build_finish_opts(b, tmp.fp, &fopts, &header, &runs_used);
    status = br == BUILD_OK ? 0 : build_failed(br, errno, NULL, out_display, tmp_folder, min_step);

build_cleanup:
    build_free(b);
    if (pts_fp != NULL)
        sys_fclose(pts_fp);
    if (runs_fp != NULL)
        sys_fclose(runs_fp);
    if (tmp.fp != NULL)
        status = close_temp(&tmp, out_display, status);
    if (out_path != NULL) {
        status = finish_temp(&tmp, out_path, status);
    } else if (status != 0 && ephemeral_dir_fd >= 0) {
        (void)unlinkat(ephemeral_dir_fd, ephemeral_name, 0);
        close(ephemeral_dir_fd);
        ephemeral_dir_fd = -1;
    }
    free(owned_dir);
    owned_dir = NULL;
    if (status != 0) {
        free(ephemeral_path);
        return status;
    }

    const char *serve_path = out_path != NULL ? out_path : ephemeral_path;
    struct stat dst;
    uint64_t fbytes = (stat(serve_path, &dst) == 0 && dst.st_size >= 0) ? (uint64_t)dst.st_size : 0u;
    clock_gettime(CLOCK_MONOTONIC, &t_built);

    if (no_serve) {
        printf("points=%" PRIu64 " bytes=%" PRIu64 "\n", header.count, fbytes);
        free(ephemeral_path);
        return 0;
    }

    say(0, "built %" PRIu64 " points (%.1f MB) in %.2fs — press Ctrl-C to stop", header.count, (double)fbytes / (1024.0 * 1024.0), mono_elapsed_sec(&t_start, &t_built));

    static struct dataset ds;
    if (out_path == NULL || !ends_with(out_path, ".gpt2") || dataset_id(out_path, ds.id) != 0)
        strcpy(ds.id, "demo");

    int rc = 1;
    struct blkcache *cache = NULL;
    if (open_gpt(serve_path, &ds.file) == 0) {
        if (cache_mib > 0u) {
            cache = blkcache_new(cache_mib);
            if (cache == NULL) {
                say(1, "out of memory allocating block cache");
                tilefile_close(&ds.file);
                goto serve_cleanup;
            }
            tilefile_set_cache(&ds.file, cache);
        }
        if (!HAS(o, PORT) && port_is_busy(host, port)) {
            say(0, "port %u is in use; picking a free port", port);
            port = 0;
        }
        struct server_opts sopts = {.cache = cache, .access_log = 0};
        rc = server_run_opts(host, port, SERVER_TIMEOUT_SECONDS, &ds, 1u, &sopts);
        tilefile_close(&ds.file);
        blkcache_free(cache);
    }

serve_cleanup:
    if (ephemeral_dir_fd >= 0) {
        (void)unlinkat(ephemeral_dir_fd, ephemeral_name, 0);
        close(ephemeral_dir_fd);
    }
    free(ephemeral_path);
    return rc;
}

/* The end of every command: if its printed result couldn't be written (stdout closed, disk full), the
 * command fails instead of reporting success. Returns status, or 1. */
static int finish_output(int status)
{
    errno = 0;
    if (sys_fflush(stdout) != 0 || sys_ferror(stdout)) {
        say(1, "can't write the result: %s", strerror(errno != 0 ? errno : EIO));
        return status == 0 ? 1 : status;
    }
    return status;
}

/* Prints a command's help. Returns 0, or 1 if there is none to print (no memory) or it can't be written. */
static int print_help(const char *help)
{
    if (help == NULL)
        return say(1, "out of memory");
    fputs(help, stdout);
    return finish_output(0);
}

static int is_help_flag(const char *arg)
{
    return strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0;
}

static int cmd_version(struct options *o)
{
    (void)o;
    printf("gpstiles %s\n", GPSTILES_VERSION);
    return 0;
}

#define WINDOW (OPT(T0) | OPT(T1))
#define CACHED (OPT(CACHE_MIB) | OPT(REPEAT) | OPT(EXPLAIN))

/* Every command: how many arguments it takes beside options, which options it knows, and which of them it can't do without. src/help.txt tells the same to people. */
static const struct {
    char name[14];
    uint8_t least, most;
    uint64_t may, must;
    int (*run)(struct options *o);
} commands[] = {
    {"version", 0, 0, 0, 0, cmd_version},
    {"demo", 0, 0, OPT(COUNT) | OPT(SEED) | OPT(HOST) | OPT(PORT) | OPT(CACHE_MIB) | OPT(OUT) | OPT(NO_SERVE), 0, cmd_demo},
    {"where", 2, 2, OPT(ZOOM), OPT(ZOOM), cmd_where},
    {"import", 1, FILES_BEHIND, OPT(LON_COL) | OPT(LAT_COL) | OPT(TIME_COL) | OPT(POLYLINE) | OPT(GPX) | OPT(RAW) | OPT(VALUE) | OPT(CATEGORY) | OPT(NAMES) | OPT(DELIM) | OPT(SKIP) | OPT(STRICT) | OPT(OUT),
     OPT(OUT), cmd_import},
    {"build", 1, FILES_BEHIND, OPT(MEM) | OPT(TMP) | OPT(FORMAT) | OPT(TIME_STEP) | OPT(GRID) | OPT(SLOT) | OPT(BY_TIME) | OPT(SECONDS) | OPT(TRACKS) | OPT(OUT), OPT(OUT), cmd_build},
    {"manifest add", 2, FILES_BEHIND, 0, 0, cmd_manifest_add},
    {"manifest drop", 1, 1, OPT(BEFORE) | OPT(SLOT) | OPT(FILE), 0, cmd_manifest_drop},
    {"manifest gc", 1, 1, OPT(DRY_RUN), 0, cmd_manifest_gc},
    {"manifest", 0, FILES_BEHIND, 0, 0, cmd_manifest},
    {"merge", 1, FILES_BEHIND, OPT(MEM) | OPT(TMP) | OPT(COMPACT) | OPT(ROLLUP) | OPT(GRID) | OPT(BY_TIME) | OPT(TRACKS) | OPT(OUT), 0, cmd_merge},
    {"info", 1, 1, 0, 0, cmd_info},
    {"verify", 1, 1, 0, 0, cmd_verify},
    {"count", 1, 4, WINDOW | OPT(BBOX) | OPT(POLY) | OPT(WHERE) | OPT(OF) | OPT(BY) | OPT(LIMIT) | OPT(EVERY) | OPT(CSV) | CACHED, 0, cmd_count},
    {"export", 1, 1, WINDOW | OPT(BBOX) | OPT(POLY) | OPT(WHERE) | OPT(BY_TRACK) | OPT(EVERY) | OPT(LIMIT) | OPT(CACHE_MIB), 0, cmd_export},
    {"zones", 2, 2, WINDOW | OPT(MEM) | OPT(EVERY) | OPT(ZONE) | OPT(CSV), 0, cmd_zones},
    {"render", 4, 4, WINDOW | CACHED | OPT(OUT), OPT(OUT), cmd_render},
    {"bench", 1, 1, WINDOW | OPT(CACHE_MIB), 0, cmd_bench},
    {"serve", 1, FILES_BEHIND, OPT(HOST) | OPT(PORT) | OPT(TIMEOUT) | OPT(CACHE_MIB) | OPT(ACCESS_LOG) | OPT(CORS) | OPT(ALLOW_HOST) | OPT(FRAME_ORIGIN) | OPT(PUBLIC_CACHE) | OPT(BASEMAP) | OPT(CREDIT),
     0, cmd_serve},
};

static int run(int argc, char **argv)
{
    if (argc < 2) {
        fputs("gpstiles: missing command (try 'gpstiles help')\n", stderr);
        return 2;
    }
    const char *const name = strcmp(argv[1], "--version") == 0 ? "version" : argv[1];
    if (strcmp(name, "help") == 0 || is_help_flag(name)) {
        const char *const help = strcmp(name, "help") == 0 && argc == 3 ? help_for(argv[2]) : NULL;
        cli_command = "help";
        return print_help(help != NULL ? help : help_for("help"));
    }
    for (size_t i = 0u; i < sizeof commands / sizeof commands[0]; i++) {
        const char *const its = commands[i].name;
        const size_t first = strcspn(its, " "); /* `manifest add` has two words */
        const int words = its[first] == ' ' ? 2 : 1;
        if (strlen(name) != first || memcmp(name, its, first) != 0 || (words == 2 && (argc < 3 || strcmp(argv[2], its + first + 1u) != 0)))
            continue;
        cli_command = its;
        if (argc == words + 2 && is_help_flag(argv[words + 1]))
            return print_help(help_for(its));
        struct options o;
        const int wrong = options_read(&o, commands[i].may, commands[i].must, commands[i].least, commands[i].most, argc - words - 1, argv + words + 1);
        return wrong != 0 ? wrong : finish_output(commands[i].run(&o));
    }
    char shown[65];
    printable_copy(shown, sizeof shown, name);
    fprintf(stderr, "gpstiles: unknown command '%s' (try 'gpstiles help')\n", shown);
    return 2;
}

int main(int argc, char **argv)
{
    int status = run(argc, argv);
    threadctx_end();
    return status;
}
