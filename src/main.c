/* gpstiles: command-line entry point. Commands are added step by step (DESIGN §9.1).
 * Exit codes: 0 = ok, 1 = a file can't be read or written, 2 = usage error (unknown command,
 * bad arguments). Errors are one line on stderr. */
#define _POSIX_C_SOURCE 200809L /* stat, mkstemp, fdopen with -std=c11 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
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
#include "demo.h"
#include "geo.h"
#include "import.h"
#include "manifest.h"
#include "render.h"
#include "server.h"
#include "threadctx.h"
#include "tilefile.h"
#include "verify.h"
#include "version.h"
#include "sys.h"

#ifndef GPSTILES_VERSION
#define GPSTILES_VERSION "2.3.1-dev"
#endif

/* Copies at most size-1 bytes of an untrusted argument, replacing control characters with '?',
 * so echoing it can't split the error over several lines or send terminal escape codes. */
static void printable_copy(char *out, size_t size, const char *in)
{
    size_t n = 0;
    for (; n + 1 < size && in[n] != '\0'; n++) {
        unsigned char c = (unsigned char)in[n];
        out[n] = (c < 0x20 || c == 0x7f) ? '?' : (char)c;
    }
    out[n] = '\0';
}

static void print_usage(void)
{
    fputs("usage: gpstiles <command> [arguments]\n"
          "\n"
          "commands:\n"
          "  help                     show this message\n"
          "  version, --version       print the gpstiles version\n"
          "  demo [--count N] [--port 8080] [--host 127.0.0.1] [-o OUT.gpt2] [--no-serve]\n"
          "                           generate 2M synthetic timed global flights (.gpt2) and open the map\n"
          "  where LON LAT --zoom Z   print the map tile zoom/x/y for a place\n"
          "  import (--lon-col C --lat-col C | --polyline C | --gpx | --raw 16|24) [--time-col C] [--delim D] [--skip N] [--strict] -o OUT.pts FILE...\n"
          "                           read CSV/TSV rows (column number or header name), polylines, GPX, or raw LE f64/i64 into .pts\n"
          "  build [--mem SIZE] [--tmp DIR] [--format v1|v2] [--time-step S | --grid A:S [--slot K]] -o OUT.gpt|.gpt2 IN.pts...\n"
          "                           sort the points into a .gpt (v1) or compressed .gpt2 (v2) file\n"
          "  manifest (add|drop|gc) MANIFEST.gpsm ...\n"
          "                           manage an opt-in disjoint time-epoch segment manifest (.gpsm)\n"
          "  merge [--mem SIZE] [--tmp DIR] [--compact] [--grid A:S] [-o OUT.gpt2|.gpsm] INPUT...\n"
          "                           merge .gpt2/.gpsm inputs into one .gpt2 or compact a .gpsm manifest by slot\n"
          "  info FILE.gpt|.gpt2|.gpsm\n"
          "                           print point count, file size, bounds, start view and densest pixel per zoom\n"
          "  verify FILE.gpt|.gpt2|.gpsm\n"
          "                           verify every checksum, block, pyramid tile, time index, and manifest\n"
          "  count FILE.gpt|.gpt2|.gpsm (Z X Y | --bbox W,S,E,N) [--t0 SEC --t1 SEC] [--cache-mib 64] [--repeat 1] [--explain]\n"
          "                           print the number of points in map tile Z/X/Y or bounding box\n"
          "  render FILE.gpt|.gpt2|.gpsm Z X Y [--t0 SEC --t1 SEC] [--cache-mib 64] [--repeat 1] [--explain] -o OUT.png\n"
          "                           draw map tile Z/X/Y as a 256 x 256 heat-map PNG\n"
          "  bench FILE.gpt|.gpt2 [--t0 SEC --t1 SEC] [--cache-mib 64]\n"
          "                           time drawing tiles at each zoom: render only, no HTTP (p50/p99 in ms)\n"
          "  serve [--host 127.0.0.1] [--port 8080] [--timeout 10] [--cache-mib 64] [--access-log]\n"
          "        [--cors ORIGIN] [--allow-host HOST] [--allow-frame-origin ORIGIN] [--public-cache] FILE.gpt|.gpt2|.gpsm...\n"
          "                           serve the datasets' tiles and info over HTTP (--port 0: any free port)\n"
          "\n"
          "Run 'gpstiles <command> --help' for command options.\n",
          stdout);
}

/* Parses a whole number from 0 to max (digits only, at most 9 of them). Returns 0 if ok. */
static int parse_whole(const char *text, unsigned long max, unsigned long *out)
{
    size_t length = strlen(text);
    if (length == 0 || length > 9 || strspn(text, "0123456789") != length)
        return -1;
    unsigned long value = 0;
    for (size_t i = 0; i < length; i++)
        value = value * 10 + (unsigned long)(text[i] - '0');
    if (value > max)
        return -1;
    *out = value;
    return 0;
}

/* Parses an unsigned 64-bit integer in [1, max]. Returns 0 if ok. */
static int parse_u64_pos(const char *text, uint64_t max, uint64_t *out)
{
    size_t length = strlen(text);
    if (length == 0 || length > 20 || strspn(text, "0123456789") != length)
        return -1;
    uint64_t value = 0;
    for (size_t i = 0; i < length; i++) {
        uint64_t d = (uint64_t)(text[i] - '0');
        if (value > (max - d) / 10u)
            return -1;
        value = value * 10u + d;
    }
    if (value == 0u || value > max)
        return -1;
    *out = value;
    return 0;
}

/* Parses an unsigned 32-bit integer in [1, UINT32_MAX]. Returns 0 if ok. */
static int parse_u32_pos(const char *text, uint32_t *out)
{
    size_t length = strlen(text);
    if (length == 0 || length > 10 || strspn(text, "0123456789") != length)
        return -1;
    uint64_t value = 0;
    for (size_t i = 0; i < length; i++)
        value = value * 10u + (uint64_t)(text[i] - '0');
    if (value == 0u || value > UINT32_MAX)
        return -1;
    *out = (uint32_t)value;
    return 0;
}

/* Strict signed 64-bit integer parser (^-?[0-9]+$, full INT64_MIN..INT64_MAX). */
static int parse_i64_cli(const char *s, int64_t *out)
{
    if (s == NULL || *s == '\0')
        return -1;
    int neg = 0;
    size_t i = 0;
    if (s[0] == '-') {
        neg = 1;
        i = 1;
    }
    if (s[i] == '\0')
        return -1;
    uint64_t lim = neg ? ((uint64_t)INT64_MAX + 1u) : (uint64_t)INT64_MAX;
    uint64_t mag = 0;
    for (; s[i] != '\0'; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        unsigned d = (unsigned)(s[i] - '0');
        if (mag > (lim - d) / 10u)
            return -1;
        mag = mag * 10u + d;
    }
    if (neg)
        *out = mag == ((uint64_t)INT64_MAX + 1u) ? INT64_MIN : -(int64_t)mag;
    else
        *out = (int64_t)mag;
    return 0;
}

/* Prints "gpstiles COMMAND: bad WHAT 'ARG' (WANT)" with ARG made safe to show. Returns 2. */
static int bad_argument(const char *command, const char *what, const char *arg, const char *want)
{
    char shown[33];
    printable_copy(shown, sizeof shown, arg);
    fprintf(stderr, "gpstiles %s: bad %s '%s' (%s)\n", command, what, shown, want);
    return 2;
}

static int where_error(const char *what, const char *arg, const char *want)
{
    return bad_argument("where", what, arg, want);
}

#define WHERE_USAGE "usage: gpstiles where LON LAT --zoom Z"

/* gpstiles where LON LAT --zoom Z: prints the tile zoom/x/y containing the place (DESIGN §9.1). */
static int cmd_where(int argc, char **argv)
{
    const char *place[2];
    int places = 0;
    const char *zoom_text = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--zoom") == 0 && zoom_text == NULL && i + 1 < argc) {
            zoom_text = argv[++i];
        } else if (places < 2 && strncmp(argv[i], "--", 2) != 0) {
            place[places++] = argv[i];
        } else {
            return where_error("argument", argv[i], WHERE_USAGE);
        }
    }
    if (places < 2 || zoom_text == NULL) {
        fputs("gpstiles where: missing arguments (" WHERE_USAGE ")\n", stderr);
        return 2;
    }

    double lon, lat;
    unsigned long zoom;
    if (import_parse_number(place[0], strlen(place[0]), &lon) != 0 || !geo_valid_lon(lon))
        return where_error("longitude", place[0], "want a number from -180 to 180");
    if (import_parse_number(place[1], strlen(place[1]), &lat) != 0 || !geo_valid_lat(lat))
        return where_error("latitude", place[1], "want a number from -85.05112877980659 to 85.05112877980659");
    if (parse_whole(zoom_text, GEO_MAX_ZOOM, &zoom) != 0)
        return where_error("zoom", zoom_text, "want a whole number from 0 to 24");

    struct geo_tile tile = geo_tile_of(geo_code(geo_world_x(lon), geo_world_y(lat)), (unsigned)zoom);
    printf("%u/%" PRIu32 "/%" PRIu32 "\n", tile.zoom, tile.x, tile.y);
    return 0;
}

#define IMPORT_USAGE \
    "usage: gpstiles import (--lon-col C --lat-col C | --polyline C | --gpx | --raw 16|24) [--time-col C] [--delim D] [--skip N] [--strict] -o OUT.pts FILE..."
#define MAX_COLUMN 10000

static int import_error(const char *what, const char *arg, const char *want)
{
    return bad_argument("import", what, arg, want);
}

/* Prints "gpstiles COMMAND: PATH: reason" for a file that can't be read or written, with the whole
 * path (control characters shown as '?'), so a file to delete by hand is always named in full. Returns 1. */
static int file_error(const char *command, const char *path, const char *reason)
{
    size_t length = strlen(path);
    char *shown = sys_malloc(length + 1);
    if (shown != NULL)
        printable_copy(shown, length + 1, path);
    fprintf(stderr, "gpstiles %s: %s: %s\n", command, shown != NULL ? shown : "(out of memory)", reason);
    free(shown);
    return 1;
}

static int parse_column(const char *option, const char *text, unsigned *out)
{
    unsigned long value;
    if (parse_whole(text, MAX_COLUMN, &value) != 0 || value == 0)
        return import_error(option, text, "want a column number from 1 to 10000");
    *out = (unsigned)value;
    return 0;
}

