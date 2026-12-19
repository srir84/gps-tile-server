/* render.c: tile drawing declared in render.h (DESIGN §5.5). */
#include "render.h"
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#include "geo.h"
#include "gpt2.h"
#include "sys.h"

/* Magenta → pink → red → orange → pale yellow, evenly spaced from t = 0 to t = 1 (the bright half of the
 * "magma" scale: even a single point stays visible on a dark base map). */
static const unsigned char STOPS[5][3] = {
    {0x8c, 0x29, 0x81}, {0xb7, 0x37, 0x79}, {0xde, 0x49, 0x68}, {0xfe, 0x9f, 0x6d}, {0xfc, 0xfd, 0xbf},
};

/* A cell with more points than this per pixel is cut into quarters; a sparser one is walked point by point. */
#define SPLIT_POINTS_PER_PIXEL 4

/* Counts the points [first, end) of one square cell of the tile into counts: `depth` levels below the tile (its side
 * 256 >> depth pixels), (px, py) its top-left pixel, `start` its first code (its points' codes are the 4^(32 - zoom -
 * depth) codes from start on). A one-pixel cell's count is its slice's length. A dense cell is cut into its 4
 * quarters, 4 consecutive slices in Z order ((0,0), (1,0), (0,1), (1,1)) found by binary search, so the time grows
 * with the pixels, not the points. A sparse cell is walked point by point. */
static void count_cell(const struct tilefile *tf, unsigned zoom, uint64_t first, uint64_t end, unsigned depth,
                       unsigned px, unsigned py, uint64_t start, uint64_t counts[RENDER_PIXELS])
{
    uint64_t n = end - first;
    unsigned side = RENDER_SIDE >> depth;
    if (n == 0)
        return;
    if (side == 1) {
        counts[py << 8 | px] += n; /* 64-bit: billions of points fit */
        return;
    }
    if (n <= (uint64_t)side * side * SPLIT_POINTS_PER_PIXEL) {
        unsigned shift = 24 - zoom; /* a pixel is 2^(32 - zoom - 8) world units wide */
        for (uint64_t i = first; i < end; i++) {
            uint32_t wx, wy;
            geo_split(tilefile_code(tf, i), &wx, &wy);
            counts[((wy >> shift) & 0xFF) << 8 | ((wx >> shift) & 0xFF)]++;
        }
        return;
    }
    uint64_t quarter = 1ull << (2 * (31 - zoom - depth)); /* side > 1, so zoom + depth ≤ 31 */
    uint64_t cut[5] = {first, 0, 0, 0, end};
    for (unsigned k = 1; k < 4; k++)
        cut[k] = tilefile_lower_bound(tf, cut[k - 1], end, start + k * quarter);
    unsigned half = side / 2;
    for (unsigned k = 0; k < 4; k++)
        count_cell(tf, zoom, cut[k], cut[k + 1], depth + 1, px + (k & 1) * half, py + (k >> 1) * half,
                   start + k * quarter, counts);
}

int render_count_checked(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y,
                         uint64_t counts[RENDER_PIXELS], uint64_t *points_out)
{
    if (tf == NULL || counts == NULL || points_out == NULL || zoom > GEO_MAX_ZOOM ||
        (uint64_t)x >> zoom != 0 || (uint64_t)y >> zoom != 0)
        return RENDER_BAD_TILE;
    if (tf->format == TILEFILE_FORMAT_V2) {
        struct gpt2_cursor *cur = gpt2_cursor_acquire(tf->v2);
        if (cur == NULL)
            return RENDER_NO_MEMORY;
        int rc = gpt2_tile_counts(cur, zoom, x, y, counts, points_out);
        enum gpt2_err_code err = gpt2_cursor_error(cur)->code;
        gpt2_cursor_release(cur);
        if (rc != 0)
            return err == GPT2_E_NOMEM ? RENDER_NO_MEMORY
                   : err == GPT2_E_ARG ? RENDER_BAD_TILE
                   : err == GPT2_E_IO  ? RENDER_IO_ERROR
                                       : RENDER_DATA_ERROR;
        return RENDER_OK;
    }
    memset(counts, 0, RENDER_PIXELS * sizeof counts[0]);
    uint64_t first, end;
    tilefile_tile(tf, zoom, x, y, &first, &end);
    uint64_t start = zoom == 0 ? 0 : geo_code((uint32_t)((uint64_t)x << (32 - zoom)),
                                              (uint32_t)((uint64_t)y << (32 - zoom)));
    count_cell(tf, zoom, first, end, 0, 0, 0, start, counts);
    *points_out = end - first;
    return RENDER_OK;
}

