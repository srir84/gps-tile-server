/* raw_oracle.c: standalone independent raw-CSV oracle & binary converter for Step 30 benchmarks.
 * Shares ZERO headers or code with src/. Independently parses raw T-Drive / AIS CSV streams,
 * validates DESIGN §8 rules, computes held-out box counts + ±2-unit edge-ambiguity checks +
 * 256x256 timed tile pixel grids, and converts verified GPSTPTT .pts to ClickHouse RowBinary
 * (24 B/row) or PostgreSQL COPY BINARY (38 B/row). */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ORACLE_MAX_LAT 85.05112877980659
#define ORACLE_PI 3.14159265358979323846
#define ORACLE_TIME_MIN INT64_C(-62135596800)
#define ORACLE_TIME_MAX INT64_C(253402300799)
#define ORACLE_MAX_LINE 65536u
#define TIME_BUCKETS 4096u

static uint64_t splitmix64(uint64_t *state)
{
    uint64_t z = (*state += UINT64_C(0x9e3779b97f4a7c15));
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    return z ^ (z >> 31);
}

static uint32_t merc_point_x(double lon)
{
    if (lon == 180.0 || lon <= -180.0)
        return 0u;
    double units = floor(((lon + 180.0) / 360.0) * 4294967296.0);
    if (units < 0.0)
        return 0u;
    if (units > (double)UINT32_MAX)
        return UINT32_MAX;
    return (uint32_t)units;
}

static uint32_t merc_point_y(double lat)
{
    if (lat >= ORACLE_MAX_LAT)
        return 0u;
    if (lat <= -ORACLE_MAX_LAT)
        return UINT32_MAX;
    double rad = lat * (ORACLE_PI / 180.0);
    double m = (1.0 - asinh(tan(rad)) / ORACLE_PI) * 0.5;
    double scaled = m * 4294967296.0;
    if (scaled <= 0.0)
        return 0u;
    if (scaled >= 4294967296.0)
        return UINT32_MAX;
    return (uint32_t)scaled;
}

static uint32_t compact32(uint64_t x)
{
    x &= UINT64_C(0x5555555555555555);
    x = (x | (x >> 1)) & UINT64_C(0x3333333333333333);
    x = (x | (x >> 2)) & UINT64_C(0x0F0F0F0F0F0F0F0F);
    x = (x | (x >> 4)) & UINT64_C(0x00FF00FF00FF00FF);
    x = (x | (x >> 8)) & UINT64_C(0x0000FFFF0000FFFF);
    x = (x | (x >> 16)) & UINT64_C(0x00000000FFFFFFFF);
    return (uint32_t)x;
}

static int parse_plain_double(const char *s, size_t len, double *out)
{
    if (len == 0 || len > 63u)
        return -1;
    size_t i = 0;
    if (s[i] == '+' || s[i] == '-')
        i++;
    int digits = 0;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
        digits = 1;
        i++;
    }
    if (i < len && s[i] == '.') {
        i++;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            digits = 1;
            i++;
        }
    }
    if (!digits)
        return -1;
    if (i < len && (s[i] == 'e' || s[i] == 'E')) {
        i++;
        if (i < len && (s[i] == '+' || s[i] == '-'))
            i++;
        int edig = 0;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            edig = 1;
            i++;
        }
        if (!edig)
            return -1;
    }
    if (i != len)
        return -1;
    char buf[64];
    memcpy(buf, s, len);
    buf[len] = '\0';
    char *end = NULL;
    errno = 0;
    double v = strtod(buf, &end);
    if (end != buf + len || isnan(v))
        return -1;
    *out = v;
    return 0;
}

static unsigned dim_month(unsigned y, unsigned m)
{
    static const unsigned d[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m == 2u && ((y % 4u == 0u && y % 100u != 0u) || y % 400u == 0u))
        return 29u;
    return d[m - 1u];
}

static int parse_u_fixed(const char *s, size_t n, unsigned *out)
{
    unsigned v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        v = v * 10u + (unsigned)(s[i] - '0');
    }
    *out = v;
    return 0;
}

