/* fuzz_counts.c: libFuzzer target 6 — strict GPSCNT1 .counts wire decoder on exact-sized ASan
 * buffers + canonical round-trip re-encode parity + CRC-repairing custom mutator (step 33).
 * catches: GPSCNT1 buffer over-reads, zlib zip-bomb / trailing-garbage acceptance, non-canonical
 * LEB128/RLE acceptance, uint64 sum overflow, or encode/decode Morton grid drift. */
#include "fuzz_targets.h"

#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "countswire.h"

static uint64_t g_counts_ok_hits = 0u;

uint64_t fuzz_counts_ok_hits(void)
{
    return g_counts_ok_hits;
}

static void fuzz_abort(void)
{
    abort();
}

int fuzz_counts_one(const uint8_t *data, size_t size)
{
    unsigned char *exact = malloc(size > 0u ? size : 1u);
    uint64_t *grid = malloc(COUNTSWIRE_PIXELS * 2u * sizeof *grid); /* the counts, then the sums */
    if (exact == NULL || grid == NULL) {
        free(exact);
        free(grid);
        return 0;
    }
    if (size > 0u)
        memcpy(exact, data, size);

    struct countswire_header hdr;
    memset(&hdr, 0, sizeof hdr);
    int rc = counts_wire_decode_sums(exact, size, &hdr, grid, grid + COUNTSWIRE_PIXELS);
    if (rc == 0) {
        g_counts_ok_hits++;
        const struct countswire_sums sums = {grid + COUNTSWIRE_PIXELS, hdr.base, hdr.decimals};
        unsigned char *re = NULL;
        size_t re_len = 0u;
        if (counts_wire_encode_sums(grid, (hdr.flags & COUNTSWIRE_FLAG_SUMS) != 0u ? &sums : NULL, hdr.z, hdr.x, hdr.y, (hdr.flags & COUNTSWIRE_FLAG_TIME) != 0u, hdr.t0, hdr.t1,
                                    &re, &re_len) != 0)
            fuzz_abort();
        if (hdr.codec == COUNTSWIRE_CODEC_RAW) {
            if (re_len != size || memcmp(re, exact, size) != 0)
                fuzz_abort();
        } else {
            uint64_t *grid2 = malloc(COUNTSWIRE_PIXELS * 2u * sizeof *grid2);
            if (grid2 != NULL) {
                struct countswire_header hdr2;
                if (counts_wire_decode_sums(re, re_len, &hdr2, grid2, grid2 + COUNTSWIRE_PIXELS) != 0 || hdr2.raw_len != hdr.raw_len ||
                    hdr2.raw_crc32 != hdr.raw_crc32 || hdr2.points != hdr.points || hdr2.max_cell != hdr.max_cell ||
                    hdr2.flags != hdr.flags || hdr2.base != hdr.base || hdr2.decimals != hdr.decimals ||
                    memcmp(grid, grid2, COUNTSWIRE_PIXELS * 2u * sizeof *grid) != 0)
                    fuzz_abort();
                free(grid2);
            }
        }
        free(re);
    }

    free(grid);
    free(exact);
    return 0;
}

#ifdef GPSTILES_LIBFUZZER
extern size_t LLVMFuzzerMutate(uint8_t *Data, size_t Size, size_t MaxSize);

