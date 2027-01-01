/* countswire.h: GPSCNT1 frozen numerical .counts tile wire encoder & strict fail-closed decoder
 * (docs/FORMAT.md §5, step 33). Encodes 256x256 pixel count grids in 16-bit Morton cell order
 * reusing gpt2's canonical LEB128/RLE token stream + deterministic zlib compression (raw_len > 64).
 * counts_wire_decode() is dead-stripped from the server binary via --gc-sections (0 B overhead). */
#ifndef COUNTSWIRE_H
#define COUNTSWIRE_H

#include <stddef.h>
#include <stdint.h>

#define COUNTSWIRE_MAGIC "GPSCNT1" /* 8 bytes with NUL */
#define COUNTSWIRE_HEADER_SIZE 80u
#define COUNTSWIRE_CELL_ORDER_MORTON 1u
#define COUNTSWIRE_CODEC_RAW 0u
#define COUNTSWIRE_CODEC_ZLIB 1u
#define COUNTSWIRE_ZLIB_THRESHOLD 64u
#define COUNTSWIRE_FLAG_TIME 1u
#define COUNTSWIRE_FLAG_SUMS 2u /* behind the counts, what the points' values add up to: then twice as many bytes are allowed */
#define COUNTSWIRE_MIN_RAW 3u
#define COUNTSWIRE_MAX_RAW 655360u
#define COUNTSWIRE_MAX_BODY 1048576u /* fixed 1 MiB wire cap independent of zlib implementation */
#define COUNTSWIRE_PIXELS 65536u
#define COUNTSWIRE_MAX_CELL_VAL (UINT64_MAX >> 1)
#define COUNTSWIRE_MAX_VALUE 4294967294u /* a value is at most so much larger than the base, */
#define COUNTSWIRE_MAX_BASE (INT64_C(1) << 62) /* which lies between this and its negative */

/* What the values of each pixel's points add up to. All counted points have a value; it is (base + something from 0 to COUNTSWIRE_MAX_VALUE) / 10^decimals, and the sums are about
 * that something. */
struct countswire_sums {
    const uint64_t *rowmajor; /* [COUNTSWIRE_PIXELS]; where a pixel has no points it doesn't matter */
    int64_t base;
    uint32_t decimals;
};

struct countswire_header {
    uint8_t cell_order;
    uint8_t codec;
    uint8_t z;
    uint8_t flags;
    uint32_t x;
    uint32_t y;
    int64_t t0;
    int64_t t1;
    uint64_t points;
    uint64_t max_cell;
    uint32_t raw_len;
    uint32_t raw_crc32;
    uint32_t body_len;
    int64_t base; /* with COUNTSWIRE_FLAG_SUMS */
    uint8_t decimals;
};

/* Encodes row-major `counts[256*256]`, and `sums` if it isn't NULL, into a newly allocated GPSCNT1 buffer (*out_buf, *out_len).
 * When has_time == 0, t0 and t1 are written as 0. Returns 0 on success, -1 on invalid arguments or
 * cell/sum overflow, or -2 on out-of-memory / zlib error. Caller frees *out_buf. */
int counts_wire_encode_sums(const uint64_t rowmajor[COUNTSWIRE_PIXELS], const struct countswire_sums *sums, unsigned z, uint32_t x, uint32_t y,
                            int has_time, int64_t t0, int64_t t1, unsigned char **out_buf, size_t *out_len);
static inline int counts_wire_encode(const uint64_t rowmajor[COUNTSWIRE_PIXELS], unsigned z, uint32_t x, uint32_t y, int has_time,
                                     int64_t t0, int64_t t1, unsigned char **out_buf, size_t *out_len)
{
    return counts_wire_encode_sums(rowmajor, NULL, z, x, y, has_time, t0, t1, out_buf, out_len);
}

/* Strict fail-closed GPSCNT1 decoder. Validates header magic/size/reserved/flags/CRC-32, geometry,
 * time domain, deterministic codec rule, zlib stream completeness & exact length, raw CRC-32,
 * canonical LEB128/RLE tokens, 65,536-cell coverage, exact sum == points, and max == max_cell.
 * Writes header metadata to *hdr_out (if non-NULL), row-major counts to rowmajor_out and, of a file with sums, these to sums_out (each if non-NULL).
 * Returns 0 on success, -1 on invalid/corrupt wire bytes, or -2 on OOM. */
int counts_wire_decode_sums(const unsigned char *buf, size_t len, struct countswire_header *hdr_out, uint64_t rowmajor_out[COUNTSWIRE_PIXELS],
                            uint64_t sums_out[COUNTSWIRE_PIXELS]);
static inline int counts_wire_decode(const unsigned char *buf, size_t len, struct countswire_header *hdr_out, uint64_t rowmajor_out[COUNTSWIRE_PIXELS])
{
    return counts_wire_decode_sums(buf, len, hdr_out, rowmajor_out, NULL);
}

#endif /* COUNTSWIRE_H */
