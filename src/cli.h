/* cli.h: what all commands share (docs/DESIGN.md, 6): the one list of their options and how they are read, and their messages. A message is one line on stderr,
 * "gpstiles COMMAND: ...", and what comes from outside is shown in it without control characters. */
#ifndef CLI_H
#define CLI_H

#include <stddef.h>
#include <stdint.h>

/* Every option of every command: its name; what its value is (enum option_kind); for a number the least and the most that it can be (0: whatever 64 bits hold)
 * and what it is if the option isn't there; and what is told to someone who writes something else ("": the same as for the option before it). */
#define CLI_OPTIONS(X)                                                                                                                       \
    X(T0, "--t0", SIGNED, 0, 0, 0, "want a whole signed integer (Unix seconds)")                                                             \
    X(T1, "--t1", SIGNED, 0, 0, 0, "")                                                                                                       \
    X(BEFORE, "--before", SIGNED, 0, 0, 0, "")                                                                                               \
    X(SLOT, "--slot", SIGNED, 0, 0, 0, "want a whole signed slot index")                                                                     \
    X(EVERY, "--every", NUMBER, 1, 0, 0, "want a whole number of seconds")                                                                   \
    X(TIME_STEP, "--time-step", NUMBER, 1, UINT32_MAX, 0, "want a whole number of seconds from 1 to 4294967295")                             \
    X(LIMIT, "--limit", NUMBER, 1, UINT32_MAX, 0, "want a whole number from 1 to 4294967295")                                                \
    X(GRID, "--grid", GRID, 1, UINT32_MAX, 0, "want ANCHOR:STEP where ANCHOR is signed Unix seconds and STEP >= 1")                          \
    X(MEM, "--mem", SIZE, 0, 0, 1u << 30, "want a size from 1M to 64G, like 512M or 1G")                                                     \
    X(TMP, "--tmp", NAME, 0, 0, 0, "want a folder")                                                                                          \
    X(OUT, "-o", NAME, 0, 0, 0, "want a file name")                                                                                          \
    X(FILE, "--file", NAME, 0, 0, 0, "want a segment filename")                                                                              \
    X(NAMES, "--names", NAME, 0, 0, 0, "want a file with a name on each line")                                                               \
    X(LON_COL, "--lon-col", COLUMN, 1, 10000, 0, "want a column number (1..10000) or header name")                                           \
    X(LAT_COL, "--lat-col", COLUMN, 1, 10000, 0, "")                                                                                         \
    X(TIME_COL, "--time-col", COLUMN, 1, 10000, 0, "")                                                                                       \
    X(POLYLINE, "--polyline", NUMBER, 1, 10000, 0, "want a column number from 1 to 10000")                                                   \
    X(SKIP, "--skip", NUMBER, 0, 999999999, 0, "want a whole number of header lines")                                                        \
    X(CACHE_MIB, "--cache-mib", NUMBER, 0, BLKCACHE_MAX_MIB, BLKCACHE_DEFAULT_MIB, "want a whole number of MiB from 0 to 4096 (0 disables cache)") \
    X(REPEAT, "--repeat", NUMBER, 1, 1000, 1, "want a whole number from 1 to 1000")                                                          \
    X(ZOOM, "--zoom", NUMBER, 0, GEO_MAX_ZOOM, 0, "want a whole number from 0 to 24")                                                        \
    X(COUNT, "--count", NUMBER, 1, DEMO_MAX_COUNT, DEMO_DEFAULT_COUNT, "want a whole number from 1 to 20000000")                             \
    X(SEED, "--seed", NUMBER, 1, 0, DEMO_DEFAULT_SEED, "want a positive integer seed")                                                       \
    X(HOST, "--host", HOST, 0, 0, 0, "want an IPv4 address such as 127.0.0.1")                                                               \
    X(PORT, "--port", NUMBER, 0, 65535, 8080, "want a port number from 0 to 65535 (0: any free port)")                                       \
    X(TIMEOUT, "--timeout", NUMBER, 1, 3600, SERVER_TIMEOUT_SECONDS, "want the seconds a client has to send its request, 1 to 3600")         \
    X(WORKERS, "--workers", NUMBER, 2, SERVER_MOST_WORKERS, 0, "want a whole number of threads from 2 to 64")                               \
    X(VALUE, "--value", MANY, 0, 0, 0, "")                                                                                                   \
    X(CATEGORY, "--category", MANY, 0, 0, 0, "")                                                                                             \
    X(ALLOW_HOST, "--allow-host", MANY, 0, 0, 0, "")                                                                                         \
    X(BBOX, "--bbox", TEXT, 0, 0, 0, "")                                                                                                     \
    X(POLY, "--poly", TEXT, 0, 0, 0, "")                                                                                                     \
    X(WHERE, "--where", TEXT, 0, 0, 0, "")                                                                                                   \
    X(OF, "--of", TEXT, 0, 0, 0, "")                                                                                                         \
    X(BY, "--by", TEXT, 0, 0, 0, "")                                                                                                         \
    X(ZONE, "--zone", TEXT, 0, 0, 0, "")                                                                                                     \
    X(TRACKS, "--tracks", TEXT, 0, 0, 0, "")                                                                                                 \
    X(RAW, "--raw", TEXT, 0, 0, 0, "")                                                                                                       \
    X(DELIM, "--delim", TEXT, 0, 0, 0, "")                                                                                                   \
    X(FORMAT, "--format", TEXT, 0, 0, 0, "")                                                                                                 \
    X(CORS, "--cors", TEXT, 0, 0, 0, "")                                                                                                     \
    X(FRAME_ORIGIN, "--allow-frame-origin", TEXT, 0, 0, 0, "")                                                                               \
    X(BASEMAP, "--basemap", TEXT, 0, 0, 0, "")                                                                                               \
    X(CREDIT, "--basemap-credit", TEXT, 0, 0, 0, "")                                                                                         \
    X(BY_TIME, "--by-time", FLAG, 0, 0, 0, "")                                                                                               \
    X(BY_TRACK, "--by-track", FLAG, 0, 0, 0, "")                                                                                             \
    X(SECONDS, "--seconds", FLAG, 0, 0, 0, "")                                                                                               \
    X(COMPACT, "--compact", FLAG, 0, 0, 0, "")                                                                                               \
    X(ROLLUP, "--rollup", FLAG, 0, 0, 0, "")                                                                                                 \
    X(GPX, "--gpx", FLAG, 0, 0, 0, "")                                                                                                       \
    X(STRICT, "--strict", FLAG, 0, 0, 0, "")                                                                                                 \
    X(EXPLAIN, "--explain", FLAG, 0, 0, 0, "")                                                                                               \
    X(CSV, "--csv", FLAG, 0, 0, 0, "")                                                                                                       \
    X(DRY_RUN, "--dry-run", FLAG, 0, 0, 0, "")                                                                                               \
    X(NO_SERVE, "--no-serve", FLAG, 0, 0, 0, "")                                                                                             \
    X(ACCESS_LOG, "--access-log", FLAG, 0, 0, 0, "")                                                                                         \
    X(PUBLIC_CACHE, "--public-cache", FLAG, 0, 0, 0, "")