static int parse_col_or_name(const char *option, const char *text, unsigned *num_out, const char **name_out)
{
    size_t len = strlen(text);
    if (len == 0 || len > 128)
        return import_error(option, text, "want a column number (1..10000) or header name");
    if (strspn(text, "0123456789") == len) {
        *name_out = NULL;
        return parse_column(option, text, num_out);
    }
    if (text[0] == '-')
        return import_error(option, text, "want a column number (1..10000) or header name");
    *num_out = 0;
    *name_out = text;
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

/* Imports every file into `out`. Returns 0, 1 on file I/O error, or 2 on header column mismatch. */
static int import_files(char **files, int count, const char *out_path, FILE *out,
                        const struct import_options *options, const struct import_names *names,
                        struct import_counts *counts, struct import_diag *diag, const char **first_malformed_file)
{
    int any_named = (names != NULL &&
                     (names->lon_name != NULL || names->lat_name != NULL || names->time_name != NULL));
    char *hdr_buf = any_named ? sys_malloc(IMPORT_MAX_LINE + 1u) : NULL;
    if (any_named && hdr_buf == NULL) {
        fputs("gpstiles import: out of memory\n", stderr);
        return 1;
    }
    int rc = 0;
    for (int i = 0; i < count; i++) {
        FILE *in = fopen(files[i], "rb");
        if (in == NULL) {
            rc = file_error("import", files[i], strerror(errno));
            break;
        }
        int is_reg = 0;
        struct stat ist;
        if (fstat(fileno(in), &ist) == 0 && S_ISREG(ist.st_mode))
            is_reg = 1;
        struct import_options fopt = *options;
        uint64_t line_offset = 0;
        if (any_named) {
            size_t hlen = 0;
            int hrc = read_header_line(in, hdr_buf, IMPORT_MAX_LINE + 1u, &hlen);
            if (hrc != 0) {
                int herr = errno != 0 ? errno : EIO;
                sys_fclose(in);
                if (hrc == -2) {
                    rc = file_error("import", files[i], strerror(herr));
                } else {
                    rc = import_error(
                        names->lon_name != NULL ? "--lon-col" : names->lat_name != NULL ? "--lat-col" : "--time-col",
                        names->lon_name != NULL ? names->lon_name : names->lat_name != NULL ? names->lat_name : names->time_name,
                        hrc < 0 ? "header row exceeds maximum line length" : "empty file has no header row");
                }
                break;
            }
            const struct {
                const char *opt;
                const char *name;
                unsigned *dst;
            } lookups[3] = {
                {"--lon-col", names->lon_name, &fopt.lon_col},
                {"--lat-col", names->lat_name, &fopt.lat_col},
                {"--time-col", names->time_name, &fopt.time_col},
            };
            for (int k = 0; k < 3; k++) {
                if (lookups[k].name == NULL)
                    continue;
                int col = import_find_header_col(hdr_buf, hlen, fopt.delim, lookups[k].name);
                if (col <= 0) {
                    sys_fclose(in);
                    rc = import_error(lookups[k].opt, lookups[k].name,
                                      col < 0 ? "duplicate or malformed header column" : "not found in header");
                    goto out_loop;
                }
                *lookups[k].dst = (unsigned)col;
            }
            if (fopt.lon_col == fopt.lat_col) {
                sys_fclose(in);
                fputs("gpstiles import: --lon-col and --lat-col resolved to the same header column\n", stderr);
                rc = 2;
                break;
            }
            if (fopt.time_col != 0 && (fopt.time_col == fopt.lon_col || fopt.time_col == fopt.lat_col)) {
                sys_fclose(in);
                fputs("gpstiles import: --time-col resolved to the same header column as coordinates\n", stderr);
                rc = 2;
                break;
            }
            fopt.skip = fopt.skip > 1 ? fopt.skip - 1 : 0;
            line_offset = 1;
        }
        struct import_diag fdiag = {0, diag != NULL ? diag->on_progress : NULL,
                                    diag != NULL ? diag->progress_ctx : NULL};
        errno = 0;
        int status = import_stream_diag(in, out, &fopt, counts, &fdiag);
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
        if (status != 0) {
            rc = file_error("import", read_failed ? files[i] : out_path,
                            size_mismatch ? "premature EOF or input changed size while reading" : strerror(error));
            break;
        }
    }
out_loop:
    free(hdr_buf);
    return rc;
}

/* The temp output being written, if any, pinned to its opened parent directory fd so renaming or
 * removing it stays in that directory even if a parent path component changes. If the program is
 * killed (Ctrl-C, kill, closing the terminal) the signal handler removes it with unlinkat. */
static volatile int temp_dir_fd; /* means something only while temp_name is set */
static const char *volatile temp_name;

static void on_fatal_signal(int sig)
{
    int dfd = temp_dir_fd;
    const char *name = temp_name;
    if (dfd >= 0 && name != NULL)
        unlinkat(dfd, name, 0); /* unlinkat, signal, raise and _exit are async-signal-safe (POSIX.1-2008) */
    if (getpid() == 1)
        _exit(128 + sig);       /* Linux PID 1 ignores SIG_DFL; terminate cleanly on container stop */
    signal(sig, SIG_DFL);
    raise(sig);                 /* delivered once this handler returns: die as the signal intended */
}

static const int fatal_signals[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT};

/* Installs on_fatal_signal once. A signal that was ignored when the program started stays ignored:
 * `nohup gpstiles build ...` must survive a closed terminal, as any program would. */
static void install_signal_handlers(void)
{
    static int installed;
    if (installed)
        return;
    struct sigaction action, old;
    memset(&action, 0, sizeof action);
    action.sa_handler = on_fatal_signal;
    sigemptyset(&action.sa_mask);
    for (size_t i = 0; i < sizeof fatal_signals / sizeof fatal_signals[0]; i++) {
        if (sigaction(fatal_signals[i], NULL, &old) == 0 && old.sa_handler != SIG_IGN)
            sigaction(fatal_signals[i], &action, NULL);
    }
    signal(SIGXFSZ, SIG_IGN); /* a file-size limit then fails the write (EFBIG): normal cleanup */
    installed = 1;
}

/* Blocks the fatal signals, saving the previous mask into *saved so signals already blocked by the
 * caller stay blocked after restore_signals(). */
static void block_fatal_signals(sigset_t *saved)
{
    sigset_t set;
    sigemptyset(&set);
    for (size_t i = 0; i < sizeof fatal_signals / sizeof fatal_signals[0]; i++)
        sigaddset(&set, fatal_signals[i]);
    pthread_sigmask(SIG_BLOCK, &set, saved);
}

static void restore_signals(const sigset_t *saved)
{
    pthread_sigmask(SIG_SETMASK, saved, NULL);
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
static void left_behind(const char *command, const char *path, int error)
{
    char reason[160];
    snprintf(reason, sizeof reason, "left behind, delete it by hand (%s)", strerror(error));
    file_error(command, path, reason);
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

/* Creates a new unique file inside `dir_fd` by filling the 6-char suffix at `xs` with random base-62
 * characters and calling openat(O_CREAT|O_EXCL). When `record_signal` is non-zero, pins the created
 * entry in temp_dir_fd/temp_name while fatal signals are blocked. Returns fd, or -1 with *out_err set. */
static int create_unique_in(int dir_fd, const char *name_in_dir, char *xs, int record_signal, int *out_err)
{
    static const char alphabet[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    static uint64_t counter;
    struct timespec ts_rt = {0, 0}, ts_mono = {0, 0};
    clock_gettime(CLOCK_REALTIME, &ts_rt);
    clock_gettime(CLOCK_MONOTONIC, &ts_mono);
    uint64_t rng = (uint64_t)ts_rt.tv_sec ^ ((uint64_t)ts_rt.tv_nsec << 17) ^
                   ((uint64_t)ts_mono.tv_nsec << 31) ^ ((uint64_t)getpid() * UINT64_C(0x9E3779B97F4A7C15)) ^
                   (++counter * UINT64_C(0xBF58476D1CE4E5B9));

    int fd = -1, open_err = EEXIST;
    for (int attempt = 0; attempt < 128; attempt++) {
        for (int k = 0; k < 6; k++) {
            rng += UINT64_C(0x9E3779B97F4A7C15);
            uint64_t z = rng;
            z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
            z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
            z ^= z >> 31;
            xs[k] = alphabet[z % 62];
        }
        sigset_t saved;
        if (record_signal)
            block_fatal_signals(&saved);
        fd = openat(dir_fd, name_in_dir, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd >= 0) {
            if (record_signal) {
                temp_dir_fd = dir_fd;
                temp_name = name_in_dir;
            }
        } else {
            open_err = errno;
        }
        if (record_signal)
            restore_signals(&saved);
        if (fd >= 0 || open_err != EEXIST)
            break;
    }
    *out_err = open_err;
    return fd;
}

/* Opens the parent directory of `path` upfront and creates a new temp file inside it via openat
 * (PATH.tmp-XXXXXX) with the permissions of the existing file it will replace (following symlinks
 * through the pinned parent so replacing a symlink to a private file preserves its mode), or the
 * usual permissions for a new file. Refuses folders (including symlinks to folders) upfront before
 * any work starts. Returns 0 and fills *out, or returns -1 after printing why. */
static int open_temp_beside(const char *command, const char *path, struct temp_output *out)
{
    static const char suffix[] = ".tmp-XXXXXX";
    memset(out, 0, sizeof *out);
    out->dir_fd = -1;

    size_t length = strlen(path);
    const char *slash = strrchr(path, '/');
    const char *base = slash != NULL ? slash + 1 : path;
    if (length == 0 || path[length - 1] == '/' || strcmp(base, ".") == 0 || strcmp(base, "..") == 0) {
        file_error(command, path, "is a folder (-o wants a file name)");
        return -1;
    }
    char *dir = folder_of(path);
    if (dir == NULL) {
        file_error(command, path, strerror(ENOMEM));
        return -1;
    }
    int dir_fd;
    while ((dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0 && errno == EINTR)
        ;
    if (dir_fd < 0) {
        char reason[160];
        snprintf(reason, sizeof reason, "can't open output folder (%s)", strerror(errno));
        free(dir);
        file_error(command, path, reason);
        return -1;
    }
    free(dir);

    struct stat old;
    int have_old = 0;
    if (fstatat(dir_fd, base, &old, 0) == 0) {
        if (S_ISDIR(old.st_mode)) {
            close(dir_fd);
            file_error(command, path, "is a folder (-o wants a file name)");
            return -1;
        }
        have_old = 1;
    } else if (errno != ENOENT) {
        int err = errno;
        close(dir_fd);
        file_error(command, path, strerror(err));
        return -1;
    }
    mode_t mask = umask(0);
    umask(mask);
    mode_t mode = have_old ? old.st_mode & 07777 : 0666 & ~mask; /* never widen access */

    char *tmp_path = sys_malloc(length + sizeof suffix);
    if (tmp_path == NULL) {
        close(dir_fd);
        file_error(command, path, strerror(ENOMEM));
        return -1;
    }
    memcpy(tmp_path, path, length);
    memcpy(tmp_path + length, suffix, sizeof suffix);
    const char *tmp_name = tmp_path + (size_t)(base - path);
    char *xs = tmp_path + length + 5; /* points at "XXXXXX" */

    install_signal_handlers();
    int open_err = 0;
    int fd = create_unique_in(dir_fd, tmp_name, xs, 1, &open_err);

    FILE *f = NULL;
    int error = open_err;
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
            sigset_t saved;
            block_fatal_signals(&saved);
            if (unlinkat(dir_fd, tmp_name, 0) != 0)
                unlink_err = errno;
            temp_dir_fd = -1;
            temp_name = NULL;
            restore_signals(&saved);
        }
        close(dir_fd);
        file_error(command, path, strerror(error));
        if (unlink_err != 0)
            left_behind(command, tmp_path, unlink_err);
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
static int close_temp(const char *command, struct temp_output *tmp, const char *out_path, int status)
{
    if (status == 0) {
        errno = 0;
        if (sys_fflush(tmp->fp) != 0 || sync_fd(fileno(tmp->fp)) != 0)
            status = file_error(command, out_path, strerror(errno != 0 ? errno : EIO));
    }
    errno = 0;
    if (sys_fclose(tmp->fp) != 0 && status == 0)
        status = file_error(command, out_path, strerror(errno != 0 ? errno : EIO));
    tmp->fp = NULL;
    return status;
}

/* Atomically renames the temp output into place via renameat if status is 0 and syncs its parent
 * directory fd, else removes it via unlinkat. Fatal signals are blocked around renameat/unlinkat and
 * clearing temp_dir_fd/temp_name so the handler never touches a path after publish or cleanup. Always
 * closes tmp->dir_fd and frees tmp->tmp_path. Returns the final status. */
static int finish_temp(const char *command, struct temp_output *tmp, const char *out_path, int status)
{
    int renamed = 0, rename_err = 0, remove_err = 0;
    sigset_t saved;
    block_fatal_signals(&saved);
    if (status == 0) {
        if (sys_renameat(tmp->dir_fd, tmp->tmp_name, tmp->dir_fd, tmp->out_name) == 0) {
            renamed = 1;
            temp_dir_fd = -1;
            temp_name = NULL;
        } else {
            rename_err = errno;
            status = 1;
        }
    }
    if (!renamed) {
        if (unlinkat(tmp->dir_fd, tmp->tmp_name, 0) != 0)
            remove_err = errno;
        temp_dir_fd = -1;
        temp_name = NULL;
    }
    restore_signals(&saved);
    if (rename_err != 0)
        file_error(command, out_path, strerror(rename_err));
    if (remove_err != 0)
        left_behind(command, tmp->tmp_path, remove_err);
    if (renamed) {
        errno = 0;
        if (sync_fd(tmp->dir_fd) != 0) {
            int error = errno != 0 ? errno : EIO;
            if (!dir_sync_unsupported(error)) {
                char reason[160];
                snprintf(reason, sizeof reason, "written, but directory sync failed (%s)", strerror(error));
                status = file_error(command, out_path, reason);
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
static int cmd_import(int argc, char **argv)
{
    struct import_options options = {0, 0, ',', 0, 0, 0, 0, 0};
    struct import_names names = {NULL, NULL, NULL};
    const char *out_path = NULL;
    int i = 1, delim_given = 0, skip_given = 0, strict = 0;
    for (; i < argc && argv[i][0] == '-'; i++) {
        const char *option = argv[i];
        if (strcmp(option, "--gpx") == 0) { /* takes no value */
            options.gpx = 1;
            continue;
        }
        if (strcmp(option, "--strict") == 0) {
            strict = 1;
            continue;
        }
        if (i + 1 >= argc)
            return import_error("argument", option, IMPORT_USAGE);
        const char *value = argv[++i];
        if (strcmp(option, "--lon-col") == 0) {
            if (parse_col_or_name(option, value, &options.lon_col, &names.lon_name) != 0)
                return 2;
        } else if (strcmp(option, "--lat-col") == 0) {
            if (parse_col_or_name(option, value, &options.lat_col, &names.lat_name) != 0)
                return 2;
        } else if (strcmp(option, "--polyline") == 0) {
            if (parse_column(option, value, &options.polyline_col) != 0)
                return 2;
        } else if (strcmp(option, "--time-col") == 0) {
            if (parse_col_or_name(option, value, &options.time_col, &names.time_name) != 0)
                return 2;
        } else if (strcmp(option, "--raw") == 0) {
            if (options.raw_bytes != 0u)
                return import_error("--raw", value, "given more than once");
            if (strcmp(value, "16") == 0)
                options.raw_bytes = 16u;
            else if (strcmp(value, "24") == 0)
                options.raw_bytes = 24u;
            else
                return import_error("--raw", value, "want 16 or 24");
        } else if (strcmp(option, "--delim") == 0) {
            delim_given = 1;
            options.delim = strcmp(value, "tab") == 0 ? '\t' : value[0];
            if ((strlen(value) != 1 && strcmp(value, "tab") != 0) || !import_delim_ok(options.delim))
                return import_error("--delim", value, "want one character that can't be in a number, or 'tab'");
        } else if (strcmp(option, "--skip") == 0) {
            skip_given = 1;
            if (parse_whole(value, 999999999, &options.skip) != 0)
                return import_error("--skip", value, "want a whole number of header lines");
        } else if (strcmp(option, "-o") == 0) {
            if (value[0] == '\0')
                return import_error("-o", value, "want a file name");
            out_path = value;
        } else {
            return import_error("argument", option, IMPORT_USAGE);
        }
    }
    char **files = argv + i; /* everything after the options */
    int file_count = argc - i;
    int has_lon = (options.lon_col != 0 || names.lon_name != NULL);
    int has_lat = (options.lat_col != 0 || names.lat_name != NULL);
    int has_time_col = (options.time_col != 0 || names.time_name != NULL);
    int has_time = (has_time_col || options.raw_bytes == 24u);
    int any_named = (names.lon_name != NULL || names.lat_name != NULL || names.time_name != NULL);
    if (options.raw_bytes != 0u &&
        (has_lon || has_lat || options.polyline_col != 0 || options.gpx || has_time_col || delim_given || skip_given)) {
        fputs("gpstiles import: --raw reads binary records: not with column, --gpx, --time-col, --delim or --skip options\n",
              stderr);
        return 2;
    }
    if (options.gpx && (has_lon || has_lat || options.polyline_col != 0 || has_time_col || delim_given || skip_given)) {
        fputs("gpstiles import: --gpx reads <trkpt> tags: not with column, --time-col, --delim or --skip options\n", stderr);
        return 2;
    }
    if (options.polyline_col != 0 && (has_lon || has_lat)) {
        fputs("gpstiles import: --polyline reads both places from one column: not with --lon-col or --lat-col\n", stderr);
        return 2;
    }
    if (options.polyline_col != 0 && names.time_name != NULL) {
        fputs("gpstiles import: --polyline requires a numeric --time-col\n", stderr);
        return 2;
    }
    if (options.polyline_col != 0 && strchr("\"[]", options.delim) != NULL)
        return import_error("--delim", options.delim == '"' ? "\"" : options.delim == '[' ? "[" : "]",
                            "with --polyline, want a character that isn't a quote or a bracket");
    if (((!has_lon || !has_lat) && options.polyline_col == 0 && !options.gpx && options.raw_bytes == 0u) ||
        out_path == NULL || file_count == 0) {
        fputs("gpstiles import: missing arguments (" IMPORT_USAGE ")\n", stderr);
        return 2;
    }
    if (options.polyline_col == 0 && !options.gpx && options.raw_bytes == 0u) {
        if ((options.lon_col != 0 && options.lon_col == options.lat_col) ||
            (names.lon_name != NULL && names.lat_name != NULL && ascii_eq_ci(names.lon_name, names.lat_name))) {
            fputs("gpstiles import: --lon-col and --lat-col are the same column\n", stderr);
            return 2;
        }
    }
    if (has_time_col) {
        if ((options.time_col != 0 &&
             (options.time_col == options.lon_col || options.time_col == options.lat_col ||
              options.time_col == options.polyline_col)) ||
            (names.time_name != NULL &&
             ((names.lon_name != NULL && ascii_eq_ci(names.time_name, names.lon_name)) ||
              (names.lat_name != NULL && ascii_eq_ci(names.time_name, names.lat_name))))) {
            fputs("gpstiles import: --time-col must differ from coordinate columns\n", stderr);
            return 2;
        }
    }
    if (any_named && skip_given && options.skip == 0) {
        fputs("gpstiles import: --skip cannot be 0 when selecting columns by header name\n", stderr);
        return 2;
    }
    for (int f = 0; f < file_count; f++) {
        if (same_file(files[f], out_path))
            return import_error("-o", out_path, "it is also an input file");
    }

    struct temp_output tmp;
    if (open_temp_beside("import", out_path, &tmp) != 0)
        return 1;
    for (int f = 0; f < file_count; f++) {
        if (same_file_at(files[f], tmp.dir_fd, tmp.out_name)) {
            int st = close_temp("import", &tmp, out_path, 2);
            finish_temp("import", &tmp, out_path, st);
            return import_error("-o", out_path, "it is also an input file");
        }
    }
    struct import_counts counts = {0, 0, 0, 0, 0, 0};
    struct tty_progress prog;
    tty_progress_init(&prog);
    struct import_diag diag = {0, on_import_progress, &prog};
    const char *first_malformed_file = NULL;
    int status = 0;
    if (has_time) {
        unsigned char thdr[IMPORT_TIMED_HEADER_SIZE];
        import_encode_timed_header(thdr, 0u);
        errno = 0;
        if (sys_fwrite(thdr, 1, sizeof thdr, tmp.fp) != sizeof thdr)
            status = file_error("import", out_path, strerror(errno != 0 ? errno : EIO));
    }
    if (status == 0)
        status = import_files(files, file_count, out_path, tmp.fp, &options, &names, &counts, &diag,
                              &first_malformed_file);
    tty_progress_clear(&prog);
    if (status == 0 && strict && counts.skipped_malformed > 0) {
        const char *unit = options.raw_bytes != 0u ? "record" : "line";
        if (diag.first_malformed_line > 0 && first_malformed_file != NULL && file_count > 1) {
            if (options.raw_bytes != 0u)
                fprintf(stderr, "gpstiles import: --strict: %" PRIu64 " malformed row(s) (first at %s record %" PRIu64 ")\n",
                        counts.skipped_malformed, first_malformed_file, diag.first_malformed_line);
            else
                fprintf(stderr, "gpstiles import: --strict: %" PRIu64 " malformed row(s) (first at %s:%" PRIu64 ")\n",
                        counts.skipped_malformed, first_malformed_file, diag.first_malformed_line);
        } else if (diag.first_malformed_line > 0)
            fprintf(stderr, "gpstiles import: --strict: %" PRIu64 " malformed row(s) (first at %s %" PRIu64 ")\n",
                    counts.skipped_malformed, unit, diag.first_malformed_line);
        else
            fprintf(stderr, "gpstiles import: --strict: %" PRIu64 " malformed row(s)\n", counts.skipped_malformed);
        status = 1;
    }
    if (status == 0 && has_time) {
        unsigned char thdr[IMPORT_TIMED_HEADER_SIZE];
        import_encode_timed_header(thdr, counts.imported);
        errno = 0;
        if (sys_fflush(tmp.fp) != 0 || sys_fseeko(tmp.fp, 0, SEEK_SET) != 0 ||
            sys_fwrite(thdr, 1, sizeof thdr, tmp.fp) != sizeof thdr)
            status = file_error("import", out_path, strerror(errno != 0 ? errno : EIO));
    }
    status = close_temp("import", &tmp, out_path, status);
    status = finish_temp("import", &tmp, out_path, status);
    if (status != 0)
        return status;
    if (options.polyline_col != 0) /* a row is a list of points: how many points the lists held */
        printf("rows=%" PRIu64 " points=%" PRIu64 " ", counts.rows, counts.points);
    else
        printf("rows=%" PRIu64 " ", counts.rows);
    printf("imported=%" PRIu64 " skipped_zero=%" PRIu64 " skipped_out_of_range=%" PRIu64 " skipped_malformed=%" PRIu64 "\n",
           counts.imported, counts.skipped_zero, counts.skipped_out_of_range, counts.skipped_malformed);
    return 0;
}

#define BUILD_USAGE \
    "usage: gpstiles build [--mem SIZE] [--tmp DIR] [--format v1|v2] [--time-step S | --grid A:S [--slot K]] -o OUT.gpt|.gpt2 IN.pts..."
#define MIB (1024ull * 1024ull)

static int is_gpsm_path(const char *path)
{
    if (path == NULL)
        return 0;
    size_t len = strlen(path);
    return len >= 5u && strcmp(path + len - 5u, ".gpsm") == 0;
}

static int parse_grid_arg(const char *value, int64_t *anchor_out, uint32_t *step_out)
{
    const char *colon = strchr(value, ':');
    if (colon == NULL || colon == value || colon[1] == '\0' || strchr(colon + 1, ':') != NULL)
        return -1;
    size_t alen = (size_t)(colon - value);
    if (alen >= 32u)
        return -1;
    char abuf[32];
    memcpy(abuf, value, alen);
    abuf[alen] = '\0';
    return (parse_i64_cli(abuf, anchor_out) == 0 && parse_u32_pos(colon + 1, step_out) == 0) ? 0 : -1;
}

static int build_error(const char *what, const char *arg, const char *want)
{
    return bad_argument("build", what, arg, want);
}

/* Parses a size such as 512M or 1G (K, M, G: powers of 1024) from 1M to 64G. Returns 0 if ok. */
static int parse_mem(const char *text, uint64_t *bytes)
{
    size_t length = strlen(text);
    char digits[10];
    if (length < 2 || length - 1 >= sizeof digits)
        return -1;
    const char *units = "KkMmGg", *unit = strchr(units, text[length - 1]);
    if (unit == NULL)
        return -1;
    memcpy(digits, text, length - 1);
    digits[length - 1] = '\0';
    unsigned long count;
    if (parse_whole(digits, 999999999, &count) != 0)
        return -1;
    uint64_t value = (uint64_t)count << (10 * (1 + (unit - units) / 2)); /* at most ~2^60: no overflow */
    if (value < MIB || value > 64 * 1024 * MIB)
        return -1;
    *bytes = value;
    return 0;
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
            file_error("build", folder, strerror(ENOMEM));
        errno = ENOMEM;
        return NULL;
    }
    memcpy(path, folder, length);
    memcpy(path + length, name, sizeof name);
    FILE *f = NULL;
    int fd, error;
    if (dir_fd >= 0) {
        const char *rel = path + length + 1; /* "gpstiles-runs-XXXXXX" */
        char *xs = path + length + sizeof name - 7;
        sigset_t saved;
        block_fatal_signals(&saved);
        fd = create_unique_in(dir_fd, rel, xs, 0, &error);
        int unlinked = 1;
        if (fd >= 0 && unlinkat(dir_fd, rel, 0) != 0) {
            error = errno;
            unlinked = 0;
        }
        restore_signals(&saved);
        if (fd >= 0 && !unlinked) {
            left_behind("build", path, error);
            close(fd);
            free(path);
            errno = error;
            return NULL;
        }
    } else {
        sigset_t saved;
        block_fatal_signals(&saved);
        fd = mkstemp(path);
        error = errno;
        int unlinked = 1;
        if (fd >= 0 && unlink(path) != 0) {
            error = errno;
            unlinked = 0;
        }
        restore_signals(&saved);
        if (fd >= 0 && !unlinked) {
            left_behind("build", path, error);
            close(fd);
            free(path);
            errno = error;
            return NULL;
        }
    }
    if (fd >= 0) {
        f = sys_fdopen(fd, "w+b");
        error = errno;
        if (f == NULL)
            close(fd);
    }
    if (f == NULL) {
        if (!quiet)
            file_error("build", folder, strerror(error));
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
        return file_error("build", in_name, reason);
    case BUILD_BAD_INPUT:
        return file_error("build", in_name, "not a .pts file (its size is not a multiple of 8 bytes)");
    case BUILD_GPT_INPUT:
        return file_error("build", in_name, "is a .gpt file (or a killed build's leftover), not a .pts (build reads the output of import)");
    case BUILD_TOO_MANY_RUNS:
        fputs("gpstiles build: --mem is too small for this input (more than 256 sorted runs); raise --mem\n",
              stderr);
        return 2;
    case BUILD_TEMP_ERROR:
        return file_error("build", tmp_name, reason);
    case BUILD_WRITE_ERROR:
        return file_error("build", out_name, reason);
    case BUILD_MIXED_INPUT:
        return file_error("build", in_name, "cannot mix timed and untimed .pts inputs in one build");
    case BUILD_BAD_TIME:
        return file_error("build", in_name, "broken timed .pts (bad header, count mismatch, or timestamp out of range)");
    case BUILD_TIME_NEEDS_V2:
        fputs("gpstiles build: timed .pts inputs require v2 .gpt2 format (use -o OUT.gpt2 or --format v2)\n",
              stderr);
        return 2;
    case BUILD_TIME_STEP_TOO_SMALL:
        fprintf(stderr, "gpstiles build: --time-step is too small for this time span (need at least %" PRIu32 " s)\n",
                min_time_step);
        return 2;
    case BUILD_BAD_GRID_SLOT:
        fputs("gpstiles build: --grid input must be non-empty timed .pts falling inside one 65536-bucket slot (matching --slot if given)\n",
              stderr);
        return 2;
    case BUILD_NO_MEMORY:
    case BUILD_OK:
        break;
    }
    fputs("gpstiles build: out of memory (lower --mem)\n", stderr);
    return 1;
}

/* Checks what can be checked before any work, so a long sort never ends in an error that was there
 * from the start. Sets *input_bytes to payload bytes (excluding 36-byte timed headers), or
 * UINT64_MAX if one input is a pipe. */
static int check_build_files(char **files, int count, const char *out_path, enum build_format format,
                             uint32_t time_step, uint64_t mem, uint64_t *input_bytes)
{
    struct stat st;
    *input_bytes = UINT64_MAX;
    if (stat(out_path, &st) == 0 && S_ISDIR(st.st_mode))
        return file_error("build", out_path, "is a folder (-o wants the .gpt file to write)");
    uint64_t total = 0;
    int sized = 1, seen_untimed = 0, seen_timed = 0;
    for (int f = 0; f < count; f++) {
        if (stat(files[f], &st) != 0)
            return file_error("build", files[f], strerror(errno));
        if (S_ISDIR(st.st_mode))
            return file_error("build", files[f], "is a folder, not a .pts file");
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
        unsigned char head[IMPORT_TIMED_HEADER_SIZE];
        if (fd < 0)
            return file_error("build", files[f], strerror(errno));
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
        close(fd);
        if (read_err != 0)
            return file_error("build", files[f], strerror(read_err));
        ssize_t got = (ssize_t)got_u;
        if (got >= 16 && build_is_gpt(head))
            return build_failed(BUILD_GPT_INPUT, 0, files[f], NULL, NULL, 0);
        if (st.st_size % 8 == 4) {
            /* Length ≡ 4 (mod 8) is uniquely reserved for 36-byte-framed timed .pts inputs. */
            uint64_t expected_count = 0;
            if (got < (ssize_t)IMPORT_TIMED_HEADER_SIZE || import_decode_timed_header(head, &expected_count) != 0 ||
                expected_count > (UINT64_MAX - IMPORT_TIMED_HEADER_SIZE) / IMPORT_TIMED_RECORD_SIZE ||
                (uint64_t)st.st_size != IMPORT_TIMED_HEADER_SIZE + expected_count * IMPORT_TIMED_RECORD_SIZE)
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
            return file_error("build", files[f], "not a .pts file (its size is not a multiple of 8 bytes)");
        }
    }
    if (time_step != 0u && sized && !seen_timed) {
        fputs("gpstiles build: --time-step requires timed .pts input from import --time-col\n", stderr);
        return 2;
    }
    uint64_t rec_size = seen_timed ? IMPORT_TIMED_RECORD_SIZE : sizeof(uint64_t);
    uint64_t chunk = (mem / rec_size) * rec_size; /* bytes sorted per run */
    if (chunk == 0 || (total + chunk - 1) / chunk > BUILD_MAX_RUNS) {
        uint64_t least = (total + BUILD_MAX_RUNS * MIB - 1) / (BUILD_MAX_RUNS * MIB); /* in MiB */
        fprintf(stderr, "gpstiles build: --mem is too small for %" PRIu64 " bytes of input (more than 256 sorted runs); "
                        "use --mem %" PRIu64 "M or more\n", total, least);
        return 2;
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
static int cmd_build(int argc, char **argv)
{
    uint64_t mem = 1024 * MIB;
    const char *tmp_folder = NULL, *out_path = NULL;
    enum build_format format = BUILD_FORMAT_V1;
    int format_explicit = 0;
    uint32_t time_step = 0u;
    int has_grid = 0, has_slot = 0;
    int64_t grid_anchor = 0, want_slot = 0;
    uint32_t grid_step = 0u;
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        const char *option = argv[i];
        if (i + 1 >= argc)
            return build_error("argument", option, BUILD_USAGE);
        const char *value = argv[++i];
        if (strcmp(option, "--mem") == 0) {
            if (parse_mem(value, &mem) != 0)
                return build_error("--mem", value, "want a size from 1M to 64G, like 512M or 1G");
        } else if (strcmp(option, "--tmp") == 0) {
            if (value[0] == '\0') /* "" + "/gpstiles-runs-..." would be the root folder */
                return build_error("--tmp", value, "want a folder");
            tmp_folder = value;
        } else if (strcmp(option, "--format") == 0) {
            if (strcmp(value, "v1") == 0)
                format = BUILD_FORMAT_V1;
            else if (strcmp(value, "v2") == 0)
                format = BUILD_FORMAT_V2;
            else
                return build_error("--format", value, "want v1 or v2");
            format_explicit = 1;
        } else if (strcmp(option, "--time-step") == 0) {
            if (parse_u32_pos(value, &time_step) != 0)
                return build_error("--time-step", value, "want a whole number of seconds from 1 to 4294967295");
        } else if (strcmp(option, "--grid") == 0) {
            if (has_grid)
                return build_error("--grid", value, "given more than once");
            if (parse_grid_arg(value, &grid_anchor, &grid_step) != 0)
                return build_error("--grid", value, "want ANCHOR:STEP where ANCHOR is signed Unix seconds and STEP >= 1");
            has_grid = 1;
        } else if (strcmp(option, "--slot") == 0) {
            if (has_slot)
                return build_error("--slot", value, "given more than once");
            if (parse_i64_cli(value, &want_slot) != 0)
                return build_error("--slot", value, "want a whole signed slot index");
            has_slot = 1;
        } else if (strcmp(option, "-o") == 0) {
            if (value[0] == '\0')
                return build_error("-o", value, "want a file name");
            out_path = value;
        } else {
            return build_error("argument", option, BUILD_USAGE);
        }
    }
    char **files = argv + i;
    int file_count = argc - i;
    if (out_path == NULL || file_count == 0) {
        fputs("gpstiles build: missing arguments (" BUILD_USAGE ")\n", stderr);
        return 2;
    }
    if (has_slot && !has_grid) {
        fputs("gpstiles build: --slot requires --grid A:S\n", stderr);
        return 2;
    }
    if (has_grid && time_step != 0u) {
        fputs("gpstiles build: --grid cannot be combined with --time-step\n", stderr);
        return 2;
    }
    if (has_grid) {
        if (format_explicit && format != BUILD_FORMAT_V2) {
            fputs("gpstiles build: --grid requires v2 .gpt2 format\n", stderr);
            return 2;
        }
        format = BUILD_FORMAT_V2;
        format_explicit = 1;
    }
    if (!format_explicit) {
        size_t out_len = strlen(out_path);
        if (out_len >= 5 && strcmp(out_path + out_len - 5, ".gpt2") == 0)
            format = BUILD_FORMAT_V2;
    }
    for (int f = 0; f < file_count; f++) {
        if (files[f][0] == '-')
            return build_error("argument", files[f], "options go before the input files");
        if (same_file(files[f], out_path))
            return build_error("-o", out_path, "it is also an input file");
    }
    uint64_t input_bytes;
    int status = 1;
    char *default_tmp = NULL;
    FILE *runs = NULL;
    struct build *b = NULL;
    struct build_header header;
    size_t runs_used = 0;
    struct temp_output tmp = {0};
    tmp.dir_fd = -1;
    /* Pin and validate the output directory before reading regular inputs, and check aliases against it. */
    if (open_temp_beside("build", out_path, &tmp) != 0)
        goto done;
    for (int f = 0; f < file_count; f++) {
        if (same_file_at(files[f], tmp.dir_fd, tmp.out_name)) {
            status = build_error("-o", out_path, "it is also an input file");
            goto done;
        }
    }
    status = check_build_files(files, file_count, out_path, format, has_grid ? grid_step : time_step, mem, &input_bytes);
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
    for (int f = 0; f < file_count; f++) {
        FILE *in = fopen(files[f], "rb");
        if (in == NULL) {
            status = file_error("build", files[f], strerror(errno));
            goto done;
        }
        int add_mode = 0, is_reg = 0;
        struct stat ist;
        if (fstat(fileno(in), &ist) == 0 && S_ISREG(ist.st_mode)) {
            is_reg = 1;
            add_mode = (ist.st_size % 8 == 4) ? 2 : 1;
        }
        errno = 0;
        enum build_status result = build_add_mode(b, in, add_mode);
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
    if ((time_step != 0u || has_grid) && !build_is_timed(b)) {
        fputs("gpstiles build: --time-step / --grid requires timed .pts input from import --time-col\n", stderr);
        status = 2;
        goto done;
    }
    errno = 0;
    uint32_t min_step = 0u;
    struct build_tmp_ctx tctx = {.dir_fd = run_dir_fd, .folder = tmp_folder};
    struct build_finish_opts fopts = {
        .format = format,
        .pyr_thresh = 0,
        .time_step = has_grid ? grid_step : time_step,
        .min_time_step_out = &min_step,
        .open_tmp = open_build_tmp,
        .tmp_ctx = &tctx,
        .has_grid = has_grid,
        .grid_anchor = grid_anchor,
        .has_slot = has_slot,
        .want_slot = want_slot,
    };
    enum build_status result = build_finish_opts(b, tmp.fp, &fopts, &header, &runs_used);
    status = result == BUILD_OK ? 0 : build_failed(result, errno, NULL, out_path, tmp_folder, min_step);
done:
    build_free(b);
    if (runs != NULL)
        sys_fclose(runs);
    if (tmp.fp != NULL) {
        status = close_temp("build", &tmp, out_path, status);
        status = finish_temp("build", &tmp, out_path, status);
    }
    free(default_tmp);
    if (status == 0)
        printf("points=%" PRIu64 " runs=%zu\n", header.count, runs_used);
    return status;
}

/* Opens a .gpt for `command`. Returns 0, or 1 after printing why the file can't be used. */
static int open_gpt(const char *command, const char *path, struct tilefile *tf)
{
    switch (tilefile_open(path, tf)) {
    case TILEFILE_OK:
        return 0;
    case TILEFILE_OPEN_ERROR:
        return file_error(command, path, strerror(errno));
    case TILEFILE_NOT_REGULAR:
        return file_error(command, path, "not a regular file");
    case TILEFILE_NOT_GPT:
        return file_error(command, path, "not a .gpt file (it doesn't start with the GPSTILE or GPSTILE2 label)");
    case TILEFILE_UNFINISHED:
        return file_error(command, path, "an unfinished .gpt (its build was stopped before the end): build it again");
    case TILEFILE_BAD_VERSION:
        return file_error(command, path, "a .gpt version this gpstiles can't read (it reads v1 .gpt and v2 .gpt2)");
    case TILEFILE_BAD_HEADER:
        return file_error(command, path, "broken .gpt: invalid header size, flags or reserved bytes");
    case TILEFILE_CUT_SHORT:
        return file_error(command, path, "broken .gpt: cut short inside the header");
    case TILEFILE_SIZE_MISMATCH:
        return file_error(command, path, "broken .gpt: the file size doesn't match the header's point count or layout");
    case TILEFILE_BAD_STATS:
        return file_error(command, path, "broken .gpt: impossible header stats (bounds, view box or densest pixels)");
    case TILEFILE_CORRUPT:
        return file_error(command, path, "broken .gpt: checksum mismatch or corrupt structure");
    case TILEFILE_NO_MEMORY:
        return file_error(command, path, "out of memory");
    }
    return file_error(command, path, "can't be read");
}

/* The argument to blame in a usage error: the first one that looks like an option (a mistyped one,
 * wherever it was put), else the first extra one, argv[expected]. */
static const char *first_option(int argc, char **argv, int expected)
{
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && (i == 1 || (argv[i][1] != '\0' && (argv[i][1] < '0' || argv[i][1] > '9'))))
            return argv[i];
    }
    return argv[expected < argc ? expected : argc - 1];
}

#define INFO_USAGE "usage: gpstiles info FILE.gpt|.gpt2|.gpsm"

/* Prints NAME=west,south,east,north in degrees for a box in world units (y grows to the south). */
static void print_box(const char *name, uint64_t count, uint32_t min_x, uint32_t min_y, uint32_t max_x,
                      uint32_t max_y)
{
    if (count == 0)
        printf("%s=none\n", name);
    else
        printf("%s=%.6f,%.6f,%.6f,%.6f\n", name, geo_lon(min_x), geo_lat(max_y), geo_lon(max_x), geo_lat(min_y));
}

/* gpstiles info FILE.gpt|.gpt2|.gpsm: prints the header (DESIGN §9.1, §9.3), one key=value per line. */
static int cmd_info(int argc, char **argv)
{
    if (argc < 2) {
        fputs("gpstiles info: missing arguments (" INFO_USAGE ")\n", stderr);
        return 2;
    }
    if (argv[1][0] == '-' || argc > 2)
        return bad_argument("info", "argument", first_option(argc, argv, 2), INFO_USAGE);
    if (is_gpsm_path(argv[1])) {
        struct manifest *m = NULL;
        char err[192];
        if (manifest_open(argv[1], NULL, &m, err, sizeof err) != 0)
            return file_error("info", argv[1], err);
        const struct build_header *h = &m->header;
        printf("points=%" PRIu64 "\nbytes=%" PRIu64 "\n", h->count, m->total_bytes);
        print_box("bounds", h->count, h->min_x, h->min_y, h->max_x, h->max_y);
        print_box("view", h->count, h->view_min_x, h->view_min_y, h->view_max_x, h->view_max_y);
        fputs("max_pixel=", stdout);
        for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++)
            printf("%" PRIu64 "%s", h->max_pixel_count[z], z < GEO_MAX_ZOOM ? "," : "\n");
        int64_t tmin = 0, tmax = 0;
        uint32_t tstep = 0, tbits = 0;
        (void)manifest_time_info(m, &tmin, &tmax, &tstep, &tbits);
        printf("format=manifest\ngeneration=%" PRIu64 "\nsegments=%" PRIu32 "\ngrid_anchor=%" PRId64
               "\ngrid_step=%" PRIu32 "\ntime_min=%" PRId64 "\ntime_max=%" PRId64 "\ntime_step=%" PRIu32
               "\ntime_bits=%" PRIu32 "\n",
               m->generation, m->seg_count, m->grid_anchor, m->grid_step, tmin, tmax, tstep, tbits);
        manifest_close(m);
        return 0;
    }
    struct tilefile tf;
    if (open_gpt("info", argv[1], &tf) != 0)
        return 1;
    const struct build_header *h = &tf.header;
    printf("points=%" PRIu64 "\nbytes=%" PRIu64 "\n", h->count, tf.size);
    print_box("bounds", h->count, h->min_x, h->min_y, h->max_x, h->max_y);
    print_box("view", h->count, h->view_min_x, h->view_min_y, h->view_max_x, h->view_max_y);
    fputs("max_pixel=", stdout);
    for (unsigned z = 0; z <= GEO_MAX_ZOOM; z++)
        printf("%" PRIu64 "%s", h->max_pixel_count[z], z < GEO_MAX_ZOOM ? "," : "\n");
    if (tf.format == TILEFILE_FORMAT_V2) {
        printf("format=2\nsuperblocks=%" PRIu64 "\npyramid_tiles=%" PRIu64 "\n",
               tilefile_superblocks(&tf), tilefile_pyramid_tiles(&tf));
        struct gpt2_epoch_slot es;
        int has_es = tilefile_epoch_slot_info(&tf, &es) != 0;
        int64_t tmin = 0, tmax = 0;
        uint32_t tstep = 0, tbits = 0;
        if (tilefile_time_info(&tf, &tmin, &tmax, &tstep, &tbits) == 0) {
            if (has_es)
                tmin = es.t_data_min_q;
            printf("time_min=%" PRId64 "\ntime_max=%" PRId64 "\ntime_step=%" PRIu32 "\ntime_bits=%" PRIu32 "\n",
                   tmin, tmax, tstep, tbits);
        }
        if (has_es) {
            printf("grid_anchor=%" PRId64 "\nslot_index=%" PRId64 "\nt_data_min=%" PRId64 "\n", es.grid_anchor,
                   es.slot_index, es.t_data_min);
        }
    }
    tilefile_close(&tf);
    return 0;
}

#define VERIFY_USAGE "usage: gpstiles verify FILE.gpt|.gpt2|.gpsm"

/* gpstiles verify FILE: full streaming integrity check (DESIGN §12.9, step 29/38). */
static int cmd_verify(int argc, char **argv)
{
    if (argc < 2) {
        fputs("gpstiles verify: missing arguments (" VERIFY_USAGE ")\n", stderr);
        return 2;
    }
    if (argv[1][0] == '-' || argc > 2)
        return bad_argument("verify", "argument", first_option(argc, argv, 2), VERIFY_USAGE);
    if (is_gpsm_path(argv[1])) {
        struct manifest_verify_result mr;
        enum verify_status mst = manifest_verify_path(argv[1], &mr);
        if (mst == VERIFY_OK) {
            printf("ok format=manifest generation=%" PRIu64 " segments=%" PRIu32 " points=%" PRIu64 " bytes=%" PRIu64
                   " fp=%016" PRIx64 "%016" PRIx64 " checksums=verified\n",
                   mr.generation, mr.seg_count, mr.total_points, mr.total_bytes, mr.fp1, mr.fp2);
            return 0;
        }
        char detail[256];
        snprintf(detail, sizeof detail, "%s (%s): %s",
                 mst == VERIFY_IO_ERROR || mst == VERIFY_NOT_REGULAR ? "I/O error"
                 : mst == VERIFY_NO_MEMORY                           ? "out of memory"
                                                                     : "corrupt",
                 mr.section[0] != '\0' ? mr.section : "manifest", mr.message);
        return file_error("verify", argv[1], detail);
    }
    struct verify_result r;
    enum verify_status st = tilefile_verify_path(argv[1], &r);
    if (st == VERIFY_OK) {
        if (r.format == 1) {
            printf("ok format=1 points=%" PRIu64 " bytes=%" PRIu64 " order=sorted stats=exact%s checksums=none\n",
                   r.count, r.file_size, r.legacy_1pct ? " view=legacy-1pct" : "");
        } else if (r.has_time) {
            printf("ok format=2 points=%" PRIu64 " bytes=%" PRIu64 " superblocks=%" PRIu64 " pyramid_tiles=%" PRIu64
                   " time=yes wm_bits=%" PRIu32 " wm_chunks=%" PRIu64 " fp=%016" PRIx64 "%016" PRIx64
                   " checksums=verified\n",
                   r.count, r.file_size, r.superblocks, r.pyramid_tiles, r.wm_bits, r.wm_chunks, r.fp1, r.fp2);
        } else {
            printf("ok format=2 points=%" PRIu64 " bytes=%" PRIu64 " superblocks=%" PRIu64 " pyramid_tiles=%" PRIu64
                   " time=no fp=%016" PRIx64 "%016" PRIx64 " checksums=verified\n",
                   r.count, r.file_size, r.superblocks, r.pyramid_tiles, r.fp1, r.fp2);
        }
        return 0;
    }
    char detail[256];
    if (st == VERIFY_UNFINISHED)
        snprintf(detail, sizeof detail, "unfinished: %s", r.message);
    else if (st == VERIFY_IO_ERROR || st == VERIFY_NOT_REGULAR)
        snprintf(detail, sizeof detail, "I/O error: %s", r.message);
    else if (st == VERIFY_NO_MEMORY)
        snprintf(detail, sizeof detail, "out of memory: %s", r.message);
    else
        snprintf(detail, sizeof detail, "corrupt (%s): %s", r.section[0] != '\0' ? r.section : "file", r.message);
    return file_error("verify", argv[1], detail);
}

/* Parses Z X Y for `command`: zoom 0..24, x and y below 2^zoom. Returns 0, or 2 after printing why. */
static int parse_tile(const char *command, char **text, unsigned *zoom, uint32_t *x, uint32_t *y)
{
    unsigned long z, tx, ty;
    if (parse_whole(text[0], GEO_MAX_ZOOM, &z) != 0)
        return bad_argument(command, "zoom", text[0], "want a whole number from 0 to 24");
    char want[64];
    snprintf(want, sizeof want, "want a whole number from 0 to %lu at zoom %lu", (1ul << z) - 1, z);
    if (parse_whole(text[1], (1ul << z) - 1, &tx) != 0)
        return bad_argument(command, "x", text[1], want);
    if (parse_whole(text[2], (1ul << z) - 1, &ty) != 0)
        return bad_argument(command, "y", text[2], want);
    *zoom = (unsigned)z;
    *x = (uint32_t)tx;
    *y = (uint32_t)ty;
    return 0;
}

static void print_explain(const struct tilefile_explain *ex)
{
    printf("explain: chunk_reads=%" PRIu64 " cache_hits=%" PRIu64 " bytes_crc=%" PRIu64 " ranks=%" PRIu64
           " K=%" PRIu64 " edges=%" PRIu64 " wm_extracts=%" PRIu64 "\n",
           ex->chunk_reads, ex->cache_hits, ex->bytes_crc, ex->ranks, ex->intervals, ex->edges, ex->wm_extracts);
}

static int parse_cache_mib(const char *command, const char *value, unsigned *out)
{
    unsigned long mib = 0;
    if (parse_whole(value, BLKCACHE_MAX_MIB, &mib) != 0)
        return bad_argument(command, "--cache-mib", value,
                            "want a whole number of MiB from 0 to 4096 (0 disables cache)");
    *out = (unsigned)mib;
    return 0;
}

static int parse_repeat(const char *command, const char *value, unsigned *out)
{
    unsigned long rep = 0;
    if (parse_whole(value, 1000, &rep) != 0 || rep == 0)
        return bad_argument(command, "--repeat", value, "want a whole number from 1 to 1000");
    *out = (unsigned)rep;
    return 0;
}

#define COUNT_USAGE \
    "usage: gpstiles count FILE.gpt|.gpt2|.gpsm (Z X Y | --bbox W,S,E,N) [--t0 SEC --t1 SEC] [--cache-mib 64] [--repeat 1] [--explain]"

/* gpstiles count FILE.gpt|.gpt2 (Z X Y | --bbox W,S,E,N) ...: prints the number of points in one tile or box. */
static int cmd_count(int argc, char **argv)
{
    char *args[4];
    int n = 0, has_t0 = 0, has_t1 = 0, has_bbox = 0, has_cache = 0, has_repeat = 0, explain = 0;
    int64_t t0 = 0, t1 = 0;
    unsigned cache_mib = BLKCACHE_DEFAULT_MIB, repeat = 1u;
    const char *bbox_str = NULL;
    struct area_box box;
    memset(&box, 0, sizeof box);

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--t0") == 0 && !has_t0) {
            if (i + 1 >= argc || parse_i64_cli(argv[i + 1], &t0) != 0)
                return bad_argument("count", "--t0", i + 1 < argc ? argv[i + 1] : argv[i],
                                    "want a whole signed integer (Unix seconds)");
            has_t0 = 1;
            i++;
        } else if (strcmp(argv[i], "--t1") == 0 && !has_t1) {
            if (i + 1 >= argc || parse_i64_cli(argv[i + 1], &t1) != 0)
                return bad_argument("count", "--t1", i + 1 < argc ? argv[i + 1] : argv[i],
                                    "want a whole signed integer (Unix seconds)");
            has_t1 = 1;
            i++;
        } else if (strcmp(argv[i], "--bbox") == 0 && !has_bbox) {
            if (i + 1 >= argc)
                return bad_argument("count", "--bbox", argv[i], COUNT_USAGE);
            bbox_str = argv[++i];
            const char *why = NULL;
            if (area_parse_bbox(bbox_str, &box, &why) != 0)
                return bad_argument("count", "--bbox", bbox_str, why);
            has_bbox = 1;
        } else if (strcmp(argv[i], "--cache-mib") == 0 && !has_cache) {
            if (i + 1 >= argc)
                return bad_argument("count", "--cache-mib", argv[i], COUNT_USAGE);
            if (parse_cache_mib("count", argv[++i], &cache_mib) != 0)
                return 2;
            has_cache = 1;
        } else if (strcmp(argv[i], "--repeat") == 0 && !has_repeat) {
            if (i + 1 >= argc)
                return bad_argument("count", "--repeat", argv[i], COUNT_USAGE);
            if (parse_repeat("count", argv[++i], &repeat) != 0)
                return 2;
            has_repeat = 1;
        } else if (strcmp(argv[i], "--explain") == 0 && !explain) {
            explain = 1;
        } else if (argv[i][0] == '-' && (n == 0 || argv[i][1] < '0' || argv[i][1] > '9')) {
            return bad_argument("count", "argument", argv[i], COUNT_USAGE);
        } else if (n < 4) {
            args[n++] = argv[i];
        } else {
            return bad_argument("count", "argument", argv[i], COUNT_USAGE);
        }
    }
    if (has_bbox) {
        if (n < 1) {
            fputs("gpstiles count: missing arguments (" COUNT_USAGE ")\n", stderr);
            return 2;
        }
        if (n > 1)
            return bad_argument("count", "argument", args[1], "cannot combine --bbox with Z X Y");
    } else if (n < 4) {
        fputs("gpstiles count: missing arguments (" COUNT_USAGE ")\n", stderr);
        return 2;
    }
    if (has_t0 != has_t1) {
        fputs("gpstiles count: --t0 and --t1 must both be given\n", stderr);
        return 2;
    }
    if (has_t0 && t0 > t1) {
        fputs("gpstiles count: --t0 must be <= --t1\n", stderr);
        return 2;
    }
    unsigned zoom = 0;
    uint32_t x = 0, y = 0;
    if (!has_bbox && parse_tile("count", args + 1, &zoom, &x, &y) != 0)
        return 2;
    struct blkcache *cache = NULL;
    if (cache_mib > 0u) {
        cache = blkcache_new(cache_mib);
        if (cache == NULL)
            return file_error("count", args[0], "out of memory");
    }
    uint64_t pts = 0;
    int rc = 0;
    struct tilefile_explain ex;
    memset(&ex, 0, sizeof ex);
    if (is_gpsm_path(args[0])) {
        struct manifest *m = NULL;
        char err[192];
        if (manifest_open(args[0], cache, &m, err, sizeof err) != 0) {
            blkcache_free(cache);
            return file_error("count", args[0], err);
        }
        for (unsigned rep = 0; rep < repeat; rep++) {
            tilefile_explain_reset();
            if (has_bbox) {
                int arc = manifest_area_count(m, &box, has_t0, t0, t1, &pts);
                rc = arc == AREA_OK ? 0 : arc == AREA_NO_MEMORY ? -2 : -1;
            } else {
                rc = manifest_count_tile_time(m, zoom, x, y, has_t0, t0, t1, &pts);
            }
            if (rc != 0)
                break;
            tilefile_explain_get(&ex);
        }
        manifest_close(m);
        blkcache_free(cache);
    } else {
        struct tilefile tf;
        if (open_gpt("count", args[0], &tf) != 0) {
            blkcache_free(cache);
            return 1;
        }
        if (has_t0 && !tilefile_has_time(&tf)) {
            tilefile_close(&tf);
            blkcache_free(cache);
            file_error("count", args[0], "has no time index");
            return 2;
        }
        if (cache != NULL)
            tilefile_set_cache(&tf, cache);
        for (unsigned rep = 0; rep < repeat; rep++) {
            tilefile_explain_reset();
            if (has_bbox) {
                int arc = has_t0 ? area_count_checked_time(&tf, &box, t0, t1, &pts, NULL)
                                 : area_count_checked(&tf, &box, &pts, NULL);
                rc = arc == AREA_OK ? 0 : arc == AREA_NO_MEMORY ? -2 : -1;
            } else if (has_t0) {
                rc = tilefile_count_tile_time(&tf, zoom, x, y, t0, t1, &pts);
            } else {
                uint64_t first = 0, end = 0;
                rc = tilefile_find_tile(&tf, zoom, x, y, &first, &end);
                pts = end - first;
            }
            if (rc != 0)
                break;
            tilefile_explain_get(&ex);
        }
        tilefile_close(&tf);
        blkcache_free(cache);
    }
    if (rc != 0)
        return rc == -2 ? file_error("count", args[0], "out of memory")
                        : file_error("count", args[0], "broken .gpt: checksum mismatch or read error");
    printf("points=%" PRIu64 "\n", pts);
    if (explain)
        print_explain(&ex);
    return 0;
}

#define RENDER_USAGE \
    "usage: gpstiles render FILE.gpt|.gpt2|.gpsm Z X Y [--t0 SEC --t1 SEC] [--cache-mib 64] [--repeat 1] [--explain] -o OUT.png"

/* gpstiles render FILE.gpt Z X Y ... -o OUT.png: draws one tile to a PNG file. */
static int cmd_render(int argc, char **argv)
{
    const char *out_path = NULL;
    char *args[4];
    int n = 0, has_t0 = 0, has_t1 = 0, has_cache = 0, has_repeat = 0, explain = 0;
    int64_t t0 = 0, t1 = 0;
    unsigned cache_mib = BLKCACHE_DEFAULT_MIB, repeat = 1u;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && out_path == NULL) {
            if (i + 1 >= argc || argv[i + 1][0] == '\0')
                return bad_argument("render", "-o", i + 1 < argc ? argv[i + 1] : argv[i], RENDER_USAGE);
            out_path = argv[++i];
        } else if (strcmp(argv[i], "--t0") == 0 && !has_t0) {
            if (i + 1 >= argc || parse_i64_cli(argv[i + 1], &t0) != 0)
                return bad_argument("render", "--t0", i + 1 < argc ? argv[i + 1] : argv[i],
                                    "want a whole signed integer (Unix seconds)");
            has_t0 = 1;
            i++;
        } else if (strcmp(argv[i], "--t1") == 0 && !has_t1) {
            if (i + 1 >= argc || parse_i64_cli(argv[i + 1], &t1) != 0)
                return bad_argument("render", "--t1", i + 1 < argc ? argv[i + 1] : argv[i],
                                    "want a whole signed integer (Unix seconds)");
            has_t1 = 1;
            i++;
        } else if (strcmp(argv[i], "--cache-mib") == 0 && !has_cache) {
            if (i + 1 >= argc)
                return bad_argument("render", "--cache-mib", argv[i], RENDER_USAGE);
            if (parse_cache_mib("render", argv[++i], &cache_mib) != 0)
                return 2;
            has_cache = 1;
        } else if (strcmp(argv[i], "--repeat") == 0 && !has_repeat) {
            if (i + 1 >= argc)
                return bad_argument("render", "--repeat", argv[i], RENDER_USAGE);
            if (parse_repeat("render", argv[++i], &repeat) != 0)
                return 2;
            has_repeat = 1;
        } else if (strcmp(argv[i], "--explain") == 0 && !explain) {
            explain = 1;
        } else if (argv[i][0] == '-' && (n == 0 || argv[i][1] < '0' || argv[i][1] > '9')) {
            return bad_argument("render", "argument", argv[i], RENDER_USAGE);
        } else if (n < 4) {
            args[n++] = argv[i];
        } else {
            return bad_argument("render", "argument", argv[i], RENDER_USAGE);
        }
    }
    if (n < 4 || out_path == NULL) {
        fputs("gpstiles render: missing arguments (" RENDER_USAGE ")\n", stderr);
        return 2;
    }
    if (has_t0 != has_t1) {
        fputs("gpstiles render: --t0 and --t1 must both be given\n", stderr);
        return 2;
    }
    if (has_t0 && t0 > t1) {
        fputs("gpstiles render: --t0 must be <= --t1\n", stderr);
        return 2;
    }
    unsigned zoom;
    uint32_t x, y;
    if (parse_tile("render", args + 1, &zoom, &x, &y) != 0)
        return 2;
    if (same_file(args[0], out_path)) /* the rename would replace the dataset with a picture */
        return bad_argument("render", "-o", out_path, "it is also the input file");
    /* Pin and validate the output destination before opening or drawing the input dataset. */
    struct temp_output tmp;
    if (open_temp_beside("render", out_path, &tmp) != 0)
        return 1;
    int status = 1;
    unsigned char *png = NULL;
    size_t size = 0;
    uint64_t points = 0;
    struct blkcache *cache = NULL;
    struct tilefile_explain ex;
    memset(&ex, 0, sizeof ex);
    if (same_file_at(args[0], tmp.dir_fd, tmp.out_name)) {
        status = bad_argument("render", "-o", out_path, "it is also the input file");
        goto render_done;
    }
    if (cache_mib > 0u) {
        cache = blkcache_new(cache_mib);
        if (cache == NULL) {
            fputs("gpstiles render: out of memory\n", stderr);
            goto render_done;
        }
    }
    int rc = RENDER_OK;
    if (is_gpsm_path(args[0])) {
        struct manifest *m = NULL;
        char err[192];
        if (manifest_open(args[0], cache, &m, err, sizeof err) != 0) {
            file_error("render", args[0], err);
            goto render_done;
        }
        /* Refuse to overwrite the manifest itself or any of its referenced segment files. */
        struct stat out_st;
        if (fstatat(tmp.dir_fd, tmp.out_name, &out_st, AT_SYMLINK_NOFOLLOW) == 0) {
            int alias = (m->manifest_stat.valid && (uint64_t)out_st.st_dev == m->manifest_stat.dev &&
                         (uint64_t)out_st.st_ino == m->manifest_stat.ino);
            for (uint32_t si = 0u; !alias && si < m->seg_count; si++) {
                if (m->segs[si].tf.open_stat.valid &&
                    (uint64_t)out_st.st_dev == m->segs[si].tf.open_stat.dev &&
                    (uint64_t)out_st.st_ino == m->segs[si].tf.open_stat.ino)
                    alias = 1;
            }
            if (alias) {
                manifest_close(m);
                status = bad_argument("render", "-o", out_path, "it is an input manifest or segment file");
                goto render_done;
            }
        }
        int owned = 0;
        uint64_t *counts = tilefile_counts_acquire(&owned);
        if (counts == NULL) {
            manifest_close(m);
            fputs("gpstiles render: out of memory\n", stderr);
            goto render_done;
        }
        for (unsigned rep = 0; rep < repeat; rep++) {
            free(png);
            png = NULL;
            size = 0;
            points = 0;
            tilefile_explain_reset();
            int crc = has_t0 ? manifest_tile_counts_time(m, zoom, x, y, t0, t1, counts, &points)
                             : manifest_tile_counts(m, zoom, x, y, counts, &points);
            if (crc != 0) {
                rc = crc == -2 ? RENDER_NO_MEMORY : crc == -4 ? RENDER_IO_ERROR : RENDER_DATA_ERROR;
                break;
            }
            if (render_png(counts, m->header.max_pixel_count[zoom], &png, &size) != 0) {
                rc = RENDER_NO_MEMORY;
                break;
            }
            tilefile_explain_get(&ex);
        }
        tilefile_counts_release(counts, owned);
        manifest_close(m);
    } else {
        struct tilefile tf;
        if (open_gpt("render", args[0], &tf) != 0)
            goto render_done;
        if (has_t0 && !tilefile_has_time(&tf)) {
            tilefile_close(&tf);
            file_error("render", args[0], "has no time index");
            status = 2;
            goto render_done;
        }
        if (cache != NULL)
            tilefile_set_cache(&tf, cache);
        for (unsigned rep = 0; rep < repeat; rep++) {
            free(png);
            png = NULL;
            size = 0;
            points = 0;
            tilefile_explain_reset();
            rc = has_t0 ? render_tile_time(&tf, zoom, x, y, t0, t1, &png, &size, &points)
                        : render_tile(&tf, zoom, x, y, &png, &size, &points);
            if (rc != RENDER_OK)
                break;
            tilefile_explain_get(&ex);
        }
        tilefile_close(&tf);
    }
    blkcache_free(cache);
    cache = NULL;
    if (rc != RENDER_OK) {
        if (rc == RENDER_DATA_ERROR || rc == RENDER_IO_ERROR)
            file_error("render", args[0], "broken .gpt: checksum mismatch or read error");
        else
            fputs("gpstiles render: out of memory\n", stderr);
        goto render_done;
    }
    errno = 0;
    status = sys_fwrite(png, 1, size, tmp.fp) == size ? 0 : file_error("render", out_path, strerror(errno != 0 ? errno : EIO));
render_done:
    blkcache_free(cache);
    status = close_temp("render", &tmp, out_path, status);
    int render_lock = -1;
    if (status == 0 && is_gpsm_path(args[0])) {
        char cerr[192] = "";
        render_lock = manifest_dir_lock(tmp.dir_fd, cerr, sizeof cerr);
        if (render_lock < 0) {
            status = file_error("render", out_path, cerr);
        } else if (manifest_dir_refuses_clobber(tmp.dir_fd, tmp.out_name, cerr, sizeof cerr) != 0) {
            status = bad_argument("render", "-o", out_path, cerr[0] != '\0' ? cerr : "refusing to overwrite manifest file");
        }
    }
    status = finish_temp("render", &tmp, out_path, status);
    if (render_lock >= 0)
        close(render_lock);
    free(png);
    if (status == 0) {
        printf("points=%" PRIu64 " bytes=%zu\n", points, size);
        if (explain)
            print_explain(&ex);
    }
    return status;
}

#define BENCH_USAGE "usage: gpstiles bench FILE.gpt|.gpt2 [--t0 SEC --t1 SEC] [--cache-mib 64]"
#define BENCH_TILES 100 /* renders timed per zoom */

static int compare_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static int cmd_bench(int argc, char **argv)
{
    const char *path = NULL;
    int has_t0 = 0, has_t1 = 0, has_cache = 0;
    int64_t t0 = 0, t1 = 0;
    unsigned cache_mib = BLKCACHE_DEFAULT_MIB;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--t0") == 0 && !has_t0) {
            if (i + 1 >= argc || parse_i64_cli(argv[i + 1], &t0) != 0)
                return bad_argument("bench", "--t0", i + 1 < argc ? argv[i + 1] : argv[i],
                                    "want a whole signed integer (Unix seconds)");
            has_t0 = 1;
            i++;
        } else if (strcmp(argv[i], "--t1") == 0 && !has_t1) {
            if (i + 1 >= argc || parse_i64_cli(argv[i + 1], &t1) != 0)
                return bad_argument("bench", "--t1", i + 1 < argc ? argv[i + 1] : argv[i],
                                    "want a whole signed integer (Unix seconds)");
            has_t1 = 1;
            i++;
        } else if (strcmp(argv[i], "--cache-mib") == 0 && !has_cache) {
            if (i + 1 >= argc)
                return bad_argument("bench", "--cache-mib", argv[i], BENCH_USAGE);
            if (parse_cache_mib("bench", argv[++i], &cache_mib) != 0)
                return 2;
            has_cache = 1;
        } else if (path == NULL && argv[i][0] != '-') {
            path = argv[i];
        } else {
            return bad_argument("bench", "argument", argv[i], BENCH_USAGE);
        }
    }
    if (path == NULL) {
        fputs("gpstiles bench: missing arguments (" BENCH_USAGE ")\n", stderr);
        return 2;
    }
    if (has_t0 != has_t1) {
        fputs("gpstiles bench: --t0 and --t1 must both be given\n", stderr);
        return 2;
    }
    if (has_t0 && t0 > t1) {
        fputs("gpstiles bench: --t0 must be <= --t1\n", stderr);
        return 2;
    }
    struct tilefile tf;
    if (open_gpt("bench", path, &tf) != 0)
        return 1;
    if (has_t0 && !tilefile_has_time(&tf)) {
        tilefile_close(&tf);
        file_error("bench", path, "has no time index");
        return 2;
    }
    if (tf.header.count == 0) {
        tilefile_close(&tf);
        return file_error("bench", path, "has no points to time");
    }
    struct blkcache *cache = NULL;
    if (cache_mib > 0u) {
        cache = blkcache_new(cache_mib);
        if (cache == NULL) {
            tilefile_close(&tf);
            return file_error("bench", path, "out of memory");
        }
        tilefile_set_cache(&tf, cache);
    }
    printf("zoom renders tiles p50_ms p99_ms max_ms points_per_render\n");
    for (unsigned zoom = 0; zoom <= GEO_MAX_ZOOM; zoom++) {
        double ms[BENCH_TILES];
        struct geo_tile timed[BENCH_TILES];
        uint64_t points_total = 0;
        int distinct = 0;
        for (int k = 0; k < BENCH_TILES; k++) {
            uint64_t idx = (tf.header.count / BENCH_TILES) * (uint64_t)k +
                           ((tf.header.count % BENCH_TILES) * (uint64_t)k) / BENCH_TILES;
            uint64_t code = 0;
            int read_rc = tilefile_read_code(&tf, idx, &code);
            if (read_rc != 0) {
                tilefile_close(&tf);
                blkcache_free(cache);
                return read_rc == -2 ? file_error("bench", path, "out of memory")
                                     : file_error("bench", path, "broken .gpt: checksum mismatch or read error");
            }
            struct geo_tile tile = geo_tile_of(code, zoom);
            int seen = 0;
            for (int j = 0; j < k && !seen; j++)
                seen = timed[j].x == tile.x && timed[j].y == tile.y;
            distinct += !seen;
            timed[k] = tile;
            struct timespec start, end;
            unsigned char *png;
            size_t size;
            uint64_t points;
            clock_gettime(CLOCK_MONOTONIC, &start);
            int rc = has_t0 ? render_tile_time(&tf, zoom, tile.x, tile.y, t0, t1, &png, &size, &points)
                            : render_tile(&tf, zoom, tile.x, tile.y, &png, &size, &points);
            clock_gettime(CLOCK_MONOTONIC, &end);
            if (rc != RENDER_OK) {
                tilefile_close(&tf);
                blkcache_free(cache);
                if (rc == RENDER_DATA_ERROR || rc == RENDER_IO_ERROR)
                    return file_error("bench", path, "broken .gpt: checksum mismatch or read error");
                fputs("gpstiles bench: out of memory\n", stderr);
                return 1;
            }
            free(png);
            ms[k] = (double)(end.tv_sec - start.tv_sec) * 1e3 + (double)(end.tv_nsec - start.tv_nsec) / 1e6;
            points_total += points;
        }
        qsort(ms, BENCH_TILES, sizeof ms[0], compare_double);
        printf("%u %d %d %.2f %.2f %.2f %" PRIu64 "\n", zoom, BENCH_TILES, distinct, ms[BENCH_TILES / 2 - 1],
               ms[(BENCH_TILES * 99 + 99) / 100 - 1], ms[BENCH_TILES - 1], points_total / BENCH_TILES);
    }
    tilefile_close(&tf);
    blkcache_free(cache);
    return 0;
}

#define MANIFEST_USAGE \
    "usage: gpstiles manifest (add MANIFEST.gpsm SEG.gpt2... | drop MANIFEST.gpsm (--before SEC | --slot K | --file NAME) | gc MANIFEST.gpsm [--dry-run])"

static int cmd_manifest(int argc, char **argv)
{
    if (argc < 2) {
        fputs("gpstiles manifest: missing subcommand (" MANIFEST_USAGE ")\n", stderr);
        return 2;
    }
    const char *sub = argv[1];
    char err[192];
    err[0] = '\0';
    if (strcmp(sub, "add") == 0) {
        if (argc < 4) {
            fputs("gpstiles manifest add: missing arguments (usage: gpstiles manifest add MANIFEST.gpsm SEG.gpt2...)\n",
                  stderr);
            return 2;
        }
        for (int i = 2; i < argc; i++) {
            if (argv[i][0] == '-')
                return bad_argument("manifest", "argument", argv[i], MANIFEST_USAGE);
        }
        const char *mpath = argv[2];
        if (!is_gpsm_path(mpath))
            return bad_argument("manifest", "manifest", mpath, "want a NAME.gpsm path");
        struct manifest_commit_info info;
        if (manifest_cmd_add(mpath, (const char *const *)(argv + 3), (size_t)(argc - 3), &info, err, sizeof err) != 0)
            return file_error("manifest", mpath, err[0] != '\0' ? err : "add failed");
        printf("generation=%" PRIu64 " segments=%" PRIu32 " points=%" PRIu64 " bytes=%" PRIu64 "\n", info.generation,
               info.seg_count, info.total_points, info.total_bytes);
        return 0;
    }
    if (strcmp(sub, "drop") == 0) {
        if (argc < 5) {
            fputs("gpstiles manifest drop: missing arguments (usage: gpstiles manifest drop MANIFEST.gpsm (--before SEC | --slot K | --file NAME))\n",
                  stderr);
            return 2;
        }
        const char *mpath = argv[2];
        if (!is_gpsm_path(mpath))
            return bad_argument("manifest", "manifest", mpath, "want a NAME.gpsm path");
        if (argc != 5)
            return bad_argument("manifest", "argument", argv[5 < argc ? 5 : argc - 1], MANIFEST_USAGE);
        enum manifest_drop_kind kind = 0;
        int64_t num_arg = 0;
        const char *file_arg = NULL;
        if (strcmp(argv[3], "--before") == 0) {
            if (parse_i64_cli(argv[4], &num_arg) != 0)
                return bad_argument("manifest", "--before", argv[4], "want a whole signed integer (Unix seconds)");
            kind = MANIFEST_DROP_BEFORE;
        } else if (strcmp(argv[3], "--slot") == 0) {
            if (parse_i64_cli(argv[4], &num_arg) != 0)
                return bad_argument("manifest", "--slot", argv[4], "want a whole signed slot index");
            kind = MANIFEST_DROP_SLOT;
        } else if (strcmp(argv[3], "--file") == 0) {
            if (argv[4][0] == '\0')
                return bad_argument("manifest", "--file", argv[4], "want a segment filename");
            file_arg = argv[4];
            kind = MANIFEST_DROP_FILE;
        } else {
            return bad_argument("manifest", "argument", argv[3], MANIFEST_USAGE);
        }
        struct manifest_commit_info info;
        uint32_t dropped = 0u;
        if (manifest_cmd_drop(mpath, kind, num_arg, file_arg, &info, &dropped, err, sizeof err) != 0)
            return file_error("manifest", mpath, err[0] != '\0' ? err : "drop failed");
        printf("dropped=%" PRIu32 " generation=%" PRIu64 " segments=%" PRIu32 " points=%" PRIu64 " bytes=%" PRIu64 "\n",
               dropped, info.generation, info.seg_count, info.total_points, info.total_bytes);
        return 0;
    }
    if (strcmp(sub, "gc") == 0) {
        int dry_run = 0;
        const char *mpath = NULL;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--dry-run") == 0 && !dry_run)
                dry_run = 1;
            else if (argv[i][0] != '-' && mpath == NULL)
                mpath = argv[i];
            else
                return bad_argument("manifest", "argument", argv[i], MANIFEST_USAGE);
        }
        if (mpath == NULL) {
            fputs("gpstiles manifest gc: missing arguments (usage: gpstiles manifest gc MANIFEST.gpsm [--dry-run])\n",
                  stderr);
            return 2;
        }
        if (!is_gpsm_path(mpath))
            return bad_argument("manifest", "manifest", mpath, "want a NAME.gpsm path");
        uint32_t removed = 0u, kept = 0u;
        if (manifest_cmd_gc(mpath, dry_run, &removed, &kept, err, sizeof err) != 0)
            return file_error("manifest", mpath, err[0] != '\0' ? err : "gc failed");
        printf("removed=%" PRIu32 " kept=%" PRIu32 "%s\n", removed, kept, dry_run ? " dry_run=1" : "");
        return 0;
    }
    return bad_argument("manifest", "subcommand", sub, "want add, drop, or gc");
}