uint64_t render_count(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y, uint64_t counts[RENDER_PIXELS])
{
    uint64_t points = 0;
    if (render_count_checked(tf, zoom, x, y, counts, &points) != RENDER_OK) {
        memset(counts, 0, RENDER_PIXELS * sizeof counts[0]);
        return 0;
    }
    return points;
}

void render_color(uint64_t count, uint64_t max, unsigned char rgba[4])
{
    if (count == 0) {
        memset(rgba, 0, 4);
        return;
    }
    double t = max <= 1 ? 1.0 : log((double)count) / log((double)max);
    double position = (t < 0.0 ? 0.0 : t < 1.0 ? t : 1.0) * 4.0; /* stays on the scale whatever the header says */
    int stop = position >= 4.0 ? 3 : (int)position;
    double f = position - stop;
    for (int k = 0; k < 3; k++)
        rgba[k] = (unsigned char)lround(STOPS[stop][k] + (STOPS[stop + 1][k] - STOPS[stop][k]) * f);
    rgba[3] = 255;
}

static void store_be32(unsigned char *p, uint32_t value)
{
    for (int i = 0; i < 4; i++)
        p[i] = (unsigned char)(value >> (24 - 8 * i));
}

/* Writes one PNG chunk (length, type, data, CRC of type + data) at p. Returns the bytes written. */
static size_t put_chunk(unsigned char *p, const char *type, const unsigned char *data, uint32_t length)
{
    store_be32(p, length);
    memcpy(p + 4, type, 4);
    if (length > 0)
        memcpy(p + 8, data, length);
    store_be32(p + 8 + length, (uint32_t)crc32(0, p + 4, length + 4));
    return 12 + (size_t)length;
}

#define PNG_MEMO_BITS 10
#define PNG_MEMO_SIZE (1u << PNG_MEMO_BITS)
#define PNG_PAL_SLOTS 512u /* power of 2, > 256: open-addressed RGB -> palette index table */
#define PNG_ZBUF_SIZE 270336u /* 264 KiB: fits worst-case IHDR+PLTE+tRNS+IDAT+IEND for 256x256 RGBA */

struct png_memo_entry {
    uint64_t count;      /* 0 = empty slot (count 0 maps directly to transparent index 0) */
    uint32_t rgb;        /* 0x00RRGGBB from render_color(count, max) */
    unsigned char index; /* 1..255 once assigned into PLTE, 0 before lookup */
};

/* Per-thread reusable scratch (~1.05 MiB + reusable zlib deflate state), freed automatically via
 * pthread_key_t destructor on thread exit: eliminates ~1.1 MiB/tile malloc/free churn (counts, raw,
 * staging, and zlib's ~260 KiB deflate tables) across worker-pool threads with zero shared state. */
