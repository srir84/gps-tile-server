/* for64.h: superblocked Frame-of-Reference 64-key codec (DESIGN §9.3). Encodes up to 4,096
 * sorted uint64 codes into a self-contained canonical little-endian superblock (up to 64 sub-blocks
 * of 64 keys each), and strictly validates + decodes it with zero out-of-bounds reads. */
#ifndef FOR64_H
#define FOR64_H

#include <stddef.h>
#include <stdint.h>

#define FOR64_BLOCK 64u            /* keys per FOR sub-block */
#define FOR64_SUPER 4096u          /* keys per superblock (64 sub-blocks) */
#define FOR64_MAX_SUPER_BYTES 32960u /* 2*64 rel_offs + 64*(9 + 63*8) worst-case superblock bytes */

/* Minimum and maximum canonical superblock byte lengths for `n` keys (1 <= n <= FOR64_SUPER).
 * Returns 0 if n == 0 or n > FOR64_SUPER. */
size_t for64_min_bytes(size_t n);
size_t for64_max_bytes(size_t n);

/* Encodes `n` (1 <= n <= FOR64_SUPER) nondecreasing keys into dst[0..dst_cap). Writes the encoded
 * byte length to *out_len. Returns 0 on success, or -1 if arguments are invalid, keys are not
 * nondecreasing, or dst_cap is too small. */
int for64_encode_super(const uint64_t *keys, size_t n, unsigned char *dst, size_t dst_cap, size_t *out_len);

/* Strictly validates and decodes a canonical superblock src[0..len) of `n` (1 <= n <= FOR64_SUPER)
 * keys into out[0..n). Reads no byte outside src[0..len). Checks exact relative offsets, bit widths
 * (minimal canonical width in 0..64), zero trailing padding bits, no base+delta overflow,
 * nondecreasing order across and within sub-blocks, and exact consumption of `len`. Returns 0 or -1. */
int for64_decode_super(const unsigned char *src, size_t len, size_t n, uint64_t *out);

/* Runs the exact same strict canonical validation as for64_decode_super without requiring a 32 KiB
 * decoded output buffer. Sets *first_out = keys[0] and *last_out = keys[n-1] (when non-NULL). */
int for64_validate_super(const unsigned char *src, size_t len, size_t n, uint64_t *first_out, uint64_t *last_out);

/* Decodes a single 64-key sub-block `sub_idx` (0 <= sub_idx < ceil(n/64)) from an already-validated
 * canonical superblock src[0..len) into out[0..*m_out) (with 1 <= *m_out <= FOR64_BLOCK). Defensively
 * bounds-checks all offsets and bit widths against `len`. Returns 0 or -1. */
int for64_decode_subblock(const unsigned char *src, size_t len, size_t n, size_t sub_idx,
                          uint64_t out[FOR64_BLOCK], size_t *m_out);

/* The first key of sub-block `sub_idx` of an already-validated superblock: nothing is unpacked and nothing checked. */
uint64_t for64_subblock_base(const unsigned char *src, size_t sub_idx);

/* Partial-decode lower_bound inside an already-validated canonical superblock src[0..len) of `n`
 * keys over [lo, hi) (0 <= lo <= hi <= n): binary-searches the <= 64 sub-block bases in-place and
 * decodes at most ONE 64-key sub-block. Writes first index in [lo, hi) with key >= value (or `hi`)
 * to *idx_out and adds key comparisons to *probes_out (when non-NULL). Returns 0 or -1. */
int for64_lower_bound(const unsigned char *src, size_t len, size_t n, size_t lo, size_t hi,
                      uint64_t value, size_t *idx_out, uint64_t *probes_out);

#endif