static int parse_utc_ts(const char *s, size_t len, int64_t *out)
{
    if (len == 0 || len > 63u)
        return -1;
    if (len >= 19u && s[4] == '-') {
        if (s[7] != '-' || (s[10] != 'T' && s[10] != ' ') || s[13] != ':' || s[16] != ':')
            return -1;
        unsigned y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
        if (parse_u_fixed(s, 4, &y) != 0 || parse_u_fixed(s + 5, 2, &mo) != 0 || parse_u_fixed(s + 8, 2, &d) != 0 ||
            parse_u_fixed(s + 11, 2, &h) != 0 || parse_u_fixed(s + 14, 2, &mi) != 0 ||
            parse_u_fixed(s + 17, 2, &se) != 0)
            return -1;
        if (y < 1u || y > 9999u || mo < 1u || mo > 12u || d < 1u || d > dim_month(y, mo) || h > 23u || mi > 59u ||
            se > 59u)
            return -1;
        size_t i = 19u;
        if (i < len && s[i] == '.') {
            i++;
            size_t st = i;
            while (i < len && s[i] >= '0' && s[i] <= '9')
                i++;
            if (i == st || i - st > 9u)
                return -1;
        }
        if (i < len && s[i] == 'Z')
            i++;
        if (i != len)
            return -1;
        int64_t yr = (int64_t)y - (mo <= 2u ? 1 : 0);
        int64_t era = yr / 400;
        unsigned yoe = (unsigned)(yr - era * 400);
        unsigned mp = mo > 2u ? mo - 3u : mo + 9u;
        unsigned doy = (153u * mp + 2u) / 5u + d - 1u;
        unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
        int64_t days = era * 146097 + (int64_t)doe - 719468;
        int64_t sec = days * 86400 + (int64_t)h * 3600 + (int64_t)mi * 60 + (int64_t)se;
        if (sec < ORACLE_TIME_MIN || sec > ORACLE_TIME_MAX)
            return -1;
        *out = sec;
        return 0;
    }
    /* Signed Unix seconds fallback */
    size_t i = 0;
    int neg = 0;
    if (s[i] == '-') {
        neg = 1;
        i++;
    } else if (s[i] == '+') {
        i++;
    }
    size_t st = i;
    uint64_t mag = 0;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
        unsigned dig = (unsigned)(s[i] - '0');
        if (mag > (UINT64_C(253402300800) - dig) / 10u)
            return -1;
        mag = mag * 10u + dig;
        i++;
    }
    if (i == st || i - st > 19u)
        return -1;
    int frac_nz = 0;
    if (i < len) {
        if (s[i] != '.')
            return -1;
        i++;
        size_t fst = i;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            if (s[i] != '0')
                frac_nz = 1;
            i++;
        }
        if (i == fst || i - fst > 9u || i != len)
            return -1;
    }
    int64_t sec = neg ? -(int64_t)mag - (frac_nz ? 1 : 0) : (int64_t)mag;
    if (sec < ORACLE_TIME_MIN || sec > ORACLE_TIME_MAX)
        return -1;
    *out = sec;
    return 0;
}

struct csv_spec {
    unsigned lon_col;
    unsigned lat_col;
    unsigned ts_col;
    unsigned skip_lines;
};

static int parse_mode(const char *mode, struct csv_spec *sp)
{
    if (strcmp(mode, "tdrive") == 0) {
        sp->ts_col = 2;
        sp->lon_col = 3;
        sp->lat_col = 4;
        sp->skip_lines = 0;
        return 0;
    }
    if (strcmp(mode, "ais") == 0) {
        sp->ts_col = 2;
        sp->lat_col = 3;
        sp->lon_col = 4;
        sp->skip_lines = 1;
        return 0;
    }
    return -1;
}

struct raw_stats {
    uint64_t rows;
    uint64_t imported;
    uint64_t skip_zero;
    uint64_t skip_range;
    uint64_t skip_mal;
    int has_time;
    int64_t tmin;
    int64_t tmax;
};

struct box_q {
    char id[64];
    uint32_t x0, y0, x1, y1;
    int64_t t0, t1; /* half-open [t0, t1); t0 == INT64_MIN means full span */
    uint64_t count;
    uint64_t edge_ambig;
};

struct tile_q {
    char id[64];
    unsigned z;
    uint32_t tx, ty;
    int64_t t0, t1;
    uint64_t total;
    uint64_t *grid; /* 65536 entries */
};

struct anchor_pt {
    double lon;
    double lat;
    uint32_t wx;
    uint32_t wy;
    int64_t ts;
};

struct eval_ctx {
    struct box_q *boxes;
    size_t n_boxes;
    /* Time-bucket acceleration index for boxes */
    int has_tb;
    int64_t tb_min;
    int64_t tb_max;
    uint64_t tb_span;
    uint32_t *tb_off; /* TIME_BUCKETS + 1 */
    uint32_t *tb_idx;
    uint32_t *full_idx;
    size_t n_full;

    struct tile_q *tiles;
    size_t n_tiles;

    struct anchor_pt *resv;
    size_t resv_cap;
    size_t resv_len;
    uint64_t rng;
};

static void free_eval_ctx(struct eval_ctx *ctx)
{
    free(ctx->boxes);
    free(ctx->tb_off);
    free(ctx->tb_idx);
    free(ctx->full_idx);
    for (size_t i = 0; i < ctx->n_tiles; i++)
        free(ctx->tiles[i].grid);
    free(ctx->tiles);
    free(ctx->resv);
    memset(ctx, 0, sizeof *ctx);
}

static int parse_u64_strict(const char *s, uint64_t *out)
{
    if (!s || s[0] == '\0' || s[0] < '0' || s[0] > '9')
        return -1;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || !end || *end != '\0')
        return -1;
    *out = (uint64_t)v;
    return 0;
}