struct render_tls {
    uint64_t counts[RENDER_PIXELS];
    struct png_memo_entry memo[PNG_MEMO_SIZE];
    uint64_t small_max;          /* max value for which small_rgb[1..255] is populated */
    int small_ready;             /* 1 once small_rgb[1..255] has been computed for small_max */
    uint32_t small_rgb[256];     /* cached 0x00RRGGBB from render_color(cnt, small_max) for cnt 1..255 */
    unsigned char small_idx[256]; /* per-tile palette index 1..255 (0 = unassigned) for cnt 1..255 */
    int memo_dirty;              /* 1 if memo[] was touched during the previous tile */
    uint32_t pal_key[PNG_PAL_SLOTS]; /* rgb | (1u << 24) when occupied, 0 = free */
    unsigned char pal_index[PNG_PAL_SLOTS];
    unsigned char plte[3 * 256];
    unsigned char raw[RENDER_SIDE * (1 + 4 * RENDER_SIDE)]; /* RGBA size; indexed uses first 256 * 257 bytes */
    unsigned char zbuf[PNG_ZBUF_SIZE];
    z_stream zstream_idx;  /* lazily initialized (level=1, Z_RLE) for 8-bit indexed tiles */
    int zready_idx;
    z_stream zstream_rgba; /* lazily initialized (level=1, Z_DEFAULT_STRATEGY) for >255-color RGBA tiles */
    int zready_rgba;
};

static pthread_once_t render_tls_once = PTHREAD_ONCE_INIT;
static pthread_key_t render_tls_key;
static int render_tls_ready;

static void render_tls_destroy(void *ptr)
{
    struct render_tls *tls = ptr;
    if (tls == NULL)
        return;
    if (tls->zready_idx)
        deflateEnd(&tls->zstream_idx);
    if (tls->zready_rgba)
        deflateEnd(&tls->zstream_rgba);
    free(tls);
}

static void render_tls_atexit(void)
{
    if (!render_tls_ready)
        return;
    struct render_tls *tls = pthread_getspecific(render_tls_key);
    if (tls != NULL) {
        (void)pthread_setspecific(render_tls_key, NULL);
        render_tls_destroy(tls);
    }
}

static void render_tls_init(void)
{
    render_tls_ready = (pthread_key_create(&render_tls_key, render_tls_destroy) == 0);
    if (render_tls_ready)
        (void)atexit(render_tls_atexit);
}

static struct render_tls *render_tls_get(int *owned_out)
{
    *owned_out = 0;
    pthread_once(&render_tls_once, render_tls_init);
    if (render_tls_ready) {
        struct render_tls *tls = pthread_getspecific(render_tls_key);
        if (tls != NULL)
            return tls;
        tls = sys_calloc(1, sizeof *tls);
        if (tls == NULL)
            return NULL;
        if (pthread_setspecific(render_tls_key, tls) == 0)
            return tls;
        free(tls);
    }
    struct render_tls *fallback = sys_calloc(1, sizeof *fallback);
    if (fallback != NULL)
        *owned_out = 1;
    return fallback;
}

/* Prepares the thread-local reusable deflate stream for `color_type` (3 = indexed Z_RLE, 6 = RGBA
 * level-1 Z_DEFAULT_STRATEGY) and writes its exact worst-case output size via deflateBound().
 * Zero per-tile zlib heap allocations once initialized. */
#ifdef GPSTILES_FAULT_INJECT
static voidpf render_zalloc(voidpf opaque, uInt items, uInt size)
{
    (void)opaque;
    return sys_calloc((size_t)items, (size_t)size);
}

static void render_zfree(voidpf opaque, voidpf address)
{
    (void)opaque;
    free(address);
}
#endif

static int tls_deflate_prepare(struct render_tls *w, unsigned char color_type, uLong src_len, z_stream **zs_out,
                               int **ready_out, uLongf *bound_out)
{
    z_stream *zs = color_type == 3 ? &w->zstream_idx : &w->zstream_rgba;
    int *zready = color_type == 3 ? &w->zready_idx : &w->zready_rgba;
    int strategy = color_type == 3 ? Z_RLE : Z_DEFAULT_STRATEGY;
    if (!*zready) {
        memset(zs, 0, sizeof *zs);
#ifdef GPSTILES_FAULT_INJECT
        zs->zalloc = render_zalloc;
        zs->zfree = render_zfree;
#endif
        if (deflateInit2(zs, 1, Z_DEFLATED, 15, 8, strategy) != Z_OK)
            return Z_MEM_ERROR;
        *zready = 1;
    } else if (deflateReset(zs) != Z_OK) {
        deflateEnd(zs);
        *zready = 0;
        return Z_STREAM_ERROR;
    }
    *zs_out = zs;
    *ready_out = zready;
    *bound_out = (uLongf)deflateBound(zs, src_len);
    return Z_OK;
}