enum option_kind {
    OPTION_FLAG,   /* it has no value */
    OPTION_TEXT,   /* anything */
    OPTION_MANY,   /* the same, and it can be there up to OPTIONS_MANY times (all these options together) */
    OPTION_NAME,   /* anything but nothing */
    OPTION_NUMBER, /* digits */
    OPTION_SIGNED, /* the same, perhaps with a - before them */
    OPTION_COLUMN, /* a number, or a name of up to 128 bytes that isn't one and has no - in front */
    OPTION_GRID,   /* ANCHOR:STEP */
    OPTION_SIZE,   /* 512M */
    OPTION_HOST    /* an IPv4 address */
};

#define X(name, text, kind, least, most, usual, want) OPT_##name,
enum option { CLI_OPTIONS(X) OPTIONS };
#undef X

#define OPT(name) (UINT64_C(1) << OPT_##name) /* for sets of options */
#define OPTIONS_MANY 16u
#define FILES_BEHIND 255 /* as many arguments as there are, and all of them behind the options */

struct options {
    uint64_t given;            /* the set of those that are there */
    char *text[OPTIONS];       /* the value as it was written (of a flag its name), or NULL: it isn't there */
    uint64_t number[OPTIONS];  /* of a number, of --mem in bytes, of --grid the STEP; of a column 0 if it is a name; 0 for an option that the command doesn't know */
    int64_t whole[OPTIONS];    /* of a signed number, and of --grid the ANCHOR */
    int has_time;              /* --t0 and --t1 are there: always both, and T0 is not after T1 */
    unsigned many;
    struct {
        enum option option;
        char *value;
    } each[OPTIONS_MANY];      /* those that can be there more than once, in their order */
    int n;                     /* what is there beside the options, */
    char **args;               /* in its order */
};

#define HAS(o, name) ((o)->text[OPT_##name] != NULL)

/* Reads argv[0..argc), what stands behind the command. It knows the options in `may` and needs those in `must`, and `least` to `most` other arguments. (`args` lie in argv then.)
 * Of an option that is there twice, a command with files behind its options (and `demo`) takes the last one, but not of --raw, --grid, --slot and --allow-frame-origin; all
 * others refuse it. Behind the first argument a - before a digit makes a number of it and not an option. Returns 0, or 2 after telling what is wrong. */
int options_read(struct options *o, uint64_t may, uint64_t must, int least, int most, int argc, char **argv);

/* The command that the messages are about. */
extern const char *cli_command;

/* "gpstiles COMMAND: " and what is said. Returns status. */
int say(int status, const char *format, ...) __attribute__((format(printf, 2, 3)));
/* "bad WHAT 'ARG' (WANT)", or with want NULL how the command is called. Returns 2. */
int bad_argument(const char *what, const char *arg, const char *want);
/* "missing WHAT (usage: ...)". Returns 2. */
int missing(const char *what);
/* "PATH: REASON", with the whole path, so that a file to be deleted by hand is always named in full. Returns 1. */
int file_error(const char *path, const char *reason);

/* What `gpstiles help COMMAND` prints, from src/help.txt; NULL: there is no such command, or no memory. */
char *help_for(const char *command);
/* Copies at most size - 1 bytes of `in`, with a ? for each control character. */
void printable_copy(char *out, size_t size, const char *in);

#endif