#define MERGE_USAGE \
    "usage: gpstiles merge [--mem SIZE] [--tmp DIR] [--compact] [--grid A:S] [-o OUT.gpt2|.gpsm] INPUT..."

static int cmd_merge(int argc, char **argv)
{
    struct manifest_merge_opts opts;
    memset(&opts, 0, sizeof opts);
    opts.mem_bytes = 1024u * MIB;
    int compact = 0;
    const char *out_path = NULL;
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        const char *option = argv[i];
        if (strcmp(option, "--compact") == 0) {
            compact = 1;
            continue;
        }
        if (i + 1 >= argc)
            return bad_argument("merge", "argument", option, MERGE_USAGE);
        const char *value = argv[++i];
        if (strcmp(option, "--mem") == 0) {
            if (parse_mem(value, &opts.mem_bytes) != 0)
                return bad_argument("merge", "--mem", value, "want a size from 1M to 64G, like 512M or 1G");
        } else if (strcmp(option, "--tmp") == 0) {
            if (value[0] == '\0')
                return bad_argument("merge", "--tmp", value, "want a folder");
            opts.tmp_dir = value;
        } else if (strcmp(option, "--grid") == 0) {
            if (opts.has_grid)
                return bad_argument("merge", "--grid", value, "given more than once");
            if (parse_grid_arg(value, &opts.grid_anchor, &opts.grid_step) != 0)
                return bad_argument("merge", "--grid", value,
                                    "want ANCHOR:STEP where ANCHOR is signed Unix seconds and STEP >= 1");
            opts.has_grid = 1;
        } else if (strcmp(option, "-o") == 0) {
            if (value[0] == '\0')
                return bad_argument("merge", "-o", value, "want a file name");
            out_path = value;
        } else {
            return bad_argument("merge", "argument", option, MERGE_USAGE);
        }
    }
    char **inputs = argv + i;
    int input_n = argc - i;
    if (input_n == 0) {
        fputs("gpstiles merge: missing arguments (" MERGE_USAGE ")\n", stderr);
        return 2;
    }
    for (int k = 0; k < input_n; k++) {
        if (inputs[k][0] == '-')
            return bad_argument("merge", "argument", inputs[k], "options go before the input files");
    }
    char err[192];
    err[0] = '\0';
    if (compact) {
        if (input_n != 1 || !is_gpsm_path(inputs[0]))
            return bad_argument("merge", "--compact", inputs[0], "want one input MANIFEST.gpsm");
        if (opts.has_grid) {
            fputs("gpstiles merge: --compact preserves the manifest grid and cannot be combined with --grid\n", stderr);
            return 2;
        }
        const char *dst = out_path != NULL ? out_path : inputs[0];
        if (!is_gpsm_path(dst))
            return bad_argument("merge", "-o", dst, "with --compact, want a NAME.gpsm output");
        struct manifest_commit_info info;
        uint32_t before_segs = 0u;
        if (manifest_cmd_merge_compact(inputs[0], dst, &opts, &info, &before_segs, err, sizeof err) != 0)
            return file_error("merge", dst, err[0] != '\0' ? err : "compaction failed");
        printf("before_segments=%" PRIu32 " segments=%" PRIu32 " generation=%" PRIu64 " points=%" PRIu64 " bytes=%" PRIu64
               "\n",
               before_segs, info.seg_count, info.generation, info.total_points, info.total_bytes);
        return 0;
    }
    if (out_path == NULL) {
        fputs("gpstiles merge: missing -o OUT.gpt2 (" MERGE_USAGE ")\n", stderr);
        return 2;
    }
    if (is_gpsm_path(out_path)) {
        fputs("gpstiles merge: use --compact to write a .gpsm manifest, or -o OUT.gpt2 to merge into one .gpt2\n",
              stderr);
        return 2;
    }
    uint64_t pts = 0u, bytes = 0u;
    if (manifest_cmd_merge_to_gpt2((const char *const *)inputs, (size_t)input_n, out_path, &opts, &pts, &bytes, err,
                                   sizeof err) != 0)
        return file_error("merge", out_path, err[0] != '\0' ? err : "merge failed");
    printf("points=%" PRIu64 " bytes=%" PRIu64 "\n", pts, bytes);
    return 0;
}