static int tls_deflate_run(z_stream *zs, int *zready, unsigned char *dst, uLongf *dst_len, const unsigned char *src,
                           uLong src_len)
{
    zs->next_in = (Bytef *)(uintptr_t)src;
    zs->avail_in = (uInt)src_len;
    zs->next_out = dst;
    zs->avail_out = (uInt)*dst_len;
    int rc = deflate(zs, Z_FINISH);
    if (rc != Z_STREAM_END) {
        deflateEnd(zs);
        *zready = 0;
        return rc == Z_OK ? Z_BUF_ERROR : rc;
    }
    *dst_len = zs->total_out;
    return Z_OK;
}

/* Exact cached lookup of render_color(count, max) for count > 0. Collisions recompute directly from
 * render_color(), so every RGB byte is bit-identical to render_color() by construction. */
static struct png_memo_entry *png_memo_get(struct render_tls *w, uint64_t count, uint64_t max)
{
    uint64_t slot = (count * UINT64_C(0x9E3779B97F4A7C15)) >> (64 - PNG_MEMO_BITS);
    struct png_memo_entry *e = &w->memo[slot];
    if (e->count != count) {
        unsigned char c[4];
        render_color(count, max, c);
        e->count = count;
        e->rgb = ((uint32_t)c[0] << 16) | ((uint32_t)c[1] << 8) | (uint32_t)c[2];
        e->index = 0;
    }
    return e;
}

/* Finds or assigns a deterministic palette index in 1..255 for `rgb` (index 0 is always transparent).
 * Returns the index in 1..255, or 0 if a 256th distinct non-empty color is encountered (caller falls back
 * to 32-bit RGBA). */
static unsigned char png_palette_assign(struct render_tls *w, uint32_t rgb, unsigned *ncolors)
{
    uint32_t key = rgb | (1u << 24);
    uint32_t slot = (rgb * UINT32_C(2654435761)) & (PNG_PAL_SLOTS - 1u);
    for (;;) {
        uint32_t k = w->pal_key[slot];
        if (k == key)
            return w->pal_index[slot];
        if (k == 0u) {
            if (*ncolors >= 256u)
                return 0;
            unsigned char idx = (unsigned char)(*ncolors)++;
            w->pal_key[slot] = key;
            w->pal_index[slot] = idx;
            w->plte[3u * idx] = (unsigned char)(rgb >> 16);
            w->plte[3u * idx + 1u] = (unsigned char)((rgb >> 8) & 0xFFu);
            w->plte[3u * idx + 2u] = (unsigned char)(rgb & 0xFFu);
            return idx;
        }
        slot = (slot + 1u) & (PNG_PAL_SLOTS - 1u);
    }
}

/* Encodes prepared filter-0 scanlines into a complete PNG: color_type 3 (8-bit indexed with PLTE + 1-byte
 * zero tRNS) or color_type 6 (8-bit RGBA). Uses `w->zbuf` for compression and returns an exact-sized
 * malloc'd PNG buffer so callers hold only the compressed bytes. */
