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

static int raw_append_token(unsigned char **buf, size_t *len, size_t *cap, uint64_t token)
{
    unsigned char tmp[10];
    size_t n = gpt2_encode_leb128(token, tmp);
    if (*len + n > *cap) {
        size_t ncap = *cap == 0u ? 4096u : *cap * 2u;
        if (ncap < *len + n)
            ncap = *len + n;
        if (ncap > COUNTSWIRE_MAX_RAW)
            ncap = COUNTSWIRE_MAX_RAW;
        unsigned char *nb = sys_realloc(*buf, ncap);
        if (nb == NULL)
            return -2;
        *buf = nb;
        *cap = ncap;
    }
    memcpy(*buf + *len, tmp, n);
    *len += n;
    return 0;
}

int counts_wire_encode(const uint64_t rowmajor[COUNTSWIRE_PIXELS], unsigned z, uint32_t x, uint32_t y, int has_time,
                       int64_t t0, int64_t t1, unsigned char **out_buf, size_t *out_len)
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

    unsigned char *raw = NULL;
    size_t raw_len = 0u, raw_cap = 0u;
    uint64_t points = 0u, max_cell = 0u;
    uint32_t zrun = 0u;

    for (uint32_t c = 0u; c < COUNTSWIRE_PIXELS; c++) {
        unsigned px = compact8(c);
        unsigned py = compact8(c >> 1);
        uint64_t cnt = rowmajor[(size_t)py * 256u + (size_t)px];
        if (cnt == 0u) {
            zrun++;
            continue;
        }
        if (cnt > COUNTSWIRE_MAX_CELL_VAL || points > UINT64_MAX - cnt) {
            free(raw);
            return -1;
        }
        if (zrun > 0u) {
            if (raw_append_token(&raw, &raw_len, &raw_cap, ((uint64_t)zrun << 1) | 1u) != 0) {
                free(raw);
                return -2;
            }
            zrun = 0u;
        }
        if (raw_append_token(&raw, &raw_len, &raw_cap, cnt << 1) != 0) {
            free(raw);
            return -2;
        }
        points += cnt;
        if (cnt > max_cell)
            max_cell = cnt;
    }
    if (zrun > 0u) {
        if (raw_append_token(&raw, &raw_len, &raw_cap, ((uint64_t)zrun << 1) | 1u) != 0) {
            free(raw);
            return -2;
        }
    }
    if (raw_len < COUNTSWIRE_MIN_RAW || raw_len > COUNTSWIRE_MAX_RAW) {
        free(raw);
        return -1;
    }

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
        uLongf cbound = compressBound((uLong)raw_len);
        out = sys_malloc(COUNTSWIRE_HEADER_SIZE + (size_t)cbound);
        if (out == NULL) {
            free(raw);
            return -2;
        }
        uLongf clen = cbound;
        int zrc = compress2(out + COUNTSWIRE_HEADER_SIZE, &clen, raw, (uLong)raw_len, 6);
        if (zrc != Z_OK || clen == 0u || clen > COUNTSWIRE_MAX_BODY) {
            free(out);
            free(raw);
            return -2;
        }
        body_len = (uint32_t)clen;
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
    /* out[14..15] reserved == 0 */
    put_le32(out + 16u, x);
    put_le32(out + 20u, y);
    put_le64(out + 24u, (uint64_t)t0);
    put_le64(out + 32u, (uint64_t)t1);
    put_le64(out + 40u, points);
    put_le64(out + 48u, max_cell);
    put_le32(out + 56u, (uint32_t)raw_len);
    put_le32(out + 60u, raw_crc);
    put_le32(out + 64u, body_len);
    /* out[68..75] reserved == 0 */
    uint32_t hcrc = (uint32_t)crc32(0u, out, 76u);
    put_le32(out + 76u, hcrc);

    *out_buf = out;
    *out_len = COUNTSWIRE_HEADER_SIZE + (size_t)body_len;
    return 0;
}

static int decode_leb128_canon(const unsigned char **pp, const unsigned char *end, uint64_t *out)
{
    const unsigned char *p = *pp;
    if (p >= end)
        return -1;
    unsigned char b0 = *p++;
    if ((b0 & 0x80u) == 0u) {
        *pp = p;
        *out = b0;
        return 0;
    }
    uint64_t v = (uint64_t)(b0 & 0x7Fu);
    unsigned shift = 7u;
    size_t bytes = 1u;
    for (;;) {
        if (p >= end || bytes >= 10u)
            return -1;
        unsigned char b = *p++;
        bytes++;
        if (bytes == 10u && b > 1u)
            return -1;
        if (b == 0u)
            return -1; /* non-canonical trailing 0x00 continuation byte */
        v |= (uint64_t)(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0u) {
            *pp = p;
            *out = v;
            return 0;
        }
        shift += 7u;
    }
}

int counts_wire_decode(const unsigned char *buf, size_t len, struct countswire_header *hdr_out,
                       uint64_t rowmajor_out[COUNTSWIRE_PIXELS])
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
        (flags & ~COUNTSWIRE_FLAG_TIME) != 0u)
        return -1;
    if (buf[14] != 0u || buf[15] != 0u)
        return -1;
    for (size_t i = 68u; i < 76u; i++) {
        if (buf[i] != 0u)
            return -1;
    }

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
    if (raw_len < COUNTSWIRE_MIN_RAW || raw_len > COUNTSWIRE_MAX_RAW)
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
        if (body_len == 0u || body_len > COUNTSWIRE_MAX_BODY)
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

    const unsigned char *p = raw;
    const unsigned char *end = raw + raw_len;
    uint32_t cell = 0u;
    uint64_t sum = 0u, max_c = 0u;
    int prev_zrun = 0;

    while (p < end) {
        uint64_t tok = 0u;
        if (decode_leb128_canon(&p, end, &tok) != 0 || tok == 0u) {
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
            if (rowmajor_out != NULL) {
                unsigned px = compact8(cell);
                unsigned py = compact8(cell >> 1);
                rowmajor_out[(size_t)py * 256u + (size_t)px] = cnt;
            }
            sum += cnt;
            if (cnt > max_c)
                max_c = cnt;
            cell++;
            prev_zrun = 0;
        }
    }
    free(inflated);

    if (cell != COUNTSWIRE_PIXELS || sum != points || max_c != max_cell)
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
        };
    }
    return 0;
}
