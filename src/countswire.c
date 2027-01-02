/* countswire.c: GPSCNT1 numerical .counts tile codec declared in countswire.h (step 33). */
#include "countswire.h"

#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "geo.h"
#include "gpt2.h"
#include "sys.h"

static inline unsigned compact8(uint32_t c)
{
    c &= 0x5555u;
    c = (c | (c >> 1)) & 0x3333u;
    c = (c | (c >> 2)) & 0x0F0Fu;
    c = (c | (c >> 4)) & 0x00FFu;
    return (unsigned)c;
}

static inline void put_le16(unsigned char *p, uint16_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
}

static inline void put_le32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

static inline void put_le64(unsigned char *p, uint64_t v)
{
    for (unsigned k = 0u; k < 8u; k++)
        p[k] = (unsigned char)(v >> (8u * k));
}

static inline uint16_t load_le16(const unsigned char *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t load_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t load_le64(const unsigned char *p)
{
    uint64_t v = 0u;
    for (unsigned k = 0u; k < 8u; k++)
        v |= (uint64_t)p[k] << (8u * k);
    return v;
}

/* Where cell c stands among the pixels row by row. */
static inline size_t pixel_of(uint32_t c)
{
    return (size_t)compact8(c >> 1) * 256u + (size_t)compact8(c);
}

/* The same for a caller that goes through all cells from 0 on, which a tile has 65,536 of: the 16 of a small square lie in the same order everywhere. *square: where it begins. */
ALWAYS_INLINE size_t next_pixel(uint32_t c, size_t *square)
{
    static const uint16_t within[16] = {0u, 1u, 256u, 257u, 2u, 3u, 258u, 259u, 512u, 513u, 768u, 769u, 514u, 515u, 770u, 771u};
    if (c % 16u == 0u)
        *square = pixel_of(c);
    return *square + within[c % 16u];
}

/* 1 if `n` points can have values that add up to so much. */
static inline int sum_fits(uint64_t sum, uint64_t n)
{
    return sum / COUNTSWIRE_MAX_VALUE + (sum % COUNTSWIRE_MAX_VALUE != 0u) <= n;
}

ALWAYS_INLINE unsigned char *put_token(unsigned char *p, uint64_t token) /* unsigned LEB128 */
{
    for (; token > 127u; token >>= 7)
        *p++ = (unsigned char)(token | 128u);
    *p++ = (unsigned char)token;
    return p;
}

int counts_wire_encode_sums(const uint64_t rowmajor[COUNTSWIRE_PIXELS], const struct countswire_sums *sums, unsigned z, uint32_t x, uint32_t y,
                            int has_time, int64_t t0, int64_t t1, unsigned char **out_buf, size_t *out_len)
{
    if (rowmajor == NULL || out_buf == NULL || out_len == NULL)
        return -1;
    *out_buf = NULL;
    *out_len = 0u;
    if (z > GEO_MAX_ZOOM || (x >> z) != 0u || (y >> z) != 0u)
        return -1;
    if (has_time) {
        if (t0 > t1)
            return -1;
    } else {
        t0 = 0;
        t1 = 0;
    }

    const uint32_t twice = sums != NULL ? 2u : 1u;
    unsigned char *raw = sys_malloc(COUNTSWIRE_MAX_RAW * twice); /* ten bytes for each number; as a rule only its start is touched */
    if (raw == NULL)
        return -2;
    unsigned char *end = raw;
    uint64_t points = 0u, max_cell = 0u;
    uint32_t zrun = 0u;
    size_t square = 0u;

    for (uint32_t c = 0u; c < COUNTSWIRE_PIXELS; c++) {
        uint64_t cnt = rowmajor[next_pixel(c, &square)];
        if (cnt == 0u) {
            zrun++;
            continue;
        }
        if (cnt > COUNTSWIRE_MAX_CELL_VAL || points > UINT64_MAX - cnt) {
            free(raw);
            return -1;
        }
        if (zrun > 0u)
            end = put_token(end, ((uint64_t)zrun << 1) | 1u);
        zrun = 0u;
        end = put_token(end, cnt << 1);
        points += cnt;
        if (cnt > max_cell)
            max_cell = cnt;
    }
    if (zrun > 0u)
        end = put_token(end, ((uint64_t)zrun << 1) | 1u);
    for (uint32_t c = 0u; sums != NULL && c < COUNTSWIRE_PIXELS; c++) {
        const size_t at = next_pixel(c, &square);
        const uint64_t sum = sums->rowmajor[at];
        if (rowmajor[at] == 0u)
            continue;
        if (!sum_fits(sum, rowmajor[at])) {
            free(raw);
            return -1;
        }
        end = put_token(end, sum);
    }
    size_t raw_len = (size_t)(end - raw);

    uint32_t raw_crc = (uint32_t)crc32(0u, raw, (uInt)raw_len);
    uint8_t codec = raw_len > COUNTSWIRE_ZLIB_THRESHOLD ? COUNTSWIRE_CODEC_ZLIB : COUNTSWIRE_CODEC_RAW;
    unsigned char *out = NULL;
    uint32_t body_len = 0u;

    if (codec == COUNTSWIRE_CODEC_RAW) {
        out = sys_malloc(COUNTSWIRE_HEADER_SIZE + raw_len);
        if (out == NULL) {
            free(raw);
            return -2;
        }
        memcpy(out + COUNTSWIRE_HEADER_SIZE, raw, raw_len);
        body_len = (uint32_t)raw_len;
    } else {
        /* Only runs of one byte (Z_RLE), as for the pictures: numbers of points are close to random. Looking for longer repeats takes 3 to
         * 7 times as long, and as a rule the file gets larger (step 46). */
        z_stream zs;
        memset(&zs, 0, sizeof zs);
        if (deflateInit2(&zs, 1, Z_DEFLATED, 15, 8, Z_RLE) != Z_OK) {
            free(raw);
            return -2;
        }
        uLong bound = deflateBound(&zs, (uLong)raw_len);
        out = sys_malloc(COUNTSWIRE_HEADER_SIZE + (size_t)bound);
        int zrc = Z_MEM_ERROR;
        if (out != NULL) {
            zs.next_in = raw;
            zs.avail_in = (uInt)raw_len;
            zs.next_out = out + COUNTSWIRE_HEADER_SIZE;
            zs.avail_out = (uInt)bound;
            zrc = deflate(&zs, Z_FINISH);
        }
        (void)deflateEnd(&zs);
        if (zrc != Z_STREAM_END || zs.total_out > COUNTSWIRE_MAX_BODY * twice) {
            free(out);
            free(raw);
            return -2;
        }
        body_len = (uint32_t)zs.total_out;
        unsigned char *shrunk = sys_realloc(out, COUNTSWIRE_HEADER_SIZE + (size_t)body_len);
        if (shrunk != NULL)
            out = shrunk;
    }
    free(raw);

    memset(out, 0, COUNTSWIRE_HEADER_SIZE);
    memcpy(out, COUNTSWIRE_MAGIC, 8u);
    put_le16(out + 8u, (uint16_t)COUNTSWIRE_HEADER_SIZE);
    out[10] = COUNTSWIRE_CELL_ORDER_MORTON;
    out[11] = codec;
    out[12] = (uint8_t)z;
    out[13] = has_time ? COUNTSWIRE_FLAG_TIME : 0u;
    if (sums != NULL) {
        out[13] |= COUNTSWIRE_FLAG_SUMS;
        out[14] = (unsigned char)sums->decimals;
        put_le64(out + 68u, (uint64_t)sums->base);
    }
    /* out[15] reserved == 0 */
    put_le32(out + 16u, x);
    put_le32(out + 20u, y);
    put_le64(out + 24u, (uint64_t)t0);
    put_le64(out + 32u, (uint64_t)t1);
    put_le64(out + 40u, points);
    put_le64(out + 48u, max_cell);
    put_le32(out + 56u, (uint32_t)raw_len);
    put_le32(out + 60u, raw_crc);
    put_le32(out + 64u, body_len);
    uint32_t hcrc = (uint32_t)crc32(0u, out, 76u);
    put_le32(out + 76u, hcrc);

    *out_buf = out;
    *out_len = COUNTSWIRE_HEADER_SIZE + (size_t)body_len;
    return 0;
}

int counts_wire_decode_sums(const unsigned char *buf, size_t len, struct countswire_header *hdr_out, uint64_t rowmajor_out[COUNTSWIRE_PIXELS],
                            uint64_t sums_out[COUNTSWIRE_PIXELS])
{
    if (buf == NULL || len < COUNTSWIRE_HEADER_SIZE)
        return -1;
    if (memcmp(buf, COUNTSWIRE_MAGIC, 8u) != 0)
        return -1;
    if (load_le16(buf + 8u) != COUNTSWIRE_HEADER_SIZE)
        return -1;
    uint32_t stored_hcrc = load_le32(buf + 76u);
    if (stored_hcrc != (uint32_t)crc32(0u, buf, 76u))
        return -1;

    uint8_t cell_order = buf[10];
    uint8_t codec = buf[11];
    uint8_t z = buf[12];
    uint8_t flags = buf[13];
    if (cell_order != COUNTSWIRE_CELL_ORDER_MORTON || codec > COUNTSWIRE_CODEC_ZLIB || z > GEO_MAX_ZOOM ||
        (flags & ~(COUNTSWIRE_FLAG_TIME | COUNTSWIRE_FLAG_SUMS)) != 0u)
        return -1;
    const uint32_t twice = (flags & COUNTSWIRE_FLAG_SUMS) != 0u ? 2u : 1u;
    const int64_t base = (int64_t)load_le64(buf + 68u);
    if (buf[14] > 9u || base < -COUNTSWIRE_MAX_BASE || base > COUNTSWIRE_MAX_BASE || (twice == 1u && (buf[14] != 0u || base != 0)) || buf[15] != 0u)
        return -1;

    uint32_t x = load_le32(buf + 16u);
    uint32_t y = load_le32(buf + 20u);
    if ((x >> z) != 0u || (y >> z) != 0u)
        return -1;

    int64_t t0 = (int64_t)load_le64(buf + 24u);
    int64_t t1 = (int64_t)load_le64(buf + 32u);
    if ((flags & COUNTSWIRE_FLAG_TIME) == 0u) {
        if (t0 != 0 || t1 != 0)
            return -1;
    } else if (t0 > t1) {
        return -1;
    }

    uint64_t points = load_le64(buf + 40u);
    uint64_t max_cell = load_le64(buf + 48u);
    uint32_t raw_len = load_le32(buf + 56u);
    uint32_t raw_crc = load_le32(buf + 60u);
    uint32_t body_len = load_le32(buf + 64u);

    if (len != COUNTSWIRE_HEADER_SIZE + (size_t)body_len)
        return -1;
    if (raw_len < COUNTSWIRE_MIN_RAW || raw_len > COUNTSWIRE_MAX_RAW * twice)
        return -1;
    uint8_t want_codec = raw_len > COUNTSWIRE_ZLIB_THRESHOLD ? COUNTSWIRE_CODEC_ZLIB : COUNTSWIRE_CODEC_RAW;
    if (codec != want_codec)
        return -1;

    const unsigned char *raw = NULL;
    unsigned char *inflated = NULL;
    if (codec == COUNTSWIRE_CODEC_RAW) {
        if (body_len != raw_len)
            return -1;
        raw = buf + COUNTSWIRE_HEADER_SIZE;
    } else {
        if (body_len == 0u || body_len > COUNTSWIRE_MAX_BODY * twice)
            return -1;
        inflated = sys_malloc((size_t)raw_len + 1u);
        if (inflated == NULL)
            return -2;
        z_stream zs;
        memset(&zs, 0, sizeof zs);
        if (inflateInit(&zs) != Z_OK) {
            free(inflated);
            return -2;
        }
        zs.next_in = (Bytef *)(uintptr_t)(buf + COUNTSWIRE_HEADER_SIZE);
        zs.avail_in = (uInt)body_len;
        zs.next_out = inflated;
        zs.avail_out = (uInt)raw_len + 1u;
        int zrc = inflate(&zs, Z_FINISH);
        uLong total_out = zs.total_out;
        uInt rem_in = zs.avail_in;
        inflateEnd(&zs);
        if (zrc != Z_STREAM_END || total_out != (uLong)raw_len || rem_in != 0u) {
            free(inflated);
            return zrc == Z_MEM_ERROR ? -2 : -1;
        }
        raw = inflated;
    }

    if ((uint32_t)crc32(0u, raw, (uInt)raw_len) != raw_crc) {
        free(inflated);
        return -1;
    }

    if (rowmajor_out != NULL)
        memset(rowmajor_out, 0, COUNTSWIRE_PIXELS * sizeof *rowmajor_out);
    if (sums_out != NULL)
        memset(sums_out, 0, COUNTSWIRE_PIXELS * sizeof *sums_out);

    const unsigned char *p = raw;
    const unsigned char *end = raw + raw_len;
    uint32_t cell = 0u;
    uint64_t sum = 0u, max_c = 0u;
    int prev_zrun = 0;

    while (p < end && (twice == 1u || cell < COUNTSWIRE_PIXELS)) {
        uint64_t tok = 0u;
        if (gpt2_decode_leb128(&p, end, &tok) != 0 || tok == 0u) {
            free(inflated);
            return -1;
        }
        if ((tok & 1u) != 0u) {
            uint64_t zrun = tok >> 1;
            if (zrun == 0u || prev_zrun || zrun > (uint64_t)(COUNTSWIRE_PIXELS - cell)) {
                free(inflated);
                return -1;
            }
            cell += (uint32_t)zrun;
            prev_zrun = 1;
        } else {
            uint64_t cnt = tok >> 1;
            if (cnt == 0u || cell >= COUNTSWIRE_PIXELS || sum > UINT64_MAX - cnt) {
                free(inflated);
                return -1;
            }
            if (rowmajor_out != NULL)
                rowmajor_out[pixel_of(cell)] = cnt;
            sum += cnt;
            if (cnt > max_c)
                max_c = cnt;
            cell++;
            prev_zrun = 0;
        }
    }
    /* The sums, one for each cell that isn't empty: the counts are read once more. */
    const unsigned char *counts = raw, *const sums = p;
    int right = cell == COUNTSWIRE_PIXELS && sum == points && max_c == max_cell;
    for (cell = 0u; right && twice == 2u && counts < sums;) {
        uint64_t tok = 0u, v = 0u;
        (void)gpt2_decode_leb128(&counts, sums, &tok);
        if ((tok & 1u) != 0u) {
            cell += (uint32_t)(tok >> 1);
            continue;
        }
        right = gpt2_decode_leb128(&p, end, &v) == 0 && sum_fits(v, tok >> 1);
        if (right && sums_out != NULL)
            sums_out[pixel_of(cell)] = v;
        cell++;
    }
    right = right && p == end;
    free(inflated);
    if (!right)
        return -1;

    if (hdr_out != NULL) {
        *hdr_out = (struct countswire_header){
            .cell_order = cell_order,
            .codec = codec,
            .z = z,
            .flags = flags,
            .x = x,
            .y = y,
            .t0 = t0,
            .t1 = t1,
            .points = points,
            .max_cell = max_cell,
            .raw_len = raw_len,
            .raw_crc32 = raw_crc,
            .body_len = body_len,
            .base = base,
            .decimals = buf[14],
        };
    }
    return 0;
}