static int png_encode(struct render_tls *w, size_t raw_size, unsigned char color_type, unsigned ncolors,
                      unsigned char **png, size_t *size)
{
    tilefile_inc_png_encodes(1u);
    static const unsigned char signature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    static const unsigned char trns_zero[1] = {0};
    z_stream *zs = NULL;
    int *zready = NULL;
    uLongf packed_size = 0;
    if (tls_deflate_prepare(w, color_type, (uLong)raw_size, &zs, &zready, &packed_size) != Z_OK)
        return -1;
    size_t extra_chunks = color_type == 3 ? (12u + 3u * (size_t)ncolors) + (12u + 1u) : 0u;
    size_t need = 8u + 25u + extra_chunks + 12u + (size_t)packed_size + 12u;
    unsigned char *stage = need <= sizeof w->zbuf ? w->zbuf : sys_malloc(need);
    int stage_heap = stage != w->zbuf;
    if (stage == NULL)
        return -1;
    unsigned char ihdr[13] = {0};
    store_be32(ihdr, RENDER_SIDE);
    store_be32(ihdr + 4, RENDER_SIDE);
    ihdr[8] = 8;          /* bits per sample (indexed: 8-bit palette index; RGBA: 8-bit per channel) */
    ihdr[9] = color_type; /* 3 = indexed, 6 = RGBA; compression, filter and interlace stay 0 */
    memcpy(stage, signature, 8);
    size_t n = 8u + put_chunk(stage + 8, "IHDR", ihdr, sizeof ihdr);
    if (color_type == 3) {
        n += put_chunk(stage + n, "PLTE", w->plte, (uint32_t)(3u * ncolors));
        n += put_chunk(stage + n, "tRNS", trns_zero, 1u);
    }
    int status = tls_deflate_run(zs, zready, stage + n + 8, &packed_size, w->raw, (uLong)raw_size);
    if (status != Z_OK) {
        if (stage_heap)
            free(stage);
        return -1;
    }
    store_be32(stage + n, (uint32_t)packed_size);
    memcpy(stage + n + 4, "IDAT", 4);
    store_be32(stage + n + 8 + packed_size, (uint32_t)crc32(0, stage + n + 4, (uInt)packed_size + 4));
    n += 12u + (size_t)packed_size;
    n += put_chunk(stage + n, "IEND", NULL, 0);

    unsigned char *out = sys_malloc(n);
    if (out != NULL)
        memcpy(out, stage, n);
    if (stage_heap)
        free(stage);
    if (out == NULL)
        return -1;
    *png = out;
    *size = n;
    return 0;
}

