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
#define COUNTSWIRE_MIN_RAW 3u
#define COUNTSWIRE_MAX_RAW 655360u
#define COUNTSWIRE_MAX_BODY 1048576u /* fixed 1 MiB wire cap independent of zlib implementation */
#define COUNTSWIRE_PIXELS 65536u
#define COUNTSWIRE_MAX_CELL_VAL (UINT64_MAX >> 1)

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
};

/* Encodes row-major `counts[256*256]` into a newly allocated GPSCNT1 buffer (*out_buf, *out_len).
 * When has_time == 0, t0 and t1 are written as 0. Returns 0 on success, -1 on invalid arguments or
 * cell/sum overflow, or -2 on out-of-memory / zlib error. Caller frees *out_buf. */
int counts_wire_encode(const uint64_t rowmajor[COUNTSWIRE_PIXELS], unsigned z, uint32_t x, uint32_t y, int has_time,
                       int64_t t0, int64_t t1, unsigned char **out_buf, size_t *out_len);

/* Strict fail-closed GPSCNT1 decoder. Validates header magic/size/reserved/flags/CRC-32, geometry,
 * time domain, deterministic codec rule, zlib stream completeness & exact length, raw CRC-32,
 * canonical LEB128/RLE tokens, 65,536-cell coverage, exact sum == points, and max == max_cell.
 * Writes header metadata to *hdr_out (if non-NULL) and row-major counts to rowmajor_out (if non-NULL).
 * Returns 0 on success, -1 on invalid/corrupt wire bytes, or -2 on OOM. */
int counts_wire_decode(const unsigned char *buf, size_t len, struct countswire_header *hdr_out,
                       uint64_t rowmajor_out[COUNTSWIRE_PIXELS]);

#endif /* COUNTSWIRE_H */