static int parse_u32_strict(const char *s, uint32_t *out)
{
    uint64_t v = 0;
    if (parse_u64_strict(s, &v) != 0 || v > UINT32_MAX)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

static int parse_i64_strict(const char *s, int64_t *out)
{
    if (!s || s[0] == '\0')
        return -1;
    size_t i = (s[0] == '-') ? 1u : 0u;
    if (s[i] < '0' || s[i] > '9')
        return -1;
    errno = 0;
    char *end = NULL;
    long long v = strtoll(s, &end, 10);
    if (errno != 0 || !end || *end != '\0')
        return -1;
    *out = (int64_t)v;
    return 0;
}

static int split_tsv(char *line, char **cols, size_t max_cols, size_t *out_n)
{
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
        line[--len] = '\0';
    size_t n = 0;
    char *p = line;
    for (;;) {
        if (n >= max_cols)
            return -1;
        cols[n++] = p;
        char *tab = strchr(p, '\t');
        if (!tab)
            break;
        *tab = '\0';
        p = tab + 1;
    }
    *out_n = n;
    return 0;
}

static uint32_t time_bucket_of(int64_t ts, int64_t tb_min, uint64_t tb_span)
{
    if (ts <= tb_min || tb_span == 0u)
        return 0u;
    uint64_t delta = (uint64_t)ts - (uint64_t)tb_min;
    if (delta >= tb_span)
        return TIME_BUCKETS - 1u;
    double f = (double)delta / (double)tb_span;
    if (f <= 0.0)
        return 0u;
    if (f >= 1.0)
        return TIME_BUCKETS - 1u;
    uint32_t bk = (uint32_t)(f * (double)TIME_BUCKETS);
    return bk >= TIME_BUCKETS ? TIME_BUCKETS - 1u : bk;
}

static int load_boxes(const char *path, struct eval_ctx *ctx)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        perror(path);
        return -1;
    }
    size_t cap = 64, n = 0;
    struct box_q *arr = calloc(cap, sizeof *arr);
    if (!arr) {
        fclose(f);
        return -1;
    }
    char line[512];
    while (fgets(line, sizeof line, f)) {
        size_t llen = strlen(line);
        if (llen == sizeof(line) - 1u && line[llen - 1u] != '\n') {
            fprintf(stderr, "raw_oracle: box line exceeds %zu bytes\n", sizeof(line) - 1u);
            free(arr);
            fclose(f);
            return -1;
        }
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r')
            continue;
        if (n == cap) {
            if (cap > SIZE_MAX / (2u * sizeof *arr)) {
                free(arr);
                fclose(f);
                return -1;
            }
            cap *= 2u;
            struct box_q *na = realloc(arr, cap * sizeof *na);
            if (!na) {
                free(arr);
                fclose(f);
                return -1;
            }
            arr = na;
        }
        struct box_q *b = &arr[n];
        memset(b, 0, sizeof *b);
        char *cols[8];
        size_t nc = 0;
        if (split_tsv(line, cols, 8u, &nc) != 0 || nc != 7u || cols[0][0] == '\0' || strlen(cols[0]) >= sizeof(b->id) ||
            parse_u32_strict(cols[1], &b->x0) != 0 || parse_u32_strict(cols[2], &b->y0) != 0 ||
            parse_u32_strict(cols[3], &b->x1) != 0 || parse_u32_strict(cols[4], &b->y1) != 0 ||
            parse_i64_strict(cols[5], &b->t0) != 0 || parse_i64_strict(cols[6], &b->t1) != 0 || b->x0 > b->x1 ||
            b->y0 > b->y1 || (b->t0 != INT64_MIN && b->t0 >= b->t1)) {
            fprintf(stderr, "raw_oracle: invalid box line at index %zu\n", n);
            free(arr);
            fclose(f);
            return -1;
        }
        memcpy(b->id, cols[0], strlen(cols[0]) + 1u);
        n++;
    }
    int ferr = ferror(f);
    fclose(f);
    if (ferr || n > (size_t)UINT32_MAX) {
        free(arr);
        return -1;
    }
    ctx->boxes = arr;
    ctx->n_boxes = n;

    /* Build time-bucket inverted index */
    int64_t tmin = INT64_MAX, tmax = INT64_MIN;
    int have_timed = 0;
    size_t nf = 0;
    for (size_t i = 0; i < n; i++) {
        if (arr[i].t0 == INT64_MIN) {
            nf++;
        } else {
            if (!have_timed || arr[i].t0 < tmin)
                tmin = arr[i].t0;
            if (!have_timed || arr[i].t1 > tmax)
                tmax = arr[i].t1;
            have_timed = 1;
        }
    }
    if (nf > 0u) {
        ctx->full_idx = malloc(nf * sizeof(uint32_t));
        if (!ctx->full_idx)
            return -1;
    }
    ctx->n_full = 0;
    for (size_t i = 0; i < n; i++) {
        if (arr[i].t0 == INT64_MIN)
            ctx->full_idx[ctx->n_full++] = (uint32_t)i;
    }
    ctx->has_tb = have_timed && (tmin < tmax);
    ctx->tb_min = ctx->has_tb ? tmin : 0;
    ctx->tb_max = ctx->has_tb ? tmax : 0;
    ctx->tb_span = ctx->has_tb ? ((uint64_t)tmax - (uint64_t)tmin) : 1u;
    ctx->tb_off = calloc(TIME_BUCKETS + 1u, sizeof(uint32_t));
    uint32_t *cnt = calloc(TIME_BUCKETS, sizeof(uint32_t));
    if (!ctx->tb_off || !cnt) {
        free(cnt);
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        if (arr[i].t0 == INT64_MIN || !ctx->has_tb)
            continue;
        uint32_t b0 = time_bucket_of(arr[i].t0, ctx->tb_min, ctx->tb_span);
        uint32_t b1 = time_bucket_of(arr[i].t1 - 1, ctx->tb_min, ctx->tb_span);
        for (uint32_t bk = b0; bk <= b1; bk++)
            cnt[bk]++;
    }
    uint64_t sum64 = 0;
    for (uint32_t bk = 0; bk < TIME_BUCKETS; bk++) {
        if (sum64 > (uint64_t)UINT32_MAX - cnt[bk]) {
            free(cnt);
            fprintf(stderr, "raw_oracle: time-bucket index overflow\n");
            return -1;
        }
        ctx->tb_off[bk] = (uint32_t)sum64;
        sum64 += cnt[bk];
    }
    ctx->tb_off[TIME_BUCKETS] = (uint32_t)sum64;
    if (sum64 > 0u) {
        if (sum64 > SIZE_MAX / sizeof(uint32_t)) {
            free(cnt);
            return -1;
        }
        ctx->tb_idx = malloc((size_t)sum64 * sizeof(uint32_t));
        if (!ctx->tb_idx) {
            free(cnt);
            return -1;
        }
    }
    memset(cnt, 0, TIME_BUCKETS * sizeof(uint32_t));
    for (size_t i = 0; i < n; i++) {
        if (arr[i].t0 == INT64_MIN || !ctx->has_tb)
            continue;
        uint32_t b0 = time_bucket_of(arr[i].t0, ctx->tb_min, ctx->tb_span);
        uint32_t b1 = time_bucket_of(arr[i].t1 - 1, ctx->tb_min, ctx->tb_span);
        for (uint32_t bk = b0; bk <= b1; bk++) {
            ctx->tb_idx[ctx->tb_off[bk] + cnt[bk]] = (uint32_t)i;
            cnt[bk]++;
        }
    }
    free(cnt);
    return 0;
}