#define SERVE_USAGE \
    "usage: gpstiles serve [--host 127.0.0.1] [--port 8080] [--timeout 10] [--cache-mib 64] [--access-log] [--cors ORIGIN] [--allow-host HOST] [--allow-frame-origin ORIGIN] [--public-cache] FILE.gpt|.gpt2|.gpsm..."

static int serve_error(const char *what, const char *arg, const char *want)
{
    return bad_argument("serve", what, arg, want);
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

/* gpstiles serve ...: opens every .gpt and serves them until killed (DESIGN §9.1, §9.2). A dataset's
 * id is its file name without .gpt. */
static int cmd_serve(int argc, char **argv)
{
    const char *host = "127.0.0.1";
    unsigned long port = 8080, timeout = SERVER_TIMEOUT_SECONDS;
    unsigned cache_mib = BLKCACHE_DEFAULT_MIB;
    int access_log = 0, public_cache = 0;
    const char *cors_origin = NULL;
    const char *frame_origin = NULL;
    const char *allow_hosts[SERVER_MAX_ALLOW_HOSTS];
    size_t allow_host_count = 0u;
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        const char *option = argv[i];
        if (strcmp(option, "--access-log") == 0) {
            access_log = 1;
            continue;
        }
        if (strcmp(option, "--public-cache") == 0) {
            public_cache = 1;
            continue;
        }
        if (i + 1 >= argc)
            return serve_error("argument", option, SERVE_USAGE);
        const char *value = argv[++i];
        if (strcmp(option, "--host") == 0) {
            struct in_addr address;
            if (inet_pton(AF_INET, value, &address) != 1)
                return serve_error("--host", value, "want an IPv4 address such as 127.0.0.1");
            host = value;
        } else if (strcmp(option, "--port") == 0) {
            if (parse_whole(value, 65535, &port) != 0)
                return serve_error("--port", value, "want a port number from 0 to 65535 (0: any free port)");
        } else if (strcmp(option, "--timeout") == 0) {
            if (parse_whole(value, 3600, &timeout) != 0 || timeout == 0)
                return serve_error("--timeout", value, "want the seconds a client has to send its request, 1 to 3600");
        } else if (strcmp(option, "--cache-mib") == 0) {
            if (parse_cache_mib("serve", value, &cache_mib) != 0)
                return 2;
        } else if (strcmp(option, "--cors") == 0) {
            if (!valid_cors_origin(value))
                return serve_error("--cors", value, "want '*' or an origin such as https://example.com (<= 128 chars)");
            cors_origin = value;
        } else if (strcmp(option, "--allow-host") == 0) {
            if (!valid_allow_host(value))
                return serve_error("--allow-host", value, "want a hostname such as maps.example.com (no port)");
            if (allow_host_count >= SERVER_MAX_ALLOW_HOSTS)
                return serve_error("--allow-host", value, "at most 16 allowed hosts");
            allow_hosts[allow_host_count++] = value;
        } else if (strcmp(option, "--allow-frame-origin") == 0) {
            if (frame_origin != NULL)
                return serve_error("--allow-frame-origin", value, "given more than once");
            if (!server_valid_frame_origin(value))
                return serve_error("--allow-frame-origin", value,
                                   "want an http(s)://host[:port] origin (DNS or IPv4, no path/query/whitespace)");
            frame_origin = value;
        } else {
            return serve_error("argument", option, SERVE_USAGE);
        }
    }
    int count = argc - i;
    if (count == 0) {
        fputs("gpstiles serve: missing arguments (" SERVE_USAGE ")\n", stderr);
        return 2;
    }
    if (count > SERVER_MAX_DATASETS)
        return serve_error("argument", argv[i + SERVER_MAX_DATASETS], "at most 32 dataset files");
    static struct dataset datasets[SERVER_MAX_DATASETS];
    memset(datasets, 0, sizeof datasets);
    size_t manifest_count = 0u, single_count = 0u;
    for (int d = 0; d < count; d++) {
        const char *path = argv[i + d], *slash = strrchr(path, '/');
        const char *name = slash != NULL ? slash + 1 : path;
        size_t length = strlen(name);
        size_t ext = 0;
        int is_man = 0;
        if (length >= 6 && strcmp(name + length - 5, ".gpt2") == 0) {
            ext = 5;
        } else if (length >= 6 && strcmp(name + length - 5, ".gpsm") == 0) {
            ext = 5;
            is_man = 1;
        } else if (length >= 5 && strcmp(name + length - 4, ".gpt") == 0) {
            ext = 4;
        }
        if (ext == 0 || length - ext > SERVER_MAX_ID) {
            return serve_error("file name", path,
                               "want NAME.gpt, NAME.gpt2, or NAME.gpsm: its NAME, 1 to 32 of a-z 0-9 - _, is the dataset id");
        }
        memcpy(datasets[d].id, name, length - ext);
        datasets[d].id[length - ext] = '\0';
        if (!server_valid_id(datasets[d].id)) {
            return serve_error("file name", path,
                               "want NAME.gpt, NAME.gpt2, or NAME.gpsm: its NAME, 1 to 32 of a-z 0-9 - _, is the dataset id");
        }
        for (int e = 0; e < d; e++) {
            if (strcmp(datasets[e].id, datasets[d].id) == 0)
                return serve_error("file name", path, "two files have the same dataset id");
        }
        if (is_man) {
            datasets[d].manifest_path = path;
            manifest_count++;
        } else {
            single_count++;
        }
    }
    if (manifest_count > 0u) {
        uint64_t need_fds = 64u + (uint64_t)SERVER_MAX_CONNECTIONS + (uint64_t)single_count +
                            (uint64_t)manifest_count +
                            2u * (1u + (uint64_t)MANIFEST_MAX_SEGMENTS) * (uint64_t)manifest_count;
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
                fprintf(stderr,
                        "gpstiles serve: RLIMIT_NOFILE (%" PRIu64 ") is too low for %zu manifest dataset(s) "
                        "(need at least %" PRIu64 " open files; raise ulimit -n)\n",
                        (uint64_t)rl.rlim_cur, manifest_count, need_fds);
                return 1;
            }
        }
    }
    struct blkcache *cache = NULL;
    if (cache_mib > 0u) {
        cache = blkcache_new(cache_mib);
        if (cache == NULL) {
            fputs("gpstiles serve: out of memory allocating block cache\n", stderr);
            return 1;
        }
    }
    for (int d = 0; d < count; d++) {
        if (datasets[d].manifest_path != NULL)
            continue;
        if (open_gpt("serve", argv[i + d], &datasets[d].file) != 0) {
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
        .access_log = access_log,
        .cors_origin = cors_origin,
        .allow_hosts = allow_host_count > 0u ? allow_hosts : NULL,
        .allow_host_count = allow_host_count,
        .public_cache = public_cache,
        .frame_origin = frame_origin,
    };
    int rc = server_run_opts(host, (unsigned)port, (unsigned)timeout, datasets, (size_t)count, &sopts);
    for (int d = 0; d < count; d++) {
        if (datasets[d].manifest_path == NULL)
            tilefile_close(&datasets[d].file);
    }
    blkcache_free(cache);
    return rc;
}