static int render_png_with_tls(struct render_tls *w, const uint64_t counts[RENDER_PIXELS], uint64_t max,
                               unsigned char **png, size_t *size)
{
    if (!w->small_ready || w->small_max != max) {
        w->small_max = max;
        w->small_ready = 1;
        w->small_rgb[0] = 0u;
        for (uint64_t cnt = 1u; cnt < 256u; cnt++) {
            unsigned char c[4];
            render_color(cnt, max, c);
            w->small_rgb[cnt] = ((uint32_t)c[0] << 16) | ((uint32_t)c[1] << 8) | (uint32_t)c[2];
        }
    }
    memset(w->small_idx, 0, sizeof w->small_idx);
    if (w->memo_dirty) {
        memset(w->memo, 0, sizeof w->memo);
        w->memo_dirty = 0;
    }
    memset(w->pal_key, 0, sizeof w->pal_key);
    w->plte[0] = w->plte[1] = w->plte[2] = 0;

    /* Pass 1: build 8-bit indexed scanlines (filter 0 + 256 palette indices per row). Index 0 is always
     * transparent (0, 0, 0, 0) via tRNS=[0]; distinct non-empty colors take 1..255 in raster order. */
    const size_t idx_row = 1u + RENDER_SIDE;
    memset(w->raw, 0, RENDER_SIDE * idx_row);
    unsigned ncolors = 1u; /* entry 0 = transparent black */
    int fallback = 0;
    for (size_t py = 0; py < RENDER_SIDE && !fallback; py++) {
        unsigned char *dst = w->raw + py * idx_row + 1u;
        const uint64_t *src = counts + py * RENDER_SIDE;
        for (size_t px = 0; px < RENDER_SIDE; px += 4u) {
            if ((src[px] | src[px + 1u] | src[px + 2u] | src[px + 3u]) == 0u)
                continue;
            for (size_t q = 0u; q < 4u; q++) {
                uint64_t cnt = src[px + q];
                if (cnt == 0u)
                    continue;
                unsigned char idx;
                if (cnt < 256u) {
                    idx = w->small_idx[cnt];
                    if (idx == 0u) {
                        idx = png_palette_assign(w, w->small_rgb[cnt], &ncolors);
                        if (idx == 0u) {
                            fallback = 1;
                            break;
                        }
                        w->small_idx[cnt] = idx;
                    }
                } else {
                    w->memo_dirty = 1;
                    struct png_memo_entry *e = png_memo_get(w, cnt, max);
                    if (e->index == 0u) {
                        idx = png_palette_assign(w, e->rgb, &ncolors);
                        if (idx == 0u) {
                            fallback = 1;
                            break;
                        }
                        e->index = idx;
                    } else {
                        idx = e->index;
                    }
                }
                dst[px + q] = idx;
            }
            if (fallback)
                break;
        }
    }

    if (!fallback)
        return png_encode(w, RENDER_SIDE * idx_row, 3, ncolors, png, size);

    /* Pass 2: tile has > 255 distinct non-empty colors -> automatic 32-bit RGBA fallback. */
    const size_t rgba_row = 1u + 4u * RENDER_SIDE;
    for (size_t py = 0; py < RENDER_SIDE; py++) {
        unsigned char *dst = w->raw + py * rgba_row;
        dst[0] = 0;
        const uint64_t *src = counts + py * RENDER_SIDE;
        for (size_t px = 0; px < RENDER_SIDE; px++) {
            uint64_t cnt = src[px];
            unsigned char *p = dst + 1u + 4u * px;
            if (cnt == 0) {
                p[0] = p[1] = p[2] = p[3] = 0;
            } else {
                uint32_t rgb;
                if (cnt < 256u) {
                    rgb = w->small_rgb[cnt];
                } else {
                    w->memo_dirty = 1;
                    rgb = png_memo_get(w, cnt, max)->rgb;
                }
                p[0] = (unsigned char)(rgb >> 16);
                p[1] = (unsigned char)((rgb >> 8) & 0xFFu);
                p[2] = (unsigned char)(rgb & 0xFFu);
                p[3] = 255;
            }
        }
    }
    return png_encode(w, RENDER_SIDE * rgba_row, 6, 0, png, size);
}

int render_png(const uint64_t counts[RENDER_PIXELS], uint64_t max, unsigned char **png, size_t *size)
{
    int owned = 0;
    struct render_tls *w = render_tls_get(&owned);
    if (w == NULL)
        return -1;
    int rc = render_png_with_tls(w, counts, max, png, size);
    if (owned)
        render_tls_destroy(w);
    return rc;
}

int render_tile(const struct tilefile *tf, unsigned zoom, uint32_t x, uint32_t y, unsigned char **png, size_t *size,
                uint64_t *points)
{
    if (zoom > GEO_MAX_ZOOM || (uint64_t)x >> zoom != 0 || (uint64_t)y >> zoom != 0)
        return RENDER_BAD_TILE; /* callers check first; this keeps a bad tile from reading past max_pixel_count */
    int owned = 0;
    struct render_tls *w = render_tls_get(&owned);
    if (w == NULL)
        return RENDER_NO_MEMORY;
    int status = render_count_checked(tf, zoom, x, y, w->counts, points);
    if (status == RENDER_OK && render_png_with_tls(w, w->counts, tf->header.max_pixel_count[zoom], png, size) != 0)
        status = RENDER_NO_MEMORY;
    if (owned)
        render_tls_destroy(w);
    return status;
}