static int load_tiles(const char *path, struct eval_ctx *ctx)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        perror(path);
        return -1;
    }
    size_t cap = 32, n = 0;
    struct tile_q *arr = calloc(cap, sizeof *arr);
    if (!arr) {
        fclose(f);
        return -1;
    }
    char line[512];
    while (fgets(line, sizeof line, f)) {
        size_t llen = strlen(line);
        if (llen == sizeof(line) - 1u && line[llen - 1u] != '\n') {
            fprintf(stderr, "raw_oracle: tile line exceeds %zu bytes\n", sizeof(line) - 1u);
            goto fail;
        }
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r')
            continue;
        if (n == cap) {
            if (cap > SIZE_MAX / (2u * sizeof *arr))
                goto fail;
            cap *= 2u;
            struct tile_q *na = realloc(arr, cap * sizeof *na);
            if (!na)
                goto fail;
            arr = na;
        }
        struct tile_q *t = &arr[n];
        memset(t, 0, sizeof *t);
        char *cols[8];
        size_t nc = 0;
        uint32_t zv = 0;
        if (split_tsv(line, cols, 8u, &nc) != 0 || nc != 6u || cols[0][0] == '\0' || strlen(cols[0]) >= sizeof(t->id) ||
            parse_u32_strict(cols[1], &zv) != 0 || zv > 24u || parse_u32_strict(cols[2], &t->tx) != 0 ||
            parse_u32_strict(cols[3], &t->ty) != 0 || parse_i64_strict(cols[4], &t->t0) != 0 ||
            parse_i64_strict(cols[5], &t->t1) != 0 || (t->t0 != INT64_MIN && t->t0 >= t->t1)) {
            fprintf(stderr, "raw_oracle: invalid tile line at index %zu\n", n);
            goto fail;
        }
        t->z = zv;
        uint32_t limit = 1u << t->z;
        if (t->tx >= limit || t->ty >= limit) {
            fprintf(stderr, "raw_oracle: tile coord out of range z=%u tx=%" PRIu32 " ty=%" PRIu32 "\n", t->z, t->tx,
                    t->ty);
            goto fail;
        }
        memcpy(t->id, cols[0], strlen(cols[0]) + 1u);
        t->grid = calloc(65536u, sizeof(uint64_t));
        if (!t->grid)
            goto fail;
        n++;
    }
    if (ferror(f))
        goto fail;
    fclose(f);
    ctx->tiles = arr;
    ctx->n_tiles = n;
    return 0;

fail:
    for (size_t i = 0; i < n; i++)
        free(arr[i].grid);
    free(arr);
    fclose(f);
    return -1;
}

static inline void check_box(struct box_q *b, uint32_t wx, uint32_t wy, int64_t ts)
{
    if (b->t0 != INT64_MIN && (ts < b->t0 || ts >= b->t1))
        return;
    if (wx >= b->x0 && wx <= b->x1 && wy >= b->y0 && wy <= b->y1)
        b->count++;
    uint32_t hx0 = b->x0 >= 2u ? b->x0 - 2u : 0u;
    uint32_t hx1 = b->x1 <= UINT32_MAX - 2u ? b->x1 + 2u : UINT32_MAX;
    uint32_t hy0 = b->y0 >= 2u ? b->y0 - 2u : 0u;
    uint32_t hy1 = b->y1 <= UINT32_MAX - 2u ? b->y1 + 2u : UINT32_MAX;
    if (wx >= hx0 && wx <= hx1 && wy >= hy0 && wy <= hy1) {
        uint32_t dx0 = wx >= b->x0 ? wx - b->x0 : b->x0 - wx;
        uint32_t dx1 = wx >= b->x1 ? wx - b->x1 : b->x1 - wx;
        uint32_t dy0 = wy >= b->y0 ? wy - b->y0 : b->y0 - wy;
        uint32_t dy1 = wy >= b->y1 ? wy - b->y1 : b->y1 - wy;
        if (dx0 <= 2u || dx1 <= 2u || dy0 <= 2u || dy1 <= 2u)
            b->edge_ambig++;
    }
}

