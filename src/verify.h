/* verify.h: streaming O(1)-RAM integrity verifier for v1 .gpt and v2 .gpt2 files (DESIGN §12.9,
 * step 29). Verifies every CRC-32, canonical FOR-64 encoding, sorted order, exact header stats,
 * lockstep 25-zoom pyramid blobs, zero alignment padding, and Wavelet Matrix chunks/extrema. */
#ifndef VERIFY_H
#define VERIFY_H

#include <stddef.h>
#include <stdint.h>

enum verify_status {
    VERIFY_OK = 0,
    VERIFY_CORRUPT,
    VERIFY_UNFINISHED,
    VERIFY_NOT_REGULAR,
    VERIFY_IO_ERROR,
    VERIFY_NO_MEMORY,
    VERIFY_UNKNOWN /* the file has a section that only a later program knows: it may be all right */
};

struct verify_result {
    enum verify_status status;
    int format;             /* 1 for .gpt, 2 for .gpt2 (0 if unknown) */
    uint64_t count;         /* verified point count */
    uint64_t file_size;     /* verified byte length */
    uint64_t superblocks;   /* v2 FOR-64 superblock count */
    uint64_t pyramid_tiles; /* v2 sparse pyramid tile count */
    int has_time;           /* 1 if v2 Wavelet Matrix time index present */
    uint32_t wm_bits;       /* v2 WM bit width (1..16) */
    uint64_t wm_chunks;     /* total WM 4 KiB chunks verified across all levels */
    uint64_t time_blocks;   /* superblocks with the points once more, in the order of their times; 0: the file has none */
    int has_tracks;         /* and name by name of a category */
    int has_seconds;        /* 1: it knows the points' seconds, not only their time steps */
    uint32_t columns;       /* of values that the points have */
    int legacy_1pct;        /* 1 if v1 view_box matched Step 11 legacy 1% trim (not 5%) */
    uint64_t fp1;           /* v2 128-bit content fingerprint (matches gpt2_header_fingerprint) */
    uint64_t fp2;
    int sys_errno;          /* errno on VERIFY_IO_ERROR */
    char section[32];       /* failing section name on error */
    char message[192];      /* sanitized one-line forensic error detail */
};

/* Verifies a regular file at `path` via pure pread() in O(1) RAM (never calls mmap).
 * Pins one fd and re-checks fstat() + header at completion to detect concurrent mutations. */
enum verify_status tilefile_verify_path(const char *path, struct verify_result *out);

/* Verifies an already-open regular-file descriptor `fd` of expected byte length `file_size`.
 * Does NOT close `fd`. */
enum verify_status tilefile_verify_fd(int fd, uint64_t file_size, struct verify_result *out);

/* Verifies an in-memory buffer `data[0..size)` through the exact same streaming verifier core
 * (used by fuzzers and exhaustive in-process single-bit-flip tests). */
enum verify_status tilefile_verify_buf(const unsigned char *data, size_t size, struct verify_result *out);

#endif /* VERIFY_H */