static uint32_t load_le32_f(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_le32_f(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

size_t LLVMFuzzerCustomMutator(uint8_t *Data, size_t Size, size_t MaxSize, unsigned int Seed)
{
    /* 1. For valid-header codec=1 (zlib) inputs, 33% of mutations inflate the token stream,
     *    mutate the raw tokens directly, recompress, and repair raw_len/raw_crc32/body_len/hcrc
     *    so libFuzzer exercises canonical token/cell/sum/max checks behind zlib inflate! */
    if ((Seed % 3u) == 0u && Size > COUNTSWIRE_HEADER_SIZE && MaxSize > COUNTSWIRE_HEADER_SIZE &&
        memcmp(Data, COUNTSWIRE_MAGIC, 8u) == 0 && Data[11] == COUNTSWIRE_CODEC_ZLIB) {
        uint32_t raw_len = load_le32_f(Data + 56u);
        uint32_t body_len = load_le32_f(Data + 64u);
        if (raw_len >= COUNTSWIRE_MIN_RAW && raw_len <= COUNTSWIRE_MAX_RAW * 2u &&
            (size_t)body_len == Size - COUNTSWIRE_HEADER_SIZE) {
            size_t rcap = raw_len + 64u;
            uint8_t *raw = malloc(rcap);
            if (raw != NULL) {
                uLongf out_l = (uLongf)raw_len;
                if (uncompress(raw, &out_l, Data + COUNTSWIRE_HEADER_SIZE, (uLong)body_len) == Z_OK &&
                    out_l == (uLongf)raw_len) {
                    size_t mlen = LLVMFuzzerMutate(raw, (size_t)out_l, rcap);
                    if (mlen >= COUNTSWIRE_MIN_RAW) {
                        uint8_t codec = mlen > COUNTSWIRE_ZLIB_THRESHOLD ? COUNTSWIRE_CODEC_ZLIB : COUNTSWIRE_CODEC_RAW;
                        uint32_t rcrc = (uint32_t)crc32(0u, raw, (uInt)mlen);
                        if (codec == COUNTSWIRE_CODEC_RAW && COUNTSWIRE_HEADER_SIZE + mlen <= MaxSize) {
                            Data[11] = codec;
                            put_le32_f(Data + 56u, (uint32_t)mlen);
                            put_le32_f(Data + 60u, rcrc);
                            put_le32_f(Data + 64u, (uint32_t)mlen);
                            memcpy(Data + COUNTSWIRE_HEADER_SIZE, raw, mlen);
                            put_le32_f(Data + 76u, (uint32_t)crc32(0u, Data, 76u));
                            free(raw);
                            return COUNTSWIRE_HEADER_SIZE + mlen;
                        } else if (codec == COUNTSWIRE_CODEC_ZLIB) {
                            uLongf clen = (uLongf)(MaxSize - COUNTSWIRE_HEADER_SIZE);
                            if (compress2(Data + COUNTSWIRE_HEADER_SIZE, &clen, raw, (uLong)mlen, 6) == Z_OK &&
                                clen > 0u) {
                                Data[11] = codec;
                                put_le32_f(Data + 56u, (uint32_t)mlen);
                                put_le32_f(Data + 60u, rcrc);
                                put_le32_f(Data + 64u, (uint32_t)clen);
                                put_le32_f(Data + 76u, (uint32_t)crc32(0u, Data, 76u));
                                free(raw);
                                return COUNTSWIRE_HEADER_SIZE + (size_t)clen;
                            }
                        }
                    }
                }
                free(raw);
            }
        }
    }

    size_t nsz = LLVMFuzzerMutate(Data, Size, MaxSize);
    /* 2. 50% of byte-level mutations repair body_len, raw_crc32 (codec=0), and header_crc32. */
    if ((Seed & 1u) != 0u && nsz >= COUNTSWIRE_HEADER_SIZE && memcmp(Data, COUNTSWIRE_MAGIC, 8u) == 0) {
        uint32_t blen = (uint32_t)(nsz - COUNTSWIRE_HEADER_SIZE);
        put_le32_f(Data + 64u, blen);
        if (Data[11] == COUNTSWIRE_CODEC_RAW && blen > 0u) {
            put_le32_f(Data + 56u, blen);
            uint32_t rcrc = (uint32_t)crc32(0u, Data + COUNTSWIRE_HEADER_SIZE, (uInt)blen);
            put_le32_f(Data + 60u, rcrc);
        }
        uint32_t hcrc = (uint32_t)crc32(0u, Data, 76u);
        put_le32_f(Data + 76u, hcrc);
    }
    return nsz;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    return fuzz_counts_one(data, size);
}
#endif