static void record_point(struct eval_ctx *ctx, struct raw_stats *st, double lon, double lat, int64_t ts)
{
    uint32_t wx = merc_point_x(lon);
    uint32_t wy = merc_point_y(lat);
    st->imported++;
    if (!st->has_time) {
        st->has_time = 1;
        st->tmin = ts;
        st->tmax = ts;
    } else {
        if (ts < st->tmin)
            st->tmin = ts;
        if (ts > st->tmax)
            st->tmax = ts;
    }

    if (ctx->resv_cap > 0u) {
        if (ctx->resv_len < ctx->resv_cap) {
            ctx->resv[ctx->resv_len++] = (struct anchor_pt){lon, lat, wx, wy, ts};
        } else {
            uint64_t j = splitmix64(&ctx->rng) % st->imported;
            if (j < ctx->resv_cap)
                ctx->resv[j] = (struct anchor_pt){lon, lat, wx, wy, ts};
        }
    }

    if (ctx->n_boxes > 0u) {
        for (size_t i = 0; i < ctx->n_full; i++)
            check_box(&ctx->boxes[ctx->full_idx[i]], wx, wy, ts);
        if (ctx->has_tb && ts >= ctx->tb_min && ts < ctx->tb_max) {
            uint32_t bk = time_bucket_of(ts, ctx->tb_min, ctx->tb_span);
            uint32_t lo = ctx->tb_off[bk], hi = ctx->tb_off[bk + 1u];
            for (uint32_t p = lo; p < hi; p++)
                check_box(&ctx->boxes[ctx->tb_idx[p]], wx, wy, ts);
        }
    }

    for (size_t i = 0; i < ctx->n_tiles; i++) {
        struct tile_q *t = &ctx->tiles[i];
        if (t->t0 != INT64_MIN && (ts < t->t0 || ts >= t->t1))
            continue;
        unsigned shift = 32u - t->z;
        uint32_t tx = t->z == 0u ? 0u : (wx >> shift);
        uint32_t ty = t->z == 0u ? 0u : (wy >> shift);
        if (tx == t->tx && ty == t->ty) {
            unsigned pshift = 32u - t->z - 8u;
            uint32_t px = (wx >> pshift) & 255u;
            uint32_t py = (wy >> pshift) & 255u;
            t->grid[py * 256u + px]++;
            t->total++;
        }
    }
}

static int process_csv_file(FILE *f, const struct csv_spec *sp, struct eval_ctx *ctx, struct raw_stats *st)
{
    static char buf[1u << 20];
    static char line[ORACLE_MAX_LINE + 4u];
    size_t llen = 0;
    int toolong = 0;
    unsigned skipped = 0;
    unsigned max_col = sp->lon_col;
    if (sp->lat_col > max_col)
        max_col = sp->lat_col;
    if (sp->ts_col > max_col)
        max_col = sp->ts_col;

    size_t nr;
    while ((nr = fread(buf, 1, sizeof buf, f)) > 0u) {
        for (size_t bi = 0; bi < nr; bi++) {
            char c = buf[bi];
            if (c != '\n') {
                if (!toolong) {
                    if (llen < ORACLE_MAX_LINE)
                        line[llen++] = c;
                    else
                        toolong = 1;
                }
                continue;
            }
            /* Complete line */
            if (skipped < sp->skip_lines) {
                skipped++;
                llen = 0;
                toolong = 0;
                continue;
            }
            if (!toolong) {
                size_t elen = llen;
                if (elen > 0u && line[elen - 1u] == '\r')
                    elen--;
                if (elen == 0u) {
                    llen = 0;
                    continue;
                }
                st->rows++;
                const char *f_lon = NULL, *f_lat = NULL, *f_ts = NULL;
                size_t l_lon = 0, l_lat = 0, l_ts = 0;
                unsigned col = 1u;
                size_t fstart = 0;
                for (size_t k = 0; k <= elen; k++) {
                    if (k == elen || line[k] == ',') {
                        size_t flen = k - fstart;
                        if (col == sp->lon_col) {
                            f_lon = line + fstart;
                            l_lon = flen;
                        }
                        if (col == sp->lat_col) {
                            f_lat = line + fstart;
                            l_lat = flen;
                        }
                        if (col == sp->ts_col) {
                            f_ts = line + fstart;
                            l_ts = flen;
                        }
                        if (col >= max_col && k < elen)
                            break;
                        col++;
                        fstart = k + 1u;
                    }
                }
                double lon = 0.0, lat = 0.0;
                int64_t ts = 0;
                if (!f_lon || !f_lat || !f_ts || parse_plain_double(f_lon, l_lon, &lon) != 0 ||
                    parse_plain_double(f_lat, l_lat, &lat) != 0 || parse_utc_ts(f_ts, l_ts, &ts) != 0) {
                    st->skip_mal++;
                } else if (lon == 0.0 && lat == 0.0) {
                    st->skip_zero++;
                } else if (lon < -180.0 || lon > 180.0 || lat < -ORACLE_MAX_LAT || lat > ORACLE_MAX_LAT) {
                    st->skip_range++;
                } else {
                    record_point(ctx, st, lon, lat, ts);
                }
            } else {
                st->rows++;
                st->skip_mal++;
            }
            llen = 0;
            toolong = 0;
        }
    }
    if (ferror(f))
        return -1;
    /* Trailing line without final newline */
    if (llen > 0u || toolong) {
        if (skipped >= sp->skip_lines) {
            if (toolong) {
                st->rows++;
                st->skip_mal++;
            } else {
                size_t elen = llen;
                if (elen > 0u && line[elen - 1u] == '\r')
                    elen--;
                if (elen > 0u) {
                    st->rows++;
                    const char *f_lon = NULL, *f_lat = NULL, *f_ts = NULL;
                    size_t l_lon = 0, l_lat = 0, l_ts = 0;
                    unsigned col = 1u;
                    size_t fstart = 0;
                    for (size_t k = 0; k <= elen; k++) {
                        if (k == elen || line[k] == ',') {
                            size_t flen = k - fstart;
                            if (col == sp->lon_col) {
                                f_lon = line + fstart;
                                l_lon = flen;
                            }
                            if (col == sp->lat_col) {
                                f_lat = line + fstart;
                                l_lat = flen;
                            }
                            if (col == sp->ts_col) {
                                f_ts = line + fstart;
                                l_ts = flen;
                            }
                            col++;
                            fstart = k + 1u;
                        }
                    }
                    double lon = 0.0, lat = 0.0;
                    int64_t ts = 0;
                    if (!f_lon || !f_lat || !f_ts || parse_plain_double(f_lon, l_lon, &lon) != 0 ||
                        parse_plain_double(f_lat, l_lat, &lat) != 0 || parse_utc_ts(f_ts, l_ts, &ts) != 0) {
                        st->skip_mal++;
                    } else if (lon == 0.0 && lat == 0.0) {
                        st->skip_zero++;
                    } else if (lon < -180.0 || lon > 180.0 || lat < -ORACLE_MAX_LAT || lat > ORACLE_MAX_LAT) {
                        st->skip_range++;
                    } else {
                        record_point(ctx, st, lon, lat, ts);
                    }
                }
            }
        }
    }
    return 0;
}