#define DEMO_USAGE \
    "usage: gpstiles demo [--count N] [--seed S] [--host 127.0.0.1] [--port 8080] [--cache-mib 64] [-o OUT.gpt2] [--no-serve]"

static int demo_error(const char *what, const char *arg, const char *want)
{
    return bad_argument("demo", what, arg, want);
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
static int cmd_demo(int argc, char **argv)
{
    uint64_t count = DEMO_DEFAULT_COUNT;
    uint64_t seed = DEMO_DEFAULT_SEED;
    const char *host = "127.0.0.1";
    unsigned long port = 8080;
    unsigned cache_mib = BLKCACHE_DEFAULT_MIB;
    const char *out_path = NULL;
    int port_explicit = 0, no_serve = 0;

    for (int i = 1; i < argc; i++) {
        const char *option = argv[i];
        if (strcmp(option, "--no-serve") == 0) {
            no_serve = 1;
            continue;
        }
        if (option[0] != '-' || i + 1 >= argc)
            return demo_error("argument", option, DEMO_USAGE);
        const char *value = argv[++i];
        if (strcmp(option, "--count") == 0) {
            if (parse_u64_pos(value, DEMO_MAX_COUNT, &count) != 0)
                return demo_error("--count", value, "want a whole number from 1 to 20000000");
        } else if (strcmp(option, "--seed") == 0) {
            if (parse_u64_pos(value, UINT64_MAX, &seed) != 0)
                return demo_error("--seed", value, "want a positive integer seed");
        } else if (strcmp(option, "--host") == 0) {
            struct in_addr addr;
            if (inet_pton(AF_INET, value, &addr) != 1)
                return demo_error("--host", value, "want an IPv4 address such as 127.0.0.1");
            host = value;
        } else if (strcmp(option, "--port") == 0) {
            if (parse_whole(value, 65535, &port) != 0)
                return demo_error("--port", value, "want a port number from 0 to 65535 (0: any free port)");
            port_explicit = 1;
        } else if (strcmp(option, "--cache-mib") == 0) {
            if (parse_cache_mib("demo", value, &cache_mib) != 0)
                return 2;
        } else if (strcmp(option, "-o") == 0) {
            if (value[0] == '\0')
                return demo_error("-o", value, "want a file name");
            out_path = value;
        } else {
            return demo_error("argument", option, DEMO_USAGE);
        }
    }
    if (no_serve && out_path == NULL) {
        fputs("gpstiles demo: --no-serve requires -o OUT.gpt2 (" DEMO_USAGE ")\n", stderr);
        return 2;
    }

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
        if (open_temp_beside("demo", out_path, &tmp) != 0)
            return 1;
        owned_dir = folder_of(out_path);
        if (owned_dir == NULL) {
            int st = close_temp("demo", &tmp, out_path, 1);
            finish_temp("demo", &tmp, out_path, st);
            return file_error("demo", out_path, strerror(ENOMEM));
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
            fputs("gpstiles demo: out of memory\n", stderr);
            return 1;
        }
        memcpy(owned_dir, base_tmp, blen);
        owned_dir[blen] = '\0';
        tmp_folder = owned_dir;

        int dfd;
        while ((dfd = open(tmp_folder, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0 && errno == EINTR)
            ;
        if (dfd < 0) {
            int err = errno;
            file_error("demo", tmp_folder, strerror(err));
            free(owned_dir);
            return 1;
        }
        static const char pat[] = "/gpstiles-demo-XXXXXX.gpt2";
        ephemeral_path = sys_malloc(blen + sizeof pat);
        if (ephemeral_path == NULL) {
            close(dfd);
            free(owned_dir);
            fputs("gpstiles demo: out of memory\n", stderr);
            return 1;
        }
        memcpy(ephemeral_path, tmp_folder, blen);
        memcpy(ephemeral_path + blen, pat, sizeof pat);
        const char *rel = ephemeral_path + blen + 1u;
        char *xs = ephemeral_path + blen + 15u; /* points at "XXXXXX" */
        install_signal_handlers();
        int open_err = 0;
        int fd = create_unique_in(dfd, rel, xs, 1, &open_err);
        FILE *fp = NULL;
        if (fd >= 0) {
            fp = sys_fdopen(fd, "w+b");
            if (fp == NULL)
                open_err = errno;
        }
        if (fp == NULL) {
            if (fd >= 0) {
                close(fd);
                sigset_t saved;
                block_fatal_signals(&saved);
                (void)unlinkat(dfd, rel, 0);
                temp_dir_fd = -1;
                temp_name = NULL;
                restore_signals(&saved);
            }
            close(dfd);
            file_error("demo", ephemeral_path, strerror(open_err != 0 ? open_err : EIO));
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
        fprintf(stderr, "gpstiles demo: generating %" PRIu64 " synthetic timed global flights (.gpt2)...\n", count);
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
        status = file_error("demo", tmp_folder, strerror(errno != 0 ? errno : EIO));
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
        status = close_temp("demo", &tmp, out_display, status);
    if (out_path != NULL) {
        status = finish_temp("demo", &tmp, out_path, status);
    } else if (status != 0 && ephemeral_dir_fd >= 0) {
        sigset_t saved;
        block_fatal_signals(&saved);
        (void)unlinkat(ephemeral_dir_fd, ephemeral_name, 0);
        temp_dir_fd = -1;
        temp_name = NULL;
        restore_signals(&saved);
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

    fprintf(stderr, "gpstiles demo: built %" PRIu64 " points (%.1f MB) in %.2fs — press Ctrl-C to stop\n",
            header.count, (double)fbytes / (1024.0 * 1024.0), mono_elapsed_sec(&t_start, &t_built));

    static struct dataset ds;
    memset(&ds, 0, sizeof ds);
    strcpy(ds.id, "demo");
    if (out_path != NULL) {
        const char *slash = strrchr(out_path, '/');
        const char *base = slash != NULL ? slash + 1 : out_path;
        size_t blen = strlen(base);
        if (blen >= 6 && strcmp(base + blen - 5, ".gpt2") == 0 && blen - 5 <= SERVER_MAX_ID) {
            char cand[SERVER_MAX_ID + 1];
            memcpy(cand, base, blen - 5);
            cand[blen - 5] = '\0';
            if (server_valid_id(cand))
                strcpy(ds.id, cand);
        }
    }

    int rc = 1;
    struct blkcache *cache = NULL;
    if (open_gpt("demo", serve_path, &ds.file) == 0) {
        if (cache_mib > 0u) {
            cache = blkcache_new(cache_mib);
            if (cache == NULL) {
                fputs("gpstiles demo: out of memory allocating block cache\n", stderr);
                tilefile_close(&ds.file);
                goto serve_cleanup;
            }
            tilefile_set_cache(&ds.file, cache);
        }
        if (!port_explicit && port != 0 && port_is_busy(host, (unsigned)port)) {
            fprintf(stderr, "gpstiles demo: port %lu is in use; picking a free port\n", port);
            port = 0;
        }
        struct server_opts sopts = {.cache = cache, .access_log = 0};
        rc = server_run_opts(host, (unsigned)port, SERVER_TIMEOUT_SECONDS, &ds, 1u, &sopts);
        tilefile_close(&ds.file);
        blkcache_free(cache);
    }

serve_cleanup:
    if (ephemeral_dir_fd >= 0) {
        sigset_t saved;
        block_fatal_signals(&saved);
        (void)unlinkat(ephemeral_dir_fd, ephemeral_name, 0);
        temp_dir_fd = -1;
        temp_name = NULL;
        restore_signals(&saved);
        close(ephemeral_dir_fd);
    }
    free(ephemeral_path);
    return rc;
}

/* The end of every command: if its printed result couldn't be written (stdout closed, disk full), the
 * command fails instead of reporting success. Returns status, or 1. */
static int finish_output(const char *command, int status)
{
    errno = 0;
    if (sys_fflush(stdout) != 0 || sys_ferror(stdout)) {
        fprintf(stderr, "gpstiles %s: can't write the result: %s\n", command, strerror(errno != 0 ? errno : EIO));
        return status == 0 ? 1 : status;
    }
    return status;
}

static int is_help_flag(const char *arg)
{
    return strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0;
}

static int run(int argc, char **argv)
{
    if (argc < 2) {
        fputs("gpstiles: missing command (try 'gpstiles help')\n", stderr);
        return 2;
    }
    static const struct {
        const char *name;
        int (*run)(int argc, char **argv);
        const char *help;
    } commands[] = {
        {"demo", cmd_demo,
         DEMO_USAGE "\n"
         "\nGenerate synthetic timed global flights (.gpt2) and start the local map server.\n"
         "Options:\n"
         "  --count N        number of points (1..20000000, default 2000000)\n"
         "  --seed S         positive RNG seed (default 20240101)\n"
         "  --host IP        IPv4 address to listen on (default 127.0.0.1)\n"
         "  --port P         TCP port, or 0 for any free port (default 8080; auto-fallback if busy)\n"
         "  --cache-mib M    decompressed block cache MiB (0..4096, default 64)\n"
         "  -o OUT.gpt2      save the generated .gpt2 instead of deleting it on exit\n"
         "  --no-serve       generate -o OUT.gpt2 and exit without starting HTTP\n"},
        {"where", cmd_where,
         WHERE_USAGE "\n"
         "\nPrint the Slippy Map tile Z/X/Y containing (LON, LAT) at zoom Z (0..24).\n"},
        {"import", cmd_import,
         IMPORT_USAGE "\n"
         "\nConvert CSV/TSV, JSON coordinate polylines, or GPX files into binary .pts records.\n"
         "Options:\n"
         "  --lon-col C      1-based column number or CSV header name for longitude\n"
         "  --lat-col C      1-based column number or CSV header name for latitude\n"
         "  --time-col C     optional 1-based column number or header name (Unix sec or ISO-8601 UTC/offset)\n"
         "  --polyline C     1-based column holding JSON [[lon,lat],...] coordinate lists\n"
         "  --gpx            read <trkpt lat=... lon=...> elements from GPX files\n"
         "  --raw 16|24      read headerless LE binary records: 16 (f64 lon, f64 lat) or 24 (+ i64 ts)\n"
         "  --delim D        field separator character, or 'tab' (default ',')\n"
         "  --skip N         header lines to skip per file (default 0; 1 when header names are used)\n"
         "  --strict         fail (exit 1) without replacing -o if any malformed row is encountered\n"
         "  -o OUT.pts       output .pts file (written atomically)\n"},
        {"build", cmd_build,
         BUILD_USAGE "\n"
         "\nSort .pts records into a v1 .gpt or compressed v2 .gpt2 dataset file.\n"
         "Options:\n"
         "  --mem SIZE       sort memory budget, 1M..64G (default 1024M)\n"
         "  --tmp DIR        directory for temporary sorted runs (default: beside -o)\n"
         "  --format v1|v2   output format (auto-selected as v2 when -o ends in .gpt2)\n"
         "  --time-step S    quantization step in seconds for timed .gpt2 builds (default auto)\n"
         "  --grid A:S       align timed .gpt2 to global epoch grid (anchor A Unix sec, step S sec)\n"
         "  --slot K         require --grid input to fall strictly inside signed slot index K\n"
         "  -o OUT           output .gpt or .gpt2 file (written atomically)\n"},
        {"manifest", cmd_manifest,
         MANIFEST_USAGE "\n"
         "\nManage opt-in disjoint time-epoch segment manifests (.gpsm).\n"
         "Subcommands:\n"
         "  add MANIFEST.gpsm SEG.gpt2...              copy/validate segments and commit new manifest atomically\n"
         "  drop MANIFEST.gpsm --before SEC|--slot K|--file NAME  drop matching segments (keeping >= 1)\n"
         "  gc MANIFEST.gpsm [--dry-run]               remove unreferenced <id>.s<slot>.<fp>.gpt2 orphans\n"},
        {"merge", cmd_merge,
         MERGE_USAGE "\n"
         "\nMerge .gpt2/.gpsm datasets into one .gpt2 or compact a .gpsm manifest's same-slot segments.\n"
         "Options:\n"
         "  --mem SIZE       memory budget, 1M..64G (default 1024M)\n"
         "  --tmp DIR        temporary directory (default: beside -o)\n"
         "  --compact        compact a single MANIFEST.gpsm by merging segments sharing a slot\n"
         "  --grid A:S       emit an epoch-slot aligned .gpt2 when merging into a single file\n"
         "  -o OUT           output .gpt2 (or .gpsm with --compact)\n"},
        {"info", cmd_info,
         INFO_USAGE "\n"
         "\nPrint point count, byte size, geographic bounds, default start view, max pixel counts, and v2/time/manifest metadata.\n"},
        {"verify", cmd_verify,
         VERIFY_USAGE "\n"
         "\nStream-verify sort order, header stats, CRC-32 checksums, pyramid tiles, wavelet time index, and manifests.\n"},
        {"count", cmd_count,
         COUNT_USAGE "\n"
         "\nCount points inside tile Z X Y or bounding box --bbox W,S,E,N, optionally filtered by --t0/--t1.\n"},
        {"render", cmd_render,
         RENDER_USAGE "\n"
         "\nRender tile Z X Y as a 256x256 heat-map PNG to -o OUT.png.\n"},
        {"bench", cmd_bench,
         BENCH_USAGE "\n"
         "\nBenchmark pure tile rendering (p50/p99/max ms) across zooms 0..24.\n"},
        {"serve", cmd_serve,
         SERVE_USAGE "\n"
         "\nServe up to 32 .gpt/.gpt2/.gpsm datasets over HTTP/1.1 with embedded map UI and REST API.\n"
         "Options:\n"
         "  --host IP                  IPv4 address to listen on (default 127.0.0.1)\n"
         "  --port P                   TCP port, or 0 for any free port (default 8080)\n"
         "  --timeout SEC              request timeout in seconds, 1..3600 (default 10)\n"
         "  --cache-mib M              shared decompressed block cache MiB, 0..4096 (default 64)\n"
         "  --access-log               emit one-line JSON access logs on stderr\n"
         "  --cors ORIGIN              send Access-Control-Allow-Origin: ORIGIN and answer OPTIONS preflight\n"
         "  --allow-host HOST          allow extra HTTP Host header hostname (repeatable, up to 16)\n"
         "  --allow-frame-origin ORIG  allow embedding map UI inside an iframe from ORIG\n"
         "  --public-cache             send Cache-Control: public instead of private on versioned (?v=) tiles\n"},
    };
    if (strcmp(argv[1], "help") == 0 || is_help_flag(argv[1])) {
        if (strcmp(argv[1], "help") == 0 && argc == 3) {
            for (size_t i = 0; i < sizeof commands / sizeof commands[0]; i++) {
                if (strcmp(argv[2], commands[i].name) == 0) {
                    fputs(commands[i].help, stdout);
                    return finish_output("help", 0);
                }
            }
        }
        print_usage();
        return finish_output("help", 0);
    }
    if (strcmp(argv[1], "version") == 0 || strcmp(argv[1], "--version") == 0) {
        if (argc == 3 && is_help_flag(argv[2])) {
            fputs("usage: gpstiles version | --version\n\nPrint the gpstiles build version.\n", stdout);
            return finish_output("version", 0);
        }
        if (argc > 2) {
            char bad[65];
            printable_copy(bad, sizeof bad, argv[2]);
            fprintf(stderr, "gpstiles version: unexpected argument '%s' (usage: gpstiles version | --version)\n", bad);
            return 2;
        }
        printf("gpstiles %s\n", GPSTILES_VERSION);
        return finish_output("version", 0);
    }
    for (size_t i = 0; i < sizeof commands / sizeof commands[0]; i++) {
        if (strcmp(argv[1], commands[i].name) == 0) {
            if (argc == 3 && is_help_flag(argv[2])) {
                fputs(commands[i].help, stdout);
                return finish_output(commands[i].name, 0);
            }
            return finish_output(commands[i].name, commands[i].run(argc - 1, argv + 1));
        }
    }
    char name[65];
    printable_copy(name, sizeof name, argv[1]);
    fprintf(stderr, "gpstiles: unknown command '%s' (try 'gpstiles help')\n", name);
    return 2;
}

int main(int argc, char **argv)
{
    int status = run(argc, argv);
    threadctx_end();
    return status;
}