static inline uint64_t load_le64(const unsigned char *p)
{
    uint64_t v = 0;
    for (unsigned k = 0; k < 8u; k++)
        v |= (uint64_t)p[k] << (8u * k);
    return v;
}

static inline void put_le32(unsigned char *p, uint32_t v)
{
    for (unsigned k = 0; k < 4u; k++)
        p[k] = (unsigned char)(v >> (8u * k));
}

static inline void put_le64(unsigned char *p, uint64_t v)
{
    for (unsigned k = 0; k < 8u; k++)
        p[k] = (unsigned char)(v >> (8u * k));
}

static inline void put_be16(unsigned char *p, uint16_t v)
{
    p[0] = (unsigned char)(v >> 8);
    p[1] = (unsigned char)v;
}

static inline void put_be32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

static inline void put_be64(unsigned char *p, uint64_t v)
{
    for (unsigned k = 0; k < 8u; k++)
        p[k] = (unsigned char)(v >> (56u - 8u * k));
}

static uint32_t load_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t crc32_ieee(const unsigned char *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
    return ~crc;
}

static int cmd_pts2bin(int argc, char **argv)
{
    const char *fmt = NULL;
    int first_file = 0;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--format") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "raw_oracle: --format requires an argument\n");
                return 2;
            }
            fmt = argv[++i];
        } else if (strcmp(argv[i], "--") == 0) {
            first_file = i + 1;
            break;
        } else if (argv[i][0] == '-' && argv[i][1] != '\0') {
            fprintf(stderr, "raw_oracle: unknown option %s\n", argv[i]);
            return 2;
        } else {
            first_file = i;
            break;
        }
    }
    if (!fmt || first_file == 0 || first_file >= argc) {
        fprintf(stderr, "usage: raw_oracle pts2bin --format rowbinary|pgbinary FILE.pts...\n");
        return 2;
    }
    int is_pg = strcmp(fmt, "pgbinary") == 0;
    int is_rb = strcmp(fmt, "rowbinary") == 0;
    if (!is_pg && !is_rb) {
        fprintf(stderr, "raw_oracle: unknown format %s\n", fmt);
        return 2;
    }
    if (is_pg) {
        static const unsigned char pg_hdr[19] = {'P', 'G', 'C', 'O', 'P', 'Y', '\n', 0xFF, '\r', '\n', 0,
                                                 0,   0,   0,   0,   0,   0,   0,    0};
        if (fwrite(pg_hdr, 1, sizeof pg_hdr, stdout) != sizeof pg_hdr)
            return 1;
    }
    enum { CHUNK = 32768 };
    unsigned char *inbuf = malloc(CHUNK * 16u);
    unsigned char *outbuf = malloc(CHUNK * 38u);
    if (!inbuf || !outbuf) {
        free(inbuf);
        free(outbuf);
        return 1;
    }
    uint64_t total = 0;
    for (int fi = first_file; fi < argc; fi++) {
        FILE *f = fopen(argv[fi], "rb");
        if (!f) {
            perror(argv[fi]);
            free(inbuf);
            free(outbuf);
            return 1;
        }
        unsigned char hdr[36];
        if (fread(hdr, 1, 36u, f) != 36u || memcmp(hdr, "GPSTPTT\0", 8) != 0) {
            fprintf(stderr, "raw_oracle: %s is not GPSTPTT\n", argv[fi]);
            fclose(f);
            free(inbuf);
            free(outbuf);
            return 1;
        }
        uint32_t ver = load_le32(hdr + 8);
        uint32_t rec_sz = load_le32(hdr + 12);
        uint64_t expect = load_le64(hdr + 16);
        uint32_t hdr_crc = load_le32(hdr + 24);
        uint64_t reserved = load_le64(hdr + 28);
        if (ver != 1u || rec_sz != 16u || reserved != 0u || crc32_ieee(hdr, 24u) != hdr_crc) {
            fprintf(stderr, "raw_oracle: %s has corrupt GPSTPTT header (ver=%" PRIu32 " rec_sz=%" PRIu32 ")\n",
                    argv[fi], ver, rec_sz);
            fclose(f);
            free(inbuf);
            free(outbuf);
            return 1;
        }
        uint64_t got = 0;
        for (;;) {
            size_t nb = fread(inbuf, 1u, CHUNK * 16u, f);
            if (nb == 0u)
                break;
            if ((nb % 16u) != 0u) {
                fprintf(stderr, "raw_oracle: %s has truncated trailing record (%zu extra bytes)\n", argv[fi], nb % 16u);
                fclose(f);
                free(inbuf);
                free(outbuf);
                return 1;
            }
            size_t nr = nb / 16u;
            size_t opos = 0;
            for (size_t k = 0; k < nr; k++) {
                uint64_t code = load_le64(inbuf + k * 16u);
                uint64_t ts = load_le64(inbuf + k * 16u + 8u);
                uint32_t x = compact32(code);
                uint32_t y = compact32(code >> 1);
                if (is_rb) {
                    /* ClickHouse RowBinary: x UInt32, y UInt32, morton UInt64, ts Int64 (24 B/row) */
                    put_le32(outbuf + opos, x);
                    put_le32(outbuf + opos + 4, y);
                    put_le64(outbuf + opos + 8, code);
                    put_le64(outbuf + opos + 16, ts);
                    opos += 24u;
                } else {
                    /* PostgreSQL COPY BINARY: 3 BIGINT cols (x, y, ts) = 2 + 3*(4+8) = 38 B/row */
                    put_be16(outbuf + opos, 3u);
                    put_be32(outbuf + opos + 2, 8u);
                    put_be64(outbuf + opos + 6, (uint64_t)x);
                    put_be32(outbuf + opos + 14, 8u);
                    put_be64(outbuf + opos + 18, (uint64_t)y);
                    put_be32(outbuf + opos + 26, 8u);
                    put_be64(outbuf + opos + 30, ts);
                    opos += 38u;
                }
            }
            if (fwrite(outbuf, 1, opos, stdout) != opos) {
                fclose(f);
                free(inbuf);
                free(outbuf);
                return 1;
            }
            got += nr;
        }
        if (ferror(f) || got != expect) {
            fprintf(stderr, "raw_oracle: %s count mismatch got=%" PRIu64 " expect=%" PRIu64 "\n", argv[fi], got,
                    expect);
            fclose(f);
            free(inbuf);
            free(outbuf);
            return 1;
        }
        fclose(f);
        total += got;
    }
    if (is_pg) {
        unsigned char end_mark[2] = {0xFF, 0xFF};
        if (fwrite(end_mark, 1, 2, stdout) != 2) {
            free(inbuf);
            free(outbuf);
            return 1;
        }
    }
    if (fflush(stdout) != 0) {
        free(inbuf);
        free(outbuf);
        return 1;
    }
    fprintf(stderr, "pts2bin_rows=%" PRIu64 "\n", total);
    free(inbuf);
    free(outbuf);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: raw_oracle scan|eval|pts2bin ...\n");
        return 2;
    }
    if (strcmp(argv[1], "pts2bin") == 0)
        return cmd_pts2bin(argc, argv);

    if (strcmp(argv[1], "scan") != 0 && strcmp(argv[1], "eval") != 0) {
        fprintf(stderr, "raw_oracle: unknown subcommand %s\n", argv[1]);
        return 2;
    }

    const char *mode = NULL;
    const char *boxes_path = NULL;
    const char *tiles_path = NULL;
    const char *out_counts = NULL;
    const char *out_pixels = NULL;
    const char *out_anchors = NULL;
    uint64_t resv_cap_u64 = 0;
    uint64_t seed = 30;
    int first_file = argc;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--mode") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "raw_oracle: --mode requires an argument\n");
                return 2;
            }
            mode = argv[++i];
        } else if (strcmp(argv[i], "--boxes") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "raw_oracle: --boxes requires an argument\n");
                return 2;
            }
            boxes_path = argv[++i];
        } else if (strcmp(argv[i], "--tiles") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "raw_oracle: --tiles requires an argument\n");
                return 2;
            }
            tiles_path = argv[++i];
        } else if (strcmp(argv[i], "--out-counts") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "raw_oracle: --out-counts requires an argument\n");
                return 2;
            }
            out_counts = argv[++i];
        } else if (strcmp(argv[i], "--out-pixels") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "raw_oracle: --out-pixels requires an argument\n");
                return 2;
            }
            out_pixels = argv[++i];
        } else if (strcmp(argv[i], "--out-anchors") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "raw_oracle: --out-anchors requires an argument\n");
                return 2;
            }
            out_anchors = argv[++i];
        } else if (strcmp(argv[i], "--reservoir") == 0) {
            if (i + 1 >= argc || parse_u64_strict(argv[++i], &resv_cap_u64) != 0) {
                fprintf(stderr, "raw_oracle: --reservoir requires an unsigned integer\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--seed") == 0) {
            if (i + 1 >= argc || parse_u64_strict(argv[++i], &seed) != 0) {
                fprintf(stderr, "raw_oracle: --seed requires an unsigned integer\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--") == 0) {
            first_file = i + 1;
            break;
        } else if (argv[i][0] == '-' && argv[i][1] != '\0') {
            fprintf(stderr, "raw_oracle: unknown option %s\n", argv[i]);
            return 2;
        } else {
            first_file = i;
            break;
        }
    }

    struct csv_spec sp;
    if (!mode || parse_mode(mode, &sp) != 0) {
        fprintf(stderr, "raw_oracle: --mode tdrive|ais required\n");
        return 2;
    }
    if (out_anchors && resv_cap_u64 == 0u) {
        fprintf(stderr, "raw_oracle: --out-anchors requires --reservoir > 0\n");
        return 2;
    }
    if (out_counts && !boxes_path) {
        fprintf(stderr, "raw_oracle: --out-counts requires --boxes\n");
        return 2;
    }
    if (out_pixels && !tiles_path) {
        fprintf(stderr, "raw_oracle: --out-pixels requires --tiles\n");
        return 2;
    }

    struct eval_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.rng = seed;
    if (resv_cap_u64 > 0u) {
        if (resv_cap_u64 > SIZE_MAX / sizeof *ctx.resv) {
            fprintf(stderr, "raw_oracle: --reservoir too large\n");
            return 1;
        }
        ctx.resv = calloc((size_t)resv_cap_u64, sizeof *ctx.resv);
        if (!ctx.resv)
            return 1;
        ctx.resv_cap = (size_t)resv_cap_u64;
    }
    if (boxes_path && load_boxes(boxes_path, &ctx) != 0) {
        free_eval_ctx(&ctx);
        return 1;
    }
    if (tiles_path && load_tiles(tiles_path, &ctx) != 0) {
        free_eval_ctx(&ctx);
        return 1;
    }

    struct raw_stats st;
    memset(&st, 0, sizeof st);
    if (first_file >= argc) {
        if (process_csv_file(stdin, &sp, &ctx, &st) != 0) {
            free_eval_ctx(&ctx);
            return 1;
        }
    } else {
        for (int i = first_file; i < argc; i++) {
            FILE *f = strcmp(argv[i], "-") == 0 ? stdin : fopen(argv[i], "rb");
            if (!f) {
                perror(argv[i]);
                free_eval_ctx(&ctx);
                return 1;
            }
            int rc = process_csv_file(f, &sp, &ctx, &st);
            if (f != stdin)
                fclose(f);
            if (rc != 0) {
                free_eval_ctx(&ctx);
                return 1;
            }
        }
    }

    if (out_anchors) {
        FILE *af = fopen(out_anchors, "w");
        if (!af) {
            perror(out_anchors);
            free_eval_ctx(&ctx);
            return 1;
        }
        for (size_t i = 0; i < ctx.resv_len; i++) {
            if (fprintf(af, "%.6f\t%.6f\t%" PRIu32 "\t%" PRIu32 "\t%" PRId64 "\n", ctx.resv[i].lon, ctx.resv[i].lat,
                        ctx.resv[i].wx, ctx.resv[i].wy, ctx.resv[i].ts) < 0) {
                fclose(af);
                free_eval_ctx(&ctx);
                return 1;
            }
        }
        if (ferror(af) || fclose(af) != 0) {
            perror(out_anchors);
            free_eval_ctx(&ctx);
            return 1;
        }
    }

    if (out_counts) {
        FILE *cf = fopen(out_counts, "w");
        if (!cf) {
            perror(out_counts);
            free_eval_ctx(&ctx);
            return 1;
        }
        for (size_t i = 0; i < ctx.n_boxes; i++) {
            if (fprintf(cf, "%s\t%" PRIu64 "\t%" PRIu64 "\n", ctx.boxes[i].id, ctx.boxes[i].count,
                        ctx.boxes[i].edge_ambig) < 0) {
                fclose(cf);
                free_eval_ctx(&ctx);
                return 1;
            }
        }
        if (ferror(cf) || fclose(cf) != 0) {
            perror(out_counts);
            free_eval_ctx(&ctx);
            return 1;
        }
    }

    if (out_pixels) {
        FILE *pf = fopen(out_pixels, "wb");
        if (!pf) {
            perror(out_pixels);
            free_eval_ctx(&ctx);
            return 1;
        }
        for (size_t i = 0; i < ctx.n_tiles; i++) {
            if (fwrite(ctx.tiles[i].grid, sizeof(uint64_t), 65536u, pf) != 65536u) {
                fclose(pf);
                free_eval_ctx(&ctx);
                return 1;
            }
        }
        if (ferror(pf) || fclose(pf) != 0) {
            perror(out_pixels);
            free_eval_ctx(&ctx);
            return 1;
        }
    }

    printf("rows=%" PRIu64 " imported=%" PRIu64 " skipped_zero=%" PRIu64 " skipped_out_of_range=%" PRIu64
           " skipped_malformed=%" PRIu64 " time_min=%" PRId64 " time_max=%" PRId64 "\n",
           st.rows, st.imported, st.skip_zero, st.skip_range, st.skip_mal, st.has_time ? st.tmin : 0,
           st.has_time ? st.tmax : 0);

    free_eval_ctx(&ctx);
    return 0;
}
